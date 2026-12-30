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

#include "signals.hpp"

#include <iterator>
#include <string_view>
#include <utility>

#include <pthread.h>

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


metriq::ExporterSettings
settingsFor(Collector const& collector, Identity const& identity, Metrics& metrics, Log& log, std::function<void()> ask,
			std::function<void()> update) {
	return {
		.collector = collector,
		.resource  = resourceOf(identity),
		.write	   = [&metrics, &log](metriq::Writer& out) { writeMetrics(out, metrics, log.lostLines()); },
		.report =
			[&log, collector](std::string_view problem) {
				if (problem.empty()) {
					log.info("Metrics are sent again");
				} else {
					log.warning("Can not send metrics to {}: {}{}. It is tried again every {} s", collector.name(), problem,
								problem == metriq::NoNetwork ? ", see apsiod.conf(5)" : "", collector.interval);
				}
			},
		.ask	= std::move(ask),
		.update = std::move(update),
	};
}

}  // anonymous namespace


metriq::Resource
apsiod::resourceOf(Identity const& identity) {
	return {
		.service  = "apsiod",
		.version  = identity.version,
		.instance = identity.host + "/" + identity.user + "/" + identity.endpoint,
		.host	  = identity.host,
	};
}


void
apsiod::writeMetrics(metriq::Writer& out, Metrics& metrics, uint64 lostLogLines) {
	using Kind = metriq::Writer::Kind;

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

	out.total("log.lost", "{line}", lostLogLines);

	out.histogram("handshake.duration", metrics.handshakes);
	out.histogram("receive.duration", metrics.receiving);
	out.histogram("thread.wait.duration", metrics.waitForThread);
	out.histogram("memory.wait.duration", metrics.waitForMemory);
	out.histogram("send.duration", metrics.sending);

	out.gauge("sessions", "{session}", metrics.sessions.get());
	out.gauge("memory.used", "By", metrics.memoryUsed.get());
	out.gauge("memory.limit", "By", metrics.memoryLimit.get());

	out.beginMetric("threads", "{thread}", Kind::Gauge);
	out.number({{"for", "files"}}, metrics.fileThreads());
	out.number({{"for", "sending"}}, metrics.sendThreads());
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
}


Telemetry::Telemetry(Collector const& collector, Identity const& identity, Metrics& metrics, Log& log,
					 apsio::Server& server, std::function<void()> update)
	: _exporter{settingsFor(collector, identity, metrics, log, [this, &server]() noexcept { server.post(_answer); },
							std::move(update))}
	, _thread{[this]() noexcept {
		blockAllSignals();
		::pthread_setname_np(::pthread_self(), "metrics");
		_exporter.run();
	}} {}


Telemetry::~Telemetry() {
	_exporter.stop();
	_thread.join();
}
