/*
 *  Copyright 2026 Ivan Ryabov
 *
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 */
#include "telemetry.hpp"

#include <asio/post.hpp>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <exception>
#include <format>
#include <iterator>
#include <system_error>
#include <utility>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace Solace;
using namespace apsiod;


namespace {

/// Names of the events of clients, in the order of apsio::ClientEvent.
constexpr std::string_view EventNames[] = {
	"connected",	"accept_failed", "refused_full", "handshake_failed",
	"login_denied", "no_memory",	 "timed_out",	 "failed",
	"refused_busy", "shed",
};
static_assert(std::size(EventNames) == apsio::ClientEventCount);


/// Text that can be a string in JSON. What is not plain ASCII is replaced: it is only in names of hosts and files.
std::string
escape(std::string_view text) {
	auto result = std::string{};
	for (auto const c : text) {
		if (c == '"' || c == '\\') {
			result += '\\';
		}
		result += (c >= ' ' && c <= '~') ? c : '?';
	}

	return result;
}


/// Name of a type of request as others know it: "getattr" for "Tgetattr".
std::string
nameOf(byte type) {
	auto const name	  = apsio::requestName(type);
	auto	   result = std::string{};
	for (auto const c : name.substring(name.startsWith('T') ? 1 : 0)) {
		result += (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
	}

	return result;
}


double
toSeconds(std::chrono::nanoseconds duration) noexcept {
	return std::chrono::duration<double>{duration}.count();
}


/// Writes metrics as JSON.
class Writer {
public:
	explicit Writer(Extras const& extras)
		: _times{std::format(R"("startTimeUnixNano":"{}","timeUnixNano":"{}")", sinceEpoch(extras.startedAt),
							 sinceEpoch(extras.now))} {
		_text.reserve(64 * 1024);
	}

	template <typename... Args>
	void add(std::format_string<Args...> format, Args&&... args) {
		std::format_to(std::back_inserter(_text), format, std::forward<Args>(args)...);
	}

	enum class Kind { Total, Gauge, Histogram };

	/// Begin a metric. All of its numbers follow, and then endMetric.
	void beginMetric(std::string_view name, std::string_view unit, Kind kind) {
		add(R"({}{{"name":"apsiod.{}","unit":"{}",)", _isFirstMetric ? "" : ",", name, unit);
		_isFirstMetric = false;
		_isFirstPoint  = true;
		// 2: totals since the start, and not since the last time
		_text += kind == Kind::Gauge   ? R"("gauge":{)"
				 : kind == Kind::Total ? R"("sum":{"aggregationTemporality":2,"isMonotonic":true,)"
									   : R"("histogram":{"aggregationTemporality":2,)";
		_text += R"("dataPoints":[)";
	}

	void endMetric() { _text += "]}}"; }

	/// Attributes of a number: pairs of names and values.
	using Attributes = std::initializer_list<std::pair<std::string_view, std::string_view>>;

	void number(Attributes attributes, uint64 value) {
		beginPoint(attributes);
		add(R"(,"asInt":"{}"}})", value);
	}

	void number(Attributes attributes, double value) {
		beginPoint(attributes);
		add(R"(,"asDouble":{}}})", value);
	}

	void histogram(Attributes attributes, Histogram const& histogram) {
		beginPoint(attributes);
		auto counts = std::string{};
		auto total	= uint64{0};  // Of these buckets: another thread goes on counting meanwhile
		for (auto const& bucket : histogram.buckets()) {
			auto const count = bucket.get();
			std::format_to(std::back_inserter(counts), R"({}"{}")", counts.empty() ? "" : ",", count);
			total += count;
		}
		add(R"(,"count":"{}","sum":{},"bucketCounts":[{}],"explicitBounds":[)", total, toSeconds(histogram.sum()),
			counts);
		for (auto const& bound : Histogram::Bounds) {
			add("{}{}", &bound == Histogram::Bounds.data() ? "" : ",", toSeconds(std::chrono::microseconds{bound}));
		}
		_text += "]}";
	}

	/// A metric with one number.
	template <typename T>
	void gauge(std::string_view name, std::string_view unit, T value) {
		beginMetric(name, unit, Kind::Gauge);
		number({}, value);
		endMetric();
	}

	void histogram(std::string_view name, Histogram const& values) {
		beginMetric(name, "s", Kind::Histogram);
		histogram(Attributes{}, values);
		endMetric();
	}

	std::string take() { return std::move(_text); }

private:
	static int64 sinceEpoch(std::chrono::system_clock::time_point time) noexcept {
		return std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count();
	}

	void beginPoint(Attributes attributes) {
		_text += _isFirstPoint ? R"({"attributes":[)" : R"(,{"attributes":[)";
		_isFirstPoint = false;
		auto isFirst  = true;
		for (auto const& [name, value] : attributes) {
			add(R"({}{{"key":"{}","value":{{"stringValue":"{}"}}}})", isFirst ? "" : ",", name, value);
			isFirst = false;
		}
		add("],{}", _times);
	}

	std::string _times;
	std::string _text;
	bool		_isFirstMetric{true};
	bool		_isFirstPoint{true};
};


/// Signals are for the thread of the server.
void
blockSignals() noexcept {
	sigset_t all;
	sigfillset(&all);
	pthread_sigmask(SIG_BLOCK, &all, nullptr);
}


std::string
lastError() {
	return std::generic_category().message(errno);
}

}  // anonymous namespace


std::string
apsiod::toOtlp(Metrics& metrics, Identity const& identity, Extras const& extras) {
	using Kind		= Writer::Kind;
	auto	   out	= Writer{extras};
	auto const host = escape(identity.host);
	auto const user = escape(identity.user);

	out.add(R"({{"resourceMetrics":[{{"resource":{{"attributes":[)");
	out.add(R"({{"key":"service.name","value":{{"stringValue":"apsiod"}}}},)");
	out.add(R"({{"key":"service.version","value":{{"stringValue":"{}"}}}},)", escape(identity.version));
	out.add(R"({{"key":"service.instance.id","value":{{"stringValue":"{}/{}/{}"}}}},)", host, user,
			escape(identity.endpoint));
	out.add(R"({{"key":"host.name","value":{{"stringValue":"{}"}}}}]}},)", host);
	out.add(R"("scopeMetrics":[{{"scope":{{"name":"apsiod"}},"metrics":[)");

	// Without requests, as at a gateway, there would be metrics without a number
	auto const typeCount = metrics.typeCount();
	if (typeCount > 0) {
		out.beginMetric("requests", "{request}", Kind::Total);
		for (std::size_t i = 0; i < typeCount; ++i) {
			auto const& type = metrics.type(i);
			auto const	name = nameOf(type.code);
			out.number({{"type", name}, {"result", "ok"}}, type.succeeded.get());
			out.number({{"type", name}, {"result", "error"}}, type.failed.get());
		}
		out.endMetric();

		out.beginMetric("request.duration", "s", Kind::Histogram);
		for (std::size_t i = 0; i < typeCount; ++i) {
			out.histogram({{"type", nameOf(metrics.type(i).code)}}, metrics.type(i).duration);
		}
		out.endMetric();

		auto isEmpty = true;
		for (std::size_t i = 0; i < typeCount; ++i) {
			auto const& type = metrics.type(i);
			if (type.onDisk.sum().count() == 0) {  // Most types never use a thread
				continue;
			}
			if (std::exchange(isEmpty, false)) {
				out.beginMetric("disk.duration", "s", Kind::Histogram);
			}
			out.histogram({{"type", nameOf(type.code)}}, type.onDisk);
		}
		if (!isEmpty) {
			out.endMetric();
		}
	}

	out.beginMetric("io", "By", Kind::Total);
	out.number({{"direction", "read"}}, metrics.bytesRead.get());
	out.number({{"direction", "write"}}, metrics.bytesWritten.get());
	out.endMetric();

	out.beginMetric("clients", "{client}", Kind::Total);
	for (std::size_t i = 0; i < metrics.clients.size(); ++i) {
		out.number({{"event", EventNames[i]}}, metrics.clients[i].get());
	}
	out.endMetric();

	out.beginMetric("log.lost", "{line}", Kind::Total);
	out.number({}, extras.lostLogLines);
	out.endMetric();

	out.histogram("handshake.duration", metrics.handshakes);
	out.histogram("receive.duration", metrics.receiving);
	out.histogram("thread.wait.duration", metrics.waitForThread);
	out.histogram("memory.wait.duration", metrics.waitForMemory);
	out.histogram("send.duration", metrics.sending);
	out.histogram("loop.delay", metrics.loopDelay);
	out.gauge("loop.stalled", "s", toSeconds(extras.stalledFor));

	out.gauge("sessions", "{session}", metrics.sessions.get());
	out.gauge("memory.used", "By", metrics.memoryUsed.get());
	out.gauge("memory.limit", "By", metrics.memoryLimit.get());

	out.beginMetric("threads", "{thread}", Kind::Gauge);
	out.number({{"for", "files"}}, uint64{metrics.fileThreads()});
	out.number({{"for", "sending"}}, uint64{metrics.sendThreads()});
	out.endMetric();
	out.beginMetric("threads.busy", "{thread}", Kind::Gauge);
	out.number({{"for", "files"}}, metrics.busyFileThreads.get());
	out.number({{"for", "sending"}}, metrics.busySendThreads.get());
	out.endMetric();

	std::pair<std::string_view, Metrics::Queue*> const queues[] = {
		{"files", &metrics.fileQueue},
		{"sending", &metrics.sendQueue},
		{"memory", &metrics.memoryQueue},
		{"turn", &metrics.turnQueue},
	};
	out.beginMetric("queue", "{request}", Kind::Gauge);
	for (auto const& [name, queue] : queues) {
		out.number({{"for", name}}, queue->length.get());
	}
	out.endMetric();
	out.beginMetric("queue.peak", "{request}", Kind::Gauge);
	for (auto const& [name, queue] : queues) {
		out.number({{"for", name}}, queue->peak.take());
	}
	out.endMetric();

	out.add("]}}]}}]}}");

	return out.take();
}


Telemetry::Telemetry(Collector const& collector, Identity identity, Metrics& metrics, Log& log,
					 asio::io_context& iocontext, std::function<void()> update)
	: _collector{collector}
	, _identity{std::move(identity)}
	, _metrics{metrics}
	, _log{log}
	, _iocontext{iocontext}
	, _update{std::move(update)}
	, _stopEvent{::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)} {
	if (_stopEvent < 0) {
		throw std::system_error{errno, std::generic_category(), "eventfd"};
	}

	try {
		_thread = std::thread{[this]() noexcept { run(); }};
	} catch (...) {
		::close(_stopEvent);
		throw;
	}
}


Telemetry::~Telemetry() {
	::eventfd_write(_stopEvent, 1);
	_thread.join();
	::close(_stopEvent);
}


void
Telemetry::run() noexcept {
	blockSignals();
	::pthread_setname_np(::pthread_self(), "metrics");

	auto const interval = std::chrono::seconds{_collector.interval};
	auto	   nextSend = Clock::now() + interval;
	auto	   stop		= pollfd{_stopEvent, POLLIN, 0};
	while (true) {
		constexpr auto Timeout = std::chrono::milliseconds{ProbeInterval}.count();
		if (::poll(&stop, 1, static_cast<int>(Timeout)) > 0) {
			break;
		}
		probe();

		if (auto const now = Clock::now(); now >= nextSend) {
			send();
			nextSend = std::max(nextSend + interval, now);  // Do not catch up on what a slow collector has missed
		}
	}

	send();	 // What has happened since
}


void
Telemetry::probe() noexcept {
	if (_askedAt.load(std::memory_order_relaxed) != 0) {
		return;
	}

	_askedAt.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
	try {
		asio::post(_iocontext, [this]() {
			auto const askedAt = Clock::time_point{Clock::duration{_askedAt.load(std::memory_order_relaxed)}};
			_metrics.loopDelay.add(Clock::now() - askedAt);
			_update();
			_askedAt.store(0, std::memory_order_relaxed);
		});
	} catch (std::exception const&) {  // No memory: ask again later
		_askedAt.store(0, std::memory_order_relaxed);
	}
}


void
Telemetry::send() noexcept {
	auto problem = std::string{};
	try {
		auto	   extras  = Extras{_log.lostLines(), {}, _startedAt, std::chrono::system_clock::now()};
		auto const askedAt = _askedAt.load(std::memory_order_relaxed);
		if (askedAt != 0) {
			extras.stalledFor = Clock::now() - Clock::time_point{Clock::duration{askedAt}};
		}
		problem = post(toOtlp(_metrics, _identity, extras));

		if (problem.empty() == _isFailing) {  // Say it once
			if (_isFailing) {
				_log.info("Metrics are sent again");
			} else {
				_log.warning("Can not send metrics to {}: {}. It is tried again every {} s", _collector.name(), problem,
							 _collector.interval);
			}
			_isFailing = !_isFailing;
		}
	} catch (std::exception const&) {  // No memory: it is the server that needs it
	}
}


bool
Telemetry::waitFor(int descriptor, short event, Clock::time_point& giveUpAt) const noexcept {  // NOLINT(runtime/int)
	pollfd targets[] = {{descriptor, event, 0}, {_stopEvent, POLLIN, 0}};
	auto   count	 = nfds_t{2};
	while (true) {
		auto const left = std::chrono::ceil<std::chrono::milliseconds>(giveUpAt - Clock::now()).count();
		if (left <= 0) {
			return false;
		}

		auto const ready = ::poll(targets, count, static_cast<int>(left));
		if (ready < 0 && errno != EINTR) {
			return false;
		}
		if (ready > 0 && targets[0].revents != 0) {
			return true;
		}
		if (ready > 0) {  // This has to stop: there is less time than there was
			giveUpAt = std::min(giveUpAt, Clock::now() + ClosingTime);
			count	 = 1;
		}
	}
}


std::string
Telemetry::post(std::string_view body) {
	struct Socket {
		~Socket() { ::close(descriptor); }
		int descriptor;
	};

	auto	   giveUpAt = Clock::now() + RequestTime;
	auto const isIPv6	= _collector.isIPv6;
	auto const socket	= Socket{::socket(isIPv6 ? AF_INET6 : AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)};
	auto const fd		= socket.descriptor;
	if (fd < 0) {
		return errno == EAFNOSUPPORT ? "the service has no access to the network, see apsiod.conf(5)" : lastError();
	}

	auto v4		   = sockaddr_in{};
	v4.sin_family  = AF_INET;
	v4.sin_port	   = htons(_collector.port);
	v4.sin_addr	   = {htonl(_collector.address)};
	auto v6		   = sockaddr_in6{};
	v6.sin6_family = AF_INET6;
	v6.sin6_port   = htons(_collector.port);
	v6.sin6_addr   = in6addr_loopback;
	auto const* const address =
		isIPv6 ? reinterpret_cast<sockaddr const*>(&v6) : reinterpret_cast<sockaddr const*>(&v4);
	if (::connect(fd, address, isIPv6 ? sizeof(v6) : sizeof(v4)) != 0) {
		if (errno != EINPROGRESS) {
			return lastError();
		}
		if (!waitFor(fd, POLLOUT, giveUpAt)) {
			return "it does not answer";
		}
		auto error = 0;
		auto size  = socklen_t{sizeof(error)};
		if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) != 0 || error != 0) {
			return std::generic_category().message(error);
		}
	}

	auto request = std::format("POST /v1/metrics HTTP/1.1\r\nHost: {}\r\nUser-Agent: apsiod\r\n"
							   "Content-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n",
							   _collector.name(), body.size());
	request += body;
	for (auto rest = std::string_view{request}; !rest.empty();) {
		auto const sent = ::send(fd, rest.data(), rest.size(), MSG_NOSIGNAL);
		if (sent > 0) {
			rest.remove_prefix(static_cast<std::size_t>(sent));
		} else if (errno == EAGAIN) {
			if (!waitFor(fd, POLLOUT, giveUpAt)) {
				return "it takes too long to read";
			}
		} else if (errno != EINTR) {
			return lastError();
		}
	}

	// Only the first line matters: "HTTP/1.1 200 OK"
	constexpr std::size_t StatusEnd = 12;
	char				  answer[256];
	auto				  size = std::size_t{0};
	while (size < StatusEnd) {
		auto const received = ::recv(fd, answer + size, sizeof(answer) - size, 0);
		if (received > 0) {
			size += static_cast<std::size_t>(received);
		} else if (received == 0) {
			return "it has closed the connection without an answer";
		} else if (errno == EAGAIN) {
			if (!waitFor(fd, POLLIN, giveUpAt)) {
				return "it does not answer";
			}
		} else if (errno != EINTR) {
			return lastError();
		}
	}

	auto const line = std::string_view{answer, size};
	if (!line.starts_with("HTTP/1.")) {
		return "its answer is not HTTP";
	}
	auto const status = line.substr(9, 3);
	return status.starts_with('2') ? std::string{} : std::format("it answered with status {}", escape(status));
}
