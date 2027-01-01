/*
 * Copyright 2026 Ivan Ryabov
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
/**
 * mount.9pfuse: a 9P2000.L client that does not wait.
 *
 * It mounts by FUSE. Everything the kernel asks for is sent as one batch of requests, which takes one round trip, and
 * the answer goes back when the last response has arrived. Nothing here blocks: one thread takes requests from the
 * kernel, the other takes responses from the server. The first also takes responses if they are expected soon, as
 * waking another thread can take longer than the server and the network do: see watch().
 *
 * If the connection ends, the thread that receives connects again. Requests wait meanwhile, see "Connecting again".
 *
 * Each idea can be turned off by an option, to measure what it is worth. See README.md.
 */
#define FUSE_USE_VERSION 317
#include <fuse_lowlevel.h>
#include <openssl/err.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <syslog.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <optional>
#include <random>
#include <set>
#include <cerrno>
#include <cinttypes>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

extern "C" {
#include "net.h"
#include "options.h"
#include "tls.h"
}

namespace {

constexpr char Program[] = "mount.9pfuse";
constexpr uint32_t MessageSize = 1024 * 1024;
constexpr uint32_t BlockSize = 512 * 1024;      ///< What one request reads ahead
constexpr uint32_t WriteSize = 1020 * 1024;     ///< A whole number of pages that fits into a message
constexpr unsigned MaxWritesBehind = 8;         ///< Of one file: how many a program does not wait for
constexpr uint32_t NoFid = ~0U;
constexpr uint64_t AllAttributes = 0x7ff;
constexpr uint64_t WatchAttribute = uint64_t{1} << 63;  ///< Asks the server to tell when the file changes
constexpr uint32_t ListingSize = MessageSize / 16;  ///< Of a directory at once. Each entry needs two tags
constexpr uint32_t NewsSize = 4 * 1024;         ///< Half of what libapsio sends at most
constexpr std::chrono::seconds SetUpLimit{30};  ///< For the server to answer while connecting again
/// Afterwards the system of the server has written changes to its disk by itself: Linux does that after 30 s
constexpr std::chrono::seconds UnsafeTime{60};

struct Options {
	bool     batch{true};      ///< Send requests that depend on each other together
	bool     prefetch{true};   ///< Read small files while opening them
	unsigned window{8};        ///< Blocks to read ahead, 0 to leave it to the kernel
	bool     writeBehind{true};
	bool     syncOnClose{false};  ///< As NFS does
	bool     ordered{true};    ///< Ask for libapsio's docs/ordered-requests.md, and rely on it if the server agrees
	double   timeout{3};       ///< Seconds to remember names and attributes that the server does not watch
	bool     news{true};       ///< Ask for libapsio's docs/change-news.md, and remember for longer if the server agrees
	double   remember{60};     ///< Seconds to remember what the server watches
	double   silence{10};      ///< Seconds without a sign of the server after which nothing of that is used
	double   kernelTime{1};    ///< Seconds the kernel may use what the server watches, without asking this program
	bool     knowNames{true};  ///< Say that a name does not exist if the whole directory is known
	bool     openAhead{true};  ///< Open and read files while looking them up, where that was useful before
	bool     serverChecks{true};  ///< Leave permissions to the server, instead of asking for attributes to check them
	bool     verbose{false};
	unsigned reconnect{300};   ///< Seconds that programs wait for a lost server, 0 to end the mount instead
	unsigned maxFids{48 * 1024};  ///< Files that the server has to know at a time, see makeRoom(). apsiod allows 65,536
	unsigned recordsPerKey{1U << 22};  ///< How many TLS records both sides send before they change their keys
	unsigned spin{1000};       ///< Microseconds to look for a response before sleeping, 0 to sleep at once
} options;

using Clock = std::chrono::steady_clock;

// ---- Messages -------------------------------------------------------------------------------------------------------

enum Type : uint8_t {
	Statfs = 8, LOpen = 12, LCreate = 14, Symlink = 16, ReadLink = 22, GetAttr = 24, SetAttr = 26, ReadDir = 40,
	FSync = 50, Lock = 52, GetLock = 54, Link = 70, MkDir = 72, RenameAt = 74, UnlinkAt = 76, Version = 100,
	Attach = 104, Walk = 110, Read = 116, Write = 118, Clunk = 120
};
constexpr uint8_t LError = 7;

/// A request that is being written. The tag is filled in when it is sent.
class Request {
public:
	explicit Request(Type type) : _data(7) { _data[4] = static_cast<char>(type); }

	template <typename T>
	Request& add(T value) {
		static_assert(std::is_integral_v<T>);
		_data.append(reinterpret_cast<char const*>(&value), sizeof(value));
		return *this;
	}
	Request& add(std::string_view text) {
		add(static_cast<uint16_t>(text.size()));
		_data.append(text);
		return *this;
	}
	Request& add(char const* text) { return add(std::string_view{text}); }
	Request& addData(char const* data, size_t size) {
		_data.append(data, size);
		return *this;
	}

	Type type() const { return static_cast<Type>(_data[4]); }

	/// Add the fids of files that have to be known for it.
	void addFids(std::unordered_set<uint32_t>& to) const {
		constexpr size_t First = 7;
		to.insert(get<uint32_t>(First));
		if (type() == Link) to.insert(get<uint32_t>(First + 4));
		if (type() == RenameAt) to.insert(get<uint32_t>(First + 4 + 2 + get<uint16_t>(First + 4)));
	}

	std::string const& finish(uint16_t tag) {
		auto const size = static_cast<uint32_t>(_data.size());
		memcpy(_data.data(), &size, 4);
		memcpy(_data.data() + 5, &tag, 2);
		return _data;
	}

private:
	template <typename T>
	T get(size_t at) const {
		T value;
		memcpy(&value, _data.data() + at, sizeof(T));
		return value;
	}

	struct Bytes : std::string {
		explicit Bytes(size_t size) : std::string(size, '\0') {}
	} _data;
};

/// Buffers of responses are used again, as getting large ones from the system takes longer than to fill them.
class Buffer {
public:
	Buffer() = default;
	explicit Buffer(size_t size) : _size{size} {
		if (size > SmallSize) {
			std::lock_guard lock{poolMutex};
			if (!pool.empty()) {
				_data = std::move(pool.back());
				pool.pop_back();
				return;
			}
		}
		_data.reset(new char[size > SmallSize ? MessageSize : size]);
	}
	~Buffer() {
		if (_data && _size > SmallSize) {
			std::lock_guard lock{poolMutex};
			if (pool.size() < 64) pool.push_back(std::move(_data));
		}
	}
	Buffer(Buffer&& other) noexcept : _data{std::move(other._data)}, _size{std::exchange(other._size, 0)} {}
	Buffer& operator=(Buffer&& other) noexcept {
		std::swap(_data, other._data);
		std::swap(_size, other._size);
		return *this;
	}
	char* data() const { return _data.get(); }
	size_t size() const { return _size; }

private:
	static constexpr size_t SmallSize = 16 * 1024;
	static inline std::mutex poolMutex;
	static inline std::vector<std::unique_ptr<char[]>> pool;

	std::unique_ptr<char[]> _data;
	size_t                  _size{0};
};

/// A request that has made something, or should have. The server can be asked whether it has: see askWhoMade()
struct Attempt {
	std::string connection;  ///< The name of the connection
	uint64_t    number{0};   ///< Which one of such requests on that connection
};

/// Values in the body of a response, in order. Reading past the end gives zeros and is remembered.
class Response {
public:
	Response() = default;
	Response(uint8_t type, Buffer&& body) : _type{type}, _body{std::move(body)} {}

	/// Error number of the server, or 0
	int error() {
		if (_type != LError) return 0;
		_at = 0;
		auto const code = static_cast<int>(get<uint32_t>());
		if (code == EBADF) return ESTALE;  // A file that was not found again. The kernel looks for it by its name
		return code > 0 && code < 4096 ? code : EIO;
	}
	template <typename T>
	T get() {
		T value{};
		if (_body.size() - _at < sizeof(T)) {
			_isShort = true;
			return value;
		}
		memcpy(&value, _body.data() + _at, sizeof(T));
		_at += sizeof(T);
		return value;
	}
	std::string_view bytes(size_t size) {
		if (_body.size() - _at < size) {
			_isShort = true;
			return {};
		}
		auto const at = std::exchange(_at, _at + size);
		return {_body.data() + at, size};
	}
	bool isShort() const { return _isShort; }

	bool isRepeated{false};  ///< The request was sent before, on another connection
	std::vector<Attempt> attempts{};  ///< Then, if it makes something: what it was before, as far as the server can tell

private:
	uint8_t _type{LError};
	Buffer  _body;
	size_t  _at{0};
	bool    _isShort{false};
};

// ---- Connection -----------------------------------------------------------------------------------------------------

using Responses = std::vector<Response>;
using Done = std::function<void(Responses&)>;

/// All state below is protected by one lock, which is never held while waiting.
std::recursive_mutex state;

/// The supervisor has to look: the connection was lost, or a program was interrupted
std::condition_variable_any trouble;

/// There is something to do for locks, see retryLocks()
std::condition_variable_any lockWork;

/// For the one who mounted. After the start nobody reads what this program prints.
void report(std::string const& what, int level = LOG_WARNING) {
	syslog(level, "%s", what.c_str());
	fprintf(stderr, "%s: %s\n", Program, what.c_str());
}

/// What a request is for
enum class Purpose {
	Normal,
	News,     ///< It can take for ever, so nobody watches for the answer. Not repeated on a new connection
	Recovery  ///< Prepares a new connection, before all others. Forgotten with it
};

/// Removes a name. Before that is repeated, somebody has to look whether the first request has done it already.
struct Removal {
	uint32_t    directory;  ///< fid
	std::string name;
	uint64_t    inode;      ///< What the name was, or 0 if that is not known
	uint64_t    newDirectory{0};  ///< Inode number, if the file gets another name
	std::string newName{};
};

struct Sending {
	Purpose     purpose{Purpose::Normal};
	std::optional<Removal> removal{};
};

class Connection {
public:
	Connection() { giveTags(); }

	/// Use a new connection. Only recovery is sent until resume() is done, if there was one before.
	void use(SSL* ssl, int fd) {
		std::scoped_lock lock{_receiving, state, _sslMutex};
		_ssl = ssl;
		_fd = fd;
		_hasFailed = false;
		_records = 0;
		_name.clear();
	}

	/// The server remembers from now on what this connection makes.
	void setName(std::string name) {
		std::lock_guard lock{state};
		_name = _lastName = std::move(name);
		_madeCount = 0;
	}
	/// Of the last connection that had one, or empty
	std::string const& lastName() const { return _lastName; }

	/// Send requests, and call 'done' with all responses. It is called from the thread that receives, or at once if
	/// the server is given up.
	void send(std::vector<Request> requests, Done done, Sending sending = {}) {
		auto batch = std::make_shared<Batch>();
		batch->requests = std::move(requests);
		batch->responses.resize(batch->requests.size());
		batch->isAnswered.resize(batch->requests.size());
		batch->done = std::move(done);
		batch->sending = std::move(sending);
		std::lock_guard lock{state};
		auto const purpose = batch->sending.purpose;
		if (_isGivenUp && purpose != Purpose::Recovery) {
			batch->done(batch->responses);
			return;
		}
		batch->number = ++_lastNumber;
		_unanswered.emplace(batch->number, batch);
		if (purpose == Purpose::Normal) ++_batches;
		if (_isParked && purpose != Purpose::Recovery) return;
		transmit(batch);
	}

	/// Take responses until the connection ends.
	void receive() {
		while (receiveAll()) waitForData();
	}

	bool isParked() const { return _isParked; }
	/// Whether the server has not said anything for so long
	bool isSilent(Clock::duration time) const { return _isParked || Clock::now() > _heardAt.load() + time; }

	/// Since the computer was started. Unlike the usual clock, it also counts the time while the computer sleeps.
	static std::chrono::nanoseconds sinceStart() {
		timespec time{};
		clock_gettime(CLOCK_BOOTTIME, &time);
		return std::chrono::seconds{time.tv_sec} + std::chrono::nanoseconds{time.tv_nsec};
	}
	/// When the server certainly was there on the earlier connection, by sinceStart()
	std::chrono::nanoseconds lastSeen() const { return _lastSeen; }

	/// The connection has ended. Requests are kept from now on.
	void lose() {
		std::vector<std::shared_ptr<Batch>> dropped;
		{
			std::scoped_lock lock{_receiving, state, _sslMutex};
			if (!_isParked) {
				_parkedAt = Clock::now();
				_lastSeen = _seen;
			}
			_isParked = _isAgain = true;
			_isConnected = false;
			if (_ssl) SSL_free(std::exchange(_ssl, nullptr));
			if (_fd >= 0) close(_fd.exchange(-1));
			_unsent.clear();
			_waiting.clear();
			_withoutTags.clear();
			giveTags();
			for (auto each = _unanswered.begin(); each != _unanswered.end();) {
				auto const batch = each->second;
				bool const isClunk = batch->isSent && batch->requests[0].type() == Clunk;
				if (batch->sending.purpose == Purpose::Normal && !isClunk) {
					++each;
					continue;
				}
				each = _unanswered.erase(each);
				if (batch->sending.purpose != Purpose::Recovery) dropped.push_back(batch);
			}
		}
		std::lock_guard lock{state};
		for (auto const& batch : dropped) fail(*batch);
		trouble.notify_all();
	}

	/// Let programs know that the server is away, if it was for too long. It can still come back.
	void giveUp() {
		std::lock_guard lock{state};
		if (!_isParked || _isConnected || _isGivenUp) return;
		if (Clock::now() < _parkedAt + std::chrono::seconds{options.reconnect}) return;
		_isGivenUp = true;
		report("the server is still away: programs get errors until it is back", LOG_ERR);
		failAll();
	}
	void failAll() {
		std::lock_guard lock{state};
		_isParked = _isGivenUp = true;
		_withoutTags.clear();
		while (!_unanswered.empty()) {
			auto const batch = _unanswered.begin()->second;
			_unanswered.erase(_unanswered.begin());
			fail(*batch);
		}
	}

	uint64_t lastNumber() const { return _lastNumber; }
	/// Whether there was a connection before this one
	bool isAgain() const { return _isAgain; }
	/// Whether all requests up to this number were answered. Those for news do not count.
	bool isAnsweredUpTo(uint64_t number) const {
		auto first = _unanswered.begin();
		while (first != _unanswered.end() && first->second->sending.purpose == Purpose::News) ++first;
		return first == _unanswered.end() || first->first > number;
	}
	/// To call after each answer
	std::function<void()> whenAnswered{[] {}};

	/// The server knows this client again: new requests wait until it knows all files.
	void beginRecovery() {
		std::lock_guard lock{state};
		_isConnected = true;
		_isGivenUp = false;
	}
	/// Send all that was not answered, in the same order, and then what comes.
	void resume(uint64_t after = 0) {
		std::lock_guard lock{state};
		for (auto next = _unanswered.upper_bound(after); next != _unanswered.end();
			 next = _unanswered.upper_bound(after)) {
			auto const batch = next->second;
			after = batch->number;
			if (batch->sending.purpose == Purpose::Recovery) continue;
			if (batch->isSent && batch->sending.removal) {
				repeatRemoval(batch);
				return;  // Others wait, as they can depend on it
			}
			transmit(batch);
		}
		_isParked = false;
	}

	/// Look for responses without sleeping, while few requests wait and the server is usually quick. Processors that
	/// have nothing to do sleep, and take 0.1 ms and more to wake up. With a thread that receives, that is once more for
	/// each request. Returns when 'other' has something to read, at the latest after options.spin.
	void watch(int other) {
		if (_isParked || _batches == 0 || _batches > FewBatches || _usualTime > options.spin) return;
		auto const end = Clock::now() + std::chrono::microseconds{options.spin};
		pollfd watched[] = {{_fd, POLLIN, 0}, {other, POLLIN, 0}};
		while (_batches > 0 && !_isParked && Clock::now() < end) {
			if (poll(watched, 2, 0) <= 0) continue;
			if (watched[0].revents) {
				std::unique_lock lock{_receiving, std::try_to_lock};  // The other thread can have it for long
				if (lock && (_isParked || !receiveAll())) return;  // The receiver notices the end as well
			}
			if (watched[1].revents) return;
		}
	}

	/// Take the responses that are here. False if the connection has ended.
	bool receiveAll() {
		std::lock_guard lock{_receiving};
		while (!_hasFailed && hasData()) {
			if (!receiveOne()) _hasFailed = true;
		}
		if (_hasFailed && _fd >= 0) shutdown(_fd, SHUT_RDWR);  // Wakes the other thread
		return !_hasFailed;
	}

	bool receiveOne() {
		char head[7];
		if (!read(head, sizeof(head))) return false;
		uint32_t size;
		uint16_t tag;
		memcpy(&size, head, 4);
		memcpy(&tag, head + 5, 2);
		if (size < 7 || size > MessageSize) return false;
		Buffer body{size - 7};
		if (!read(body.data(), body.size())) return false;

		std::lock_guard lock{state};
		_heardAt = Clock::now();
		auto const found = _waiting.find(tag);
		if (found == _waiting.end()) return false;
		auto [batch, index] = found->second;
		_seen = std::max(_seen, batch->asked);  // Not now: the answer may have been on its way for long
		_waiting.erase(found);
		_freeTags.push_back(tag);
		complete(batch, index, Response{static_cast<uint8_t>(head[4]), std::move(body)});
		transmitWaiting();
		return true;
	}

	uint32_t newFid() {
		std::lock_guard lock{state};
		if (_freeFids.empty()) return ++_lastFid;
		auto const fid = _freeFids.back();
		_freeFids.pop_back();
		return fid;
	}
	/// For what is sent before the requests that wait. One of those can clunk a fid that is free already.
	uint32_t unusedFid() {
		std::lock_guard lock{state};
		return ++_lastFid;
	}
	/// The server handles requests in order, so the fid can be used again as soon as this is sent.
	void clunk(uint32_t fid) {
		std::vector<Request> request;
		request.push_back(std::move(Request{Clunk}.add(fid)));
		std::lock_guard lock{state};
		send(std::move(request), [](Responses&) {});
		_freeFids.push_back(fid);
	}
	/// The same for many
	void clunk(std::vector<uint32_t> const& fids) {
		if (!options.batch) {  // The number may only be used again once its request was sent
			for (auto const fid : fids) clunk(fid);
			return;
		}
		if (fids.empty()) return;
		std::vector<Request> requests;
		for (auto const fid : fids) requests.push_back(std::move(Request{Clunk}.add(fid)));
		std::lock_guard lock{state};
		send(std::move(requests), [](Responses&) {});
		_freeFids.insert(_freeFids.end(), fids.begin(), fids.end());
	}
	/// How many the server has to know
	size_t countFids() const { return _lastFid - _freeFids.size(); }
	/// Those of requests that were not answered. If the connection is lost, they are sent again.
	std::unordered_set<uint32_t> fidsInUse() const {
		std::unordered_set<uint32_t> result;
		for (auto const& [number, batch] : _unanswered) {
			for (auto const& request : batch->requests) request.addFids(result);
		}
		return result;
	}
	/// What the server may have removed or renamed, without a response yet
	std::vector<Removal> sentRemovals() const {
		std::vector<Removal> result;
		for (auto const& [number, batch] : _unanswered) {
			if (batch->isSent && batch->sending.removal) result.push_back(*batch->sending.removal);
		}
		return result;
	}
	/// Have the server forget a fid during recovery, but keep its number.
	void drop(uint32_t fid) {
		std::vector<Request> request;
		request.push_back(std::move(Request{Clunk}.add(fid)));
		send(std::move(request), [](Responses&) {}, {Purpose::Recovery});
	}
	/// A fid that no walk has given to a file
	void forget(uint32_t fid) {
		std::lock_guard lock{state};
		_freeFids.push_back(fid);
	}

private:
	struct Batch {
		std::vector<Request> requests;
		Responses            responses;
		std::vector<bool>    isAnswered;
		size_t               received{0};
		Done                 done;
		Clock::time_point    sent;
		std::chrono::nanoseconds asked{sinceStart()};
		Sending              sending;
		uint64_t             number{0};
		bool                 isSent{false};      ///< The server may have done it
		bool                 isRepeated{false};
		std::vector<Attempt> attempts{};  ///< Of the one request that makes something
	};
	static constexpr int    Tags = 60000;
	static constexpr size_t FewBatches = 2;  ///< What one program waits for, and a file that it has closed before

	void giveTags() {
		_freeTags.clear();
		for (int tag = Tags; tag > 0; --tag) _freeTags.push_back(static_cast<uint16_t>(tag));
	}

	/// Requests that the server counts to remember what they have made. It is not needed for hard links
	static bool isCounted(Type type) { return type == LCreate || type == MkDir || type == Symlink; }

	/// Which requests of a batch have to be sent. What has made something must not do it again: that would be an error.
	static std::vector<size_t> findWanted(Batch& batch) {
		std::vector<size_t> wanted;
		for (size_t i = 0; i < batch.requests.size(); ++i) {
			auto const type = batch.requests[i].type();
			bool const isMaking = type == MkDir || type == Symlink || type == Link;
			bool const isDone = batch.isAnswered[i] && isMaking && !batch.responses[i].error();
			if (!isDone) wanted.push_back(i);
		}
		return wanted;
	}

	/// Send a batch, or send it again. If there are not enough tags, it waits, and so do all that come after it: the
	/// server has to get them in this order.
	void transmit(std::shared_ptr<Batch> const& batch) {
		_withoutTags.emplace_back(batch, findWanted(*batch));
		transmitWaiting();
	}
	void transmitWaiting() {
		while (!_withoutTags.empty()) {
			auto const needed = options.batch ? _withoutTags.front().second.size() : 1;
			if (_freeTags.size() < needed) return;
			auto const [batch, wanted] = std::move(_withoutTags.front());
			_withoutTags.pop_front();
			transmitNow(batch, wanted);
		}
	}
	void transmitNow(std::shared_ptr<Batch> const& batch, std::vector<size_t> const& wanted) {
		batch->sent = Clock::now();
		batch->isRepeated = batch->isSent;
		batch->isSent = true;
		batch->received = batch->requests.size() - wanted.size();
		for (auto const i : wanted) batch->isAnswered[i] = false;
		if (wanted.size() == 1 || !options.batch) {
			write(prepare(batch, wanted[0]));  // No copy of what may be a large write
			return;
		}
		std::string data;
		for (auto const i : wanted) data += prepare(batch, i);
		write(data);
	}

	void fail(Batch& batch) {
		if (batch.sending.purpose == Purpose::Normal) --_batches;
		for (auto& response : batch.responses) response = {};
		batch.done(batch.responses);
	}

	/// The first request may have removed the name, and somebody may have made a new file with the same one since.
	void repeatRemoval(std::shared_ptr<Batch> const& batch) {
		auto const& removal = *batch->sending.removal;
		auto const fid = unusedFid();
		std::vector<Request> look;
		look.push_back(std::move(Request{Walk}.add(removal.directory).add(fid).add(uint16_t{1})
				.add(std::string_view{removal.name})));
		look.push_back(std::move(Request{GetAttr}.add(fid).add(AllAttributes)));
		send(std::move(look), [=, this, inode = removal.inode](Responses& responses) {
			int const error = responses[0].error();
			bool isGone = error == ENOENT;
			if (!error) {
				if (!responses[1].error()) {
					responses[1].bytes(8 + 1 + 4);  // What is valid, and the qid up to the number of the file
					isGone = inode != 0 && responses[1].get<uint64_t>() != inode;
				}
				drop(fid);
			}
			forget(fid);
			if (isGone) {
				batch->received = batch->requests.size() - 1;
				complete(batch, 0, Response{0, Buffer{}});
			} else {
				transmit(batch);
			}
			resume(batch->number);
		}, {Purpose::Recovery});
	}

	/// There has to be a free tag.
	std::string const& prepare(std::shared_ptr<Batch> const& batch, size_t index) {
		auto const tag = _freeTags.front();
		_freeTags.pop_front();
		_waiting.emplace(tag, std::make_pair(batch, index));
		if (!_name.empty() && isCounted(batch->requests[index].type())) {
			batch->attempts.push_back({_name, ++_madeCount});
		}
		return batch->requests[index].finish(tag);
	}

	void complete(std::shared_ptr<Batch> const& batch, size_t index, Response&& response) {
		batch->responses[index] = std::move(response);
		batch->responses[index].isRepeated = batch->isRepeated;
		if (batch->isRepeated && isCounted(batch->requests[index].type())) {
			batch->responses[index].attempts = batch->attempts;
			// This is the answer to the last one
			if (!_name.empty() && !batch->attempts.empty()) batch->responses[index].attempts.pop_back();
		}
		batch->isAnswered[index] = true;
		++batch->received;
		if (!options.batch && batch->received < batch->requests.size()) {
			if (batch->responses[index].error()) {  // As a client that waits would do: the rest makes no sense
				batch->received = batch->requests.size();
			} else {
				write(prepare(batch, index + 1));
				return;
			}
		}
		if (batch->received < batch->requests.size()) return;
		_unanswered.erase(batch->number);
		if (batch->sending.purpose == Purpose::Normal) {
			--_batches;
			auto const time = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - batch->sent).count();
			_usualTime = (_usualTime * 7 + std::min<int64_t>(time, 100'000)) / 8;
		}
		batch->done(batch->responses);
		whenAnswered();
	}

	/// Whether a response has begun to arrive. Notices the end of the connection as well.
	bool hasData() {
		std::lock_guard lock{_sslMutex};
		char first;
		size_t done = 0;
		ERR_clear_error();
		int const result = SSL_peek_ex(_ssl, &first, 1, &done);
		if (result > 0) return true;
		int const why = SSL_get_error(_ssl, result);
		if (why != SSL_ERROR_WANT_WRITE && why != SSL_ERROR_WANT_READ) _hasFailed = true;
		return false;
	}

	/// Wait until something can be received. Meanwhile, send what did not fit into the socket.
	void waitForData() {
		std::lock_guard lock{_sslMutex};
		waitLocked();
	}
	bool waitLocked() {
		pollfd waited[] = {
			{_fd, static_cast<int16_t>(POLLIN | (_unsent.empty() ? 0 : POLLOUT)), 0},
			{_hasUnsent, POLLIN, 0}
		};
		bool const isLimited = _isParked && !_isConnected;
		_sslMutex.unlock();
		auto const limit = static_cast<int>(std::chrono::milliseconds{SetUpLimit}.count());
		int const ready = poll(waited, 2, isLimited ? limit : -1);
		_sslMutex.lock();
		if (ready == 0) return false;
		if (waited[1].revents) {
			eventfd_t count;
			eventfd_read(_hasUnsent, &count);
		}
		if (!_unsent.empty()) _unsent.erase(0, writeSome(_unsent.data(), _unsent.size()));
		return true;
	}
	bool wait(int result) {
		int const why = SSL_get_error(_ssl, result);
		if (why != SSL_ERROR_WANT_WRITE && why != SSL_ERROR_WANT_READ) return false;
		return waitLocked();
	}

	/// Records that were sent or received, about. Each message of the server is at least one.
	void countRecords(size_t size) { _records += size / 16384 + 1; }

	/// A key of AES-GCM is good for 2^24.5 records (RFC 8446, 5.5). Long before that, this side takes new ones, and has
	/// the server do the same. To be called right before something is sent, as they go with that.
	void renewKeys() {
		if (_records < options.recordsPerKey) return;
		ERR_clear_error();
		// It fails as long as a record was only sent in part. Then it is done later
		if (SSL_key_update(_ssl, SSL_KEY_UPDATE_REQUESTED) == 1) _records = 0;
		ERR_clear_error();
	}

	bool read(char* data, size_t size) {
		std::lock_guard lock{_sslMutex};
		while (size > 0) {
			size_t done = 0;
			ERR_clear_error();
			int const result = SSL_read_ex(_ssl, data, size, &done);
			if (result <= 0 && !wait(result)) return false;
			data += done;
			size -= done;
			countRecords(done);
		}
		return true;
	}

	size_t writeSome(char const* data, size_t size) {
		size_t total = 0;
		while (total < size) {
			size_t done = 0;
			ERR_clear_error();
			if (SSL_write_ex(_ssl, data + total, size - total, &done) <= 0) break;  // The receiver notices errors too
			total += done;
		}
		return total;
	}

	/// Never waits, as it is called with 'state' locked: a server that can not send its responses would not read this.
	void write(std::string const& data) {
		std::lock_guard lock{_sslMutex};
		countRecords(data.size());
		if (_unsent.empty()) renewKeys();
		auto const done = _unsent.empty() ? writeSome(data.data(), data.size()) : 0;
		if (done == data.size()) return;
		_unsent.append(data, done, data.npos);
		eventfd_write(_hasUnsent, 1);
	}

	SSL*                 _ssl{nullptr};
	size_t               _records{0};  ///< Since the last change of keys. Protected by _sslMutex
	std::atomic<int>     _fd{-1};
	std::mutex           _sslMutex;  ///< The last one to be locked
	std::string          _unsent;
	int                  _hasUnsent{eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)};
	std::deque<uint16_t> _freeTags;
	/// Batches to be sent when enough of them are free, in this order, and which of their requests
	std::deque<std::pair<std::shared_ptr<Batch>, std::vector<size_t>>> _withoutTags;
	std::vector<uint32_t> _freeFids;
	uint32_t             _lastFid{0};
	std::string          _name;          ///< Of this connection, or empty if the server does not remember what it makes
	std::string          _lastName;      ///< Of the connection before, until this one has one
	uint64_t             _madeCount{0};  ///< Requests on it that are counted
	std::atomic<bool>    _isParked{false};     ///< Requests are kept, except those for recovery
	std::atomic<bool>    _isConnected{false};  ///< While it is parked: the server has accepted the user again
	bool                 _isGivenUp{false};   ///< Requests fail
	bool                 _isAgain{false};
	Clock::time_point    _parkedAt{};
	std::atomic<Clock::time_point> _heardAt{Clock::now()};
	std::chrono::nanoseconds _seen{0};      ///< When the latest request was sent that has an answer, by sinceStart()
	std::chrono::nanoseconds _lastSeen{0};  ///< The same, when the connection was lost
	uint64_t             _lastNumber{0};
	std::map<uint64_t, std::shared_ptr<Batch>> _unanswered;  ///< In the order in which they were sent
	std::recursive_mutex _receiving;     ///< Of the thread that takes responses. Locked before 'state'
	bool                 _hasFailed{false};  ///< Protected by _receiving
	std::atomic<size_t>  _batches{0};    ///< Sent, and not answered completely
	std::atomic<int64_t> _usualTime{0};  ///< Microseconds until a batch is answered
	std::unordered_map<uint16_t, std::pair<std::shared_ptr<Batch>, size_t>> _waiting;
};

Connection* server;
fuse_session* session = nullptr;

template <typename... R>
std::vector<Request> together(R&&... requests) {
	std::vector<Request> result;
	(result.push_back(std::move(requests)), ...);
	return result;
}

// ---- Questions of the kernel ----------------------------------------------------------------------------------------

/// What the kernel asks. The answer may come late or never, if the server is away. The program that waits for it can be
/// killed then, but only if this program answers. So a question can be answered twice, and only the first one counts.
class Question {
public:
	explicit Question(fuse_req_t request) : _asked{std::make_shared<Asked>()} {
		_asked->request = request;
		uint64_t number;
		{
			std::lock_guard lock{state};
			number = _asked->number = ++lastNumber;
			waiting.emplace(number, _asked);
		}
		fuse_req_interrupt_func(request, onInterrupt, reinterpret_cast<void*>(number));
	}

	bool isAnswered() const { return !_asked->request; }

	/// To answer it now. Null if that was done.
	fuse_req_t take() const {
		std::lock_guard lock{state};
		if (_asked->request) {
			waiting.erase(_asked->number);
			interrupted.erase(_asked->number);
		}
		return std::exchange(_asked->request, nullptr);
	}

	/// The thread that waits, or 0 if it does not any more
	pid_t asker() const {
		std::lock_guard lock{state};
		return _asked->request ? fuse_req_ctx(_asked->request)->pid : 0;
	}

	/// Whether a signal has come for the program, whatever it does with it
	bool isInterrupted() const {
		std::lock_guard lock{state};
		return _asked->request && interrupted.count(_asked->number) != 0;
	}

	static bool isAnyInterrupted() { return !interrupted.empty(); }

	/// Answer the questions of programs that have been killed.
	static void answerKilled() {
		std::lock_guard lock{state};
		for (auto const number : std::set<uint64_t>{interrupted}) {
			auto const& asked = waiting.at(number);
			if (!isKilled(fuse_req_ctx(asked->request)->pid)) continue;
			auto* const request = std::exchange(asked->request, nullptr);
			waiting.erase(number);
			interrupted.erase(number);
			::fuse_reply_err(request, EINTR);
		}
	}

private:
	struct Asked {
		fuse_req_t request{nullptr};
		uint64_t   number{0};
	};

	/// Any signal does this, also one that the program handles. libfuse holds a lock here, so do not answer now.
	static void onInterrupt(fuse_req_t, void* number) {
		std::lock_guard lock{state};
		if (waiting.count(reinterpret_cast<uint64_t>(number)) == 0) return;
		interrupted.insert(reinterpret_cast<uint64_t>(number));
		trouble.notify_all();
		lockWork.notify_all();
	}

	/// The kernel adds SIGKILL to what waits for a thread when any signal is going to end it.
	static bool isKilled(pid_t thread) {
		char path[64];
		snprintf(path, sizeof(path), "/proc/%d/status", static_cast<int>(thread));
		std::unique_ptr<FILE, int (*)(FILE*)> const status{fopen(path, "re"), fclose};
		if (!status) return false;
		char line[256];
		while (fgets(line, sizeof(line), status.get())) {
			if (strncmp(line, "SigPnd:", 7) != 0 && strncmp(line, "ShdPnd:", 7) != 0) continue;
			if (strtoull(line + 7, nullptr, 16) & (1ULL << (SIGKILL - 1))) return true;
		}
		return false;
	}

	static inline uint64_t lastNumber{0};
	static inline std::unordered_map<uint64_t, std::shared_ptr<Asked>> waiting;
	static inline std::set<uint64_t> interrupted;

	std::shared_ptr<Asked> _asked;
};

/// Makes a function that takes a Question one that libfuse can call.
template <auto Operation>
struct Asking;
template <typename... Args, void (*Operation)(Question const&, Args...)>
struct Asking<Operation> {
	static void call(fuse_req_t request, Args... arguments) { Operation(Question{request}, arguments...); }
};

// As the functions of libfuse. They return 0 if the kernel has got the answer. What it was given has to be taken back
// otherwise, which is done here for entries.

void forgetNode(fuse_ino_t inode, uint64_t lookups);

int fuse_reply_err(Question const& question, int error) {
	auto* const request = question.take();
	return request ? ::fuse_reply_err(request, error) : -ENOENT;
}
int fuse_reply_entry(Question const& question, fuse_entry_param const* entry) {
	auto* const request = question.take();
	int const result = request ? ::fuse_reply_entry(request, entry) : -ENOENT;
	if (result != 0 && entry->ino != 0) forgetNode(entry->ino, 1);
	return result;
}
int fuse_reply_create(Question const& question, fuse_entry_param const* entry, fuse_file_info const* info) {
	auto* const request = question.take();
	return request ? ::fuse_reply_create(request, entry, info) : -ENOENT;
}
int fuse_reply_open(Question const& question, fuse_file_info const* info) {
	auto* const request = question.take();
	return request ? ::fuse_reply_open(request, info) : -ENOENT;
}
int fuse_reply_attr(Question const& question, struct stat const* attributes, double timeout) {
	auto* const request = question.take();
	return request ? ::fuse_reply_attr(request, attributes, timeout) : -ENOENT;
}
int fuse_reply_readlink(Question const& question, char const* target) {
	auto* const request = question.take();
	return request ? ::fuse_reply_readlink(request, target) : -ENOENT;
}
int fuse_reply_write(Question const& question, size_t count) {
	auto* const request = question.take();
	return request ? ::fuse_reply_write(request, count) : -ENOENT;
}
int fuse_reply_statfs(Question const& question, struct statvfs const* space) {
	auto* const request = question.take();
	return request ? ::fuse_reply_statfs(request, space) : -ENOENT;
}
int fuse_reply_lock(Question const& question, struct flock const* lock) {
	auto* const request = question.take();
	return request ? ::fuse_reply_lock(request, lock) : -ENOENT;
}
int fuse_reply_buf(Question const& question, char const* data, size_t size) {
	auto* const request = question.take();
	return request ? ::fuse_reply_buf(request, data, size) : -ENOENT;
}
int fuse_reply_iov(Question const& question, iovec const* parts, int count) {
	auto* const request = question.take();
	return request ? ::fuse_reply_iov(request, parts, count) : -ENOENT;
}

// ---- Requests -------------------------------------------------------------------------------------------------------

// "add" returns a reference, so without the move they would be copied
// cppcheck-suppress-begin returnStdMoveLocal
Request walk(uint32_t fid, uint32_t newFid) { return std::move(Request{Walk}.add(fid).add(newFid).add(uint16_t{0})); }
Request walk(uint32_t fid, uint32_t newFid, std::string_view name) {
	return std::move(Request{Walk}.add(fid).add(newFid).add(uint16_t{1}).add(name));
}
Request getAttr(uint32_t fid) { return std::move(Request{GetAttr}.add(fid).add(AllAttributes)); }
/// For the fid of a node, which keeps the file watched. If the server tells no news, this is a normal getAttr.
Request getAttrAndWatch(uint32_t fid) {
	return std::move(Request{GetAttr}.add(fid).add(AllAttributes | (options.news ? WatchAttribute : 0)));
}
Request read(uint32_t fid, uint64_t offset, uint32_t size) {
	return std::move(Request{Read}.add(fid).add(offset).add(size));
}
// cppcheck-suppress-end returnStdMoveLocal

// ---- Files ----------------------------------------------------------------------------------------------------------

struct Block {
	uint64_t    offset;
	uint32_t    size;
	unsigned    changes;
	bool        isHere{false};
	Response    response;
	std::string_view data;
	int         error{0};
	std::vector<std::function<void(Block&)>> waiting;
};

/// A file that was opened and read while it was looked up
struct Ahead {
	uint32_t               fid;
	std::shared_ptr<Block> block;
	Clock::time_point      until;
};

/// What a name in a directory was when the server was asked last
struct Child {
	uint64_t          inode{0};  ///< 0 if there was none
	Clock::time_point until{};   ///< Afterwards this is only good to find the node
};

struct Attributes : stat {
	bool isWatched{false};  ///< Whether the server tells changes, for the fid that was asked with
};

struct Entry;

/// Data that is being written, or waits for that
struct Writing {
	uint64_t             offset;
	size_t               size;
	std::vector<Request> request;  ///< Until it is sent

	bool overlaps(Writing const& other) const {
		return offset < other.offset + other.size && other.offset < offset + size;
	}
};

struct OpenFile;

/// Locks of 'flock' belong to the open file, those of 'fcntl' to what the kernel says: a process, or an open file too.
struct LockOwner {
	uint64_t number;
	bool     isFlock;

	bool operator==(LockOwner const& other) const { return number == other.number && isFlock == other.isFlock; }
};

/// A range of a file, both ends included
struct HeldLock {
	OpenFile*  file;  ///< It was taken through
	LockOwner  owner;
	uint64_t   first;
	uint64_t   last;
	bool       isExclusive;
	uint32_t   process;
	uint64_t   id{0};              ///< Changes when the range does
	bool       isWanting{false};   ///< Not taken again yet, as the server still has it for the old connection
	std::chrono::nanoseconds sureUntil{0};  ///< If it is wanting: this client certainly had it then
};

/// Where a file is
struct Place {
	uint64_t    directory{0};  ///< Its inode number
	std::string name;

	bool operator==(Place const& other) const { return directory == other.directory && name == other.name; }
};

struct Node {
	uint32_t    fid{NoFid};
	uint64_t    lookups{0};
	struct stat attributes{};
	bool        isWatched{false};      ///< The server tells when this changes
	Clock::time_point until{};         ///< How long the attributes can be used, if it is watched
	std::unordered_map<std::string, Child> children;  ///< Of a directory that is watched
	std::shared_ptr<std::deque<Entry>> listing;       ///< Of a directory: valid as long as 'names'
	std::list<Writing> writes;      ///< Sent, without a response yet
	std::list<Writing> laterWrites;  ///< Those of a place that is being written: servers promise no order for them
	bool isWriting() const { return !writes.empty() || !laterWrites.empty(); }
	std::deque<std::pair<Question, size_t>> held;  ///< Those of them that a program still waits for, and their sizes
	unsigned    changes{0};   ///< Counts what makes data that was read before useless
	unsigned    ownChanges{0};  ///< Counts those by programs of this mount, which the kernel knows first
	int         error{0};     ///< Of a write that was already reported as done
	std::vector<Place> places;  ///< To find it again on a new connection, the last one first. Hard links are others
	std::vector<HeldLock> locks;
	bool        wasLocked{false};  ///< By a program of this mount
	off_t       kernelSize{0};  ///< The kernel knows that the file is at least this long, see refreshLocked()
	off_t       kernelMost{0};  ///< The kernel can believe that it is this long, see correctSize()
	bool        isStale{false};       ///< It was not found again, so the server does not know the fid
	Clock::time_point wroteAt{};      ///< When the server confirmed a write that was not synced since
	Clock::time_point unsafeUntil{};  ///< The server may have lost such a write
	std::string target;       ///< Of a symbolic link, once it was read
	int         habit{0};     ///< Of a directory: how often files were opened after they were looked up
	std::optional<std::set<std::string, std::less<>>> names;  ///< Of a directory: all that can exist
	Clock::time_point namesUntil;
	std::shared_ptr<Ahead> ahead;
	std::vector<std::function<void()>> written;  ///< What waits for writing to be done
	size_t      pins{0};      ///< Who needs the node, and its fid if it has one
	std::optional<std::list<Node*>::iterator> awake;  ///< Where it is in 'awake'
	std::vector<std::function<void(int)>> wakers;     ///< What waits for a fid, see wake()
	Node*       waitsFor{nullptr};  ///< The directory that needs a fid first
};

struct OpenFile {
	OpenFile(Node* ofNode, uint32_t itsFid) : node{ofNode}, fid{itsFid} { ++node->pins; }
	~OpenFile() { --node->pins; }
	OpenFile(OpenFile const&) = delete;
	OpenFile& operator=(OpenFile const&) = delete;

	Node*    node;
	uint32_t fid;
	bool     hasWritten{false};
	uint64_t next{0};       ///< Where a program that reads in order goes on
	bool     isSequential{true};
	std::vector<std::shared_ptr<Block>> blocks;  ///< Read ahead, or about to arrive
	uint32_t flags{O_RDONLY};  ///< To open it again
	bool     isUnsafe{false};  ///< The server may have lost what was written
	bool     isLockLost{false};  ///< Somebody else may have got a lock of it. The server does not know the fid then
	size_t   uses{0};          ///< Requests that would harm another file if it had this fid
	bool     isClosing{false};  ///< Once there are none
	uint64_t number{++lastNumber};  ///< Never used again, unlike the address

	static inline uint64_t lastNumber{0};
};

struct Entry {
	std::string name;
	uint32_t    fid{NoFid};
	uint8_t     type{0};
	uint64_t    inode{0};
	int         error{0};
	bool        isHere{false};  ///< The attributes have arrived, and the server knows the fid
	Attributes  attributes{};
	uint64_t    since{0};  ///< When the attributes were asked for, see changed()
};

struct OpenDirectory {
	explicit OpenDirectory(Node* ofNode) : node{ofNode} { ++node->pins; }
	~OpenDirectory() { --node->pins; }
	OpenDirectory(OpenDirectory const&) = delete;
	OpenDirectory& operator=(OpenDirectory const&) = delete;

	Node*              node;
	uint64_t           since{0};       ///< When the listing was asked for, see changed()
	uint32_t           fid{NoFid};
	std::deque<Entry>  entries;
	size_t             taken{0};       ///< Entries that a program has got, or more
	std::optional<uint64_t> next{};    ///< Where to go on, if the program has to take entries first
	size_t             pending{0};     ///< Batches that have not been answered
	bool               isComplete{false};
	bool               isLearned{false};
	bool               isReleased{false};
	int                error{0};
	std::vector<std::function<void()>> waiting;
};

Node root;
std::list<Node*> awake;  ///< Nodes with a fid, but the root. Those that were used last are at the end
std::unordered_map<uint64_t, Node*> nodes;  ///< By inode number
std::set<OpenFile*> openFiles;              ///< Those that the server has opened
std::set<OpenDirectory*> openDirectories;

OpenFile* findOpen(OpenFile* file, uint64_t number) {
	return openFiles.count(file) != 0 && file->number == number ? file : nullptr;
}
OpenFile* newOpenFile(Node* node, uint32_t fid) {
	return new OpenFile{node, fid};
}

Node* nodeOf(fuse_ino_t inode) { return inode == FUSE_ROOT_ID ? &root : reinterpret_cast<Node*>(inode); }

// ---- Memory ---------------------------------------------------------------------------------------------------------
//
// The server tells what others change, so this program can answer the kernel for a while without asking. The kernel is
// allowed to do that only for a moment: so nothing has to be taken back from it, which could wait for an operation that
// waits for this program.

/// Changes are counted, of others and own ones, so that an answer is not remembered if it can be older than a change.
uint64_t changeCount{0};
uint64_t allChanged{0};  ///< Count when any file may have changed
/// Count of the last change of each inode number, since 'allChanged'
std::unordered_map<uint64_t, uint64_t> changedAt;

Clock::time_point rememberedUntil{};  ///< Nothing is remembered for longer
Clock::time_point heardAt{};          ///< All that the server knew then has arrived here
bool     isListening{false};          ///< A request for news waits at the server
uint64_t listenCount{0};
bool     isProbing{false};

Clock::duration seconds(double value) {
	return std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(value));
}

/// Whether nothing was missed: a broken network looks like one where nothing changes.
bool isInTouch() { return isListening && Clock::now() < heardAt + seconds(options.silence); }

/// Ask for a sign of the server. The answer to a request for news that was waiting before would come first.
void probe() {
	if (isProbing || !isListening) return;
	isProbing = true;
	server->send(together(getAttr(root.fid)), [sent = Clock::now(), count = listenCount](Responses& responses) {
		isProbing = false;
		if (!responses[0].error() && isListening && count == listenCount) heardAt = std::max(heardAt, sent);
	});
}

bool wasChanged(uint64_t inode, uint64_t since) {
	if (allChanged > since) return true;
	auto const found = changedAt.find(inode);
	return found != changedAt.end() && found->second > since;
}

/// How long to remember an answer to what was asked at 'since'.
Clock::time_point timeLimit(Node const& node, uint64_t since) {
	if (!options.news || !node.isWatched || wasChanged(node.attributes.st_ino, since)) return {};
	auto const until = Clock::now() + seconds(options.remember);
	rememberedUntil = std::max(rememberedUntil, until);
	if (!isInTouch()) probe();
	return until;
}

/// Whether the attributes can be used without asking.
bool isKnown(Node const& node) {
	return options.news && node.isWatched && !node.isWriting() && Clock::now() < node.until && isInTouch();
}

void forgetNames(Node& directory) {
	directory.names.reset();
	directory.listing.reset();
	for (auto& child : directory.children) child.second.until = {};
}

/// The attributes of a file have changed, or are about to.
void changed(Node& node) {
	if (!options.news) return;
	node.until = {};
	if (changedAt.size() > 10'000) {
		changedAt.clear();
		allChanged = ++changeCount;
	}
	changedAt[node.attributes.st_ino] = ++changeCount;
}

void forgetAll() {
	allChanged = ++changeCount;
	changedAt.clear();
	for (auto const& [inode, node] : nodes) {
		if (!node) continue;
		node->until = {};
		++node->changes;
		forgetNames(*node);
	}
}

/// What a name was the last time, or null
Node* lastChild(Node const& directory, std::string const& name) {
	auto const child = directory.children.find(name);
	if (child == directory.children.end()) return nullptr;
	auto const node = nodes.find(child->second.inode);
	return node == nodes.end() ? nullptr : node->second;
}

/// The node is not there any more.
void unplace(Node& node, Node const& directory, std::string const& name) {
	auto const found = std::find(node.places.begin(), node.places.end(), Place{directory.attributes.st_ino, name});
	if (found != node.places.end()) node.places.erase(found);
}

/// Remember where a node is.
void place(Node& node, Node& directory, std::string const& name) {
	if (&node == &root) return;
	unplace(node, directory, name);
	constexpr size_t MaxPlaces = 16;  // Backups can make thousands of links to a file
	if (node.places.size() >= MaxPlaces) node.places.erase(node.places.begin());
	node.places.push_back({directory.attributes.st_ino, name});
	directory.children[name].inode = node.attributes.st_ino;
}

/// What a name is, if it can be used without asking
std::optional<Child> knownChild(Node const& directory, std::string const& name) {
	if (!options.news || !directory.isWatched || !isInTouch()) return {};
	auto const child = directory.children.find(name);
	if (child == directory.children.end() || Clock::now() >= child->second.until) return {};
	return child->second;
}

void learnChild(Node& directory, std::string const& name, uint64_t inode, uint64_t since) {
	if (!options.news || !directory.isWatched) return;
	if (directory.children.size() > 100'000) directory.children.clear();
	directory.children[name] = {inode, timeLimit(directory, since)};
}

/// Seconds that the kernel may use attributes that have just been read, or are known
double timeOf(Node const& node) {
	// Several programs that lock it ask at the same time. If the kernel remembered this, it could give one of them the
	// old size while it stores the new one for another. To ask again is quick, as this program knows the answer
	if (node.wasLocked) return 0;
	if (!options.news || !node.isWatched) return options.timeout;
	return Clock::now() < node.until ? options.kernelTime : 0;
}
double timeOf(Node const& directory, std::string const& name) {
	if (!options.news || !directory.isWatched) return options.timeout;
	auto const child = directory.children.find(name);
	return child != directory.children.end() && Clock::now() < child->second.until ? options.kernelTime : 0;
}

/// One change that the server tells
void takeNews(uint8_t kind, uint64_t inode, std::string const& name) {
	constexpr uint8_t Attributes = 0, Content = 1, Name = 2;
	if (kind > Name) {
		forgetAll();
		return;
	}
	auto const found = nodes.find(inode);
	if (found == nodes.end() || !found->second) {  // An answer about it may be on its way
		Node unknown;
		unknown.attributes.st_ino = inode;
		changed(unknown);
		return;
	}
	auto& node = *found->second;
	changed(node);
	if (kind == Content) ++node.changes;
	if (kind == Attributes || (kind == Name && name.empty())) {
		forgetNames(node);  // Permissions of a directory decide whether its names can be used
	} else if (kind == Name) {
		node.listing.reset();
		if (node.names) node.names->emplace(name);  // It can exist
		if (auto const child = node.children.find(name); child != node.children.end()) {
			child->second.until = {};
		}
		if (auto* const file = lastChild(node, name)) changed(*file);  // Its number of links
	}
}

uint32_t newsFid{NoFid};

/// Have the server answer when something has changed, again and again.
void listen() {
	isListening = true;
	++listenCount;
	server->send(together(read(newsFid, 0, NewsSize)), [sent = Clock::now()](Responses& responses) {
		auto& news = responses[0];
		isListening = false;
		if (news.error()) {  // Such as the end of the connection. Without news, only what was just read can be used
			forgetAll();
			return;
		}
		auto const size = news.get<uint32_t>();
		for (size_t left = size; left > 0 && !news.isShort();) {
			auto const kind = news.get<uint8_t>();
			news.get<uint8_t>();
			news.get<uint32_t>();
			auto const inode = news.get<uint64_t>();
			std::string const name{news.bytes(news.get<uint16_t>())};
			left -= std::min(left, 16 + name.size());
			takeNews(kind, inode, name);
		}
		if (news.isShort()) forgetAll();
		// If there was room for more, this was all that the server knew
		if (size + 16 + 255 <= NewsSize) heardAt = std::max(heardAt, sent);
		listen();
	}, {Purpose::News});
}

/// As long as something is remembered, make sure that the server is still there.
[[noreturn]] void keepInTouch() {
	while (true) {
		std::this_thread::sleep_for(seconds(std::min(options.silence / 2, 10.0)));
		std::lock_guard lock{state};
		if (Clock::now() < rememberedUntil) probe();
		// To know later that the server was there until a moment ago, see reclaimFlags()
		bool const hasLocks = std::any_of(openFiles.begin(), openFiles.end(),
				[](OpenFile const* file) { return !file->node->locks.empty(); });
		if (hasLocks && !server->isParked()) server->send(together(getAttr(root.fid)), [](Responses&) {});
	}
}

// ---- Answers about files --------------------------------------------------------------------------------------------

bool readAttributes(Response& response, Attributes& to) {
	if (response.error()) return false;
	auto const valid = response.get<uint64_t>();
	response.get<uint8_t>();   // qid
	response.get<uint32_t>();
	to = {};
	to.isWatched = (valid & WatchAttribute) != 0;
	to.st_ino = response.get<uint64_t>();
	to.st_mode = response.get<uint32_t>();
	to.st_uid = response.get<uint32_t>();
	to.st_gid = response.get<uint32_t>();
	to.st_nlink = response.get<uint64_t>();
	to.st_rdev = response.get<uint64_t>();
	to.st_size = static_cast<off_t>(response.get<uint64_t>());
	to.st_blksize = static_cast<blksize_t>(response.get<uint64_t>());
	to.st_blocks = static_cast<blkcnt_t>(response.get<uint64_t>());
	for (auto* time : {&to.st_atim, &to.st_mtim, &to.st_ctim}) {
		time->tv_sec = static_cast<time_t>(response.get<uint64_t>());
		time->tv_nsec = static_cast<int64_t>(response.get<uint64_t>());
	}
	return !response.isShort();
}

/// They are what the kernel is told next, but it does not have to use them.
void setAttributes(Node& node, struct stat const& attributes) {
	node.attributes = attributes;
	node.kernelSize = std::min(node.kernelSize, attributes.st_size);
	node.kernelMost = std::max(node.kernelMost, attributes.st_size);
}

/// Take the attributes of a known node, that were asked for at 'since'. The number of a file never changes: nodes are
/// found by it, so with another one, a node would be deleted that is still in use.
bool readAttributes(Response& response, Node& node, uint64_t since) {
	Attributes attributes;
	if (!readAttributes(response, attributes) || attributes.st_ino != node.attributes.st_ino) return false;
	setAttributes(node, attributes);
	if (attributes.isWatched) node.isWatched = true;
	node.until = attributes.st_nlink > 0 ? timeLimit(node, since) : Clock::time_point{};  // The server tells no news then
	return true;
}

/// Do something once nothing is being written to the file, so that the server knows its size and content.
void onceWritten(Node& node, std::function<void()> what) {
	if (!node.isWriting()) {
		what();
	} else {
		node.written.push_back(std::move(what));
	}
}

// ---- Fids -----------------------------------------------------------------------------------------------------------
//
// The kernel remembers as many files as there is memory for, and a server allows a connection only so many fids. So
// this program gives back the fids of files that were not used for longest, which are asleep then. When such a file is
// used again, it is looked for by its name, and has to be the same one. That takes a round trip for each directory
// above it that is asleep too.

/// The file is used now.
void touch(Node& node) {
	if (node.awake) awake.splice(awake.end(), awake, *node.awake);
}
void setAwake(Node& node, uint32_t fid) {
	node.fid = fid;
	node.isStale = false;
	node.awake = awake.insert(awake.end(), &node);
}
/// The caller takes care of its fid.
void leaveAwake(Node& node) {
	if (node.awake) awake.erase(*std::exchange(node.awake, {}));
}

/// Whether only its fid would be missing to use it
bool canSleep(Node const& node, std::unordered_set<uint32_t> const& fidsInUse) {
	return node.pins == 0 && !node.isStale && !node.isWriting() && !node.places.empty()
			&& (!node.ahead || node.ahead->until < Clock::now()) && fidsInUse.count(node.fid) == 0;
}

/// Give fids back if there are too many. To be called before new ones are taken.
void makeRoom() {
	static size_t tryAgainAt = 0;  // It takes long to find out that all are in use
	auto const count = server->countFids();
	if (count <= options.maxFids) tryAgainAt = 0;
	if (count <= options.maxFids || count < tryAgainAt || server->isParked()) return;

	size_t const surplus = count - options.maxFids + options.maxFids / 32;
	auto const inUse = server->fidsInUse();
	std::vector<uint32_t> fids;
	for (size_t left = std::min(awake.size(), 4 * surplus); left > 0 && fids.size() < surplus; --left) {
		auto& node = *awake.front();
		if (!canSleep(node, inUse)) {
			touch(node);
			continue;
		}
		if (auto const ahead = std::exchange(node.ahead, {})) fids.push_back(ahead->fid);
		fids.push_back(std::exchange(node.fid, NoFid));
		leaveAwake(node);
		// The server tells no news about it from now on
		node.isWatched = false;
		node.until = {};
		forgetNames(node);
	}
	if (fids.size() < surplus) tryAgainAt = count + options.maxFids / 32;
	server->clunk(fids);
}

void wakeBy(Node& node, std::vector<Place> places);

/// Have the server know a file again, and then call 'done', with an error number if that failed.
void wake(Node& node, std::function<void(int)> done) {
	if (node.fid != NoFid) {
		touch(node);
		done(0);
		return;
	}
	node.wakers.push_back(std::move(done));
	if (node.wakers.size() > 1) return;
	++node.pins;
	wakeBy(node, node.places);
}

void finishWaking(Node& node, int error) {
	--node.pins;
	for (auto& done : std::exchange(node.wakers, {})) done(error);
}

/// Look for the file by the last of these places, or by the others if it is not there any more.
void wakeBy(Node& node, std::vector<Place> places) {
	if (node.fid != NoFid || places.empty()) {  // It can have got one by a lookup meanwhile
		finishWaking(node, node.fid != NoFid ? 0 : ESTALE);
		return;
	}
	auto const place = std::move(places.back());
	places.pop_back();
	auto const found = nodes.find(place.directory);
	auto* const directory = found == nodes.end() ? nullptr : found->second;
	// What others have moved can be remembered in places that are below each other
	auto const* above = directory;
	while (above && above != &node) above = above->waitsFor;
	if (!directory || above) {
		wakeBy(node, std::move(places));
		return;
	}
	node.waitsFor = directory;
	++directory->pins;
	wake(*directory, [=, &node, places = std::move(places)](int error) mutable {
		node.waitsFor = nullptr;
		if (error) {
			--directory->pins;
			error == ESTALE ? wakeBy(node, std::move(places)) : finishWaking(node, error);
			return;
		}
		auto const fid = server->newFid();
		server->send(together(walk(directory->fid, fid, place.name), getAttrAndWatch(fid)),
				[=, &node, places = std::move(places)](Responses& responses) {
			--directory->pins;
			Attributes attributes;
			int const problem = responses[0].error();
			if (problem) {
				server->forget(fid);
				bool const isGone = problem == ENOENT || problem == ENOTDIR || problem == ESTALE;
				isGone ? wakeBy(node, places) : finishWaking(node, problem);
				return;
			}
			bool const isRead = readAttributes(responses[1], attributes);
			bool const isSame = isRead && attributes.st_ino == node.attributes.st_ino
					&& (attributes.st_mode & S_IFMT) == (node.attributes.st_mode & S_IFMT);
			if (!isSame || node.fid != NoFid) {
				server->clunk(fid);
				wakeBy(node, places);
				return;
			}
			setAwake(node, fid);
			if (node.lookups == 0) leaveAwake(node);  // Forgotten meanwhile
			// The attributes stay the old ones: open() compares them, to know whether the kernel has the right content
			node.isWatched = attributes.isWatched;
			finishWaking(node, 0);
		});
	});
}

/// Whether the server knows these files. If not, this does 'again' once it does, or answers with an error. To be called
/// before the fids of nodes are used. What 'again' needs has to be copied.
bool areAwake(Question const& request, std::initializer_list<Node*> wanted, std::function<void()> again) {
	for (auto* const node : wanted) touch(*node);
	makeRoom();
	for (auto* const node : wanted) {
		if (node->fid != NoFid) continue;
		wake(*node, [=, again = std::move(again)](int error) {
			if (error) {
				fuse_reply_err(request, error);
			} else if (!request.isAnswered()) {  // Otherwise the kernel may have forgotten the other files
				again();
			}
		});
		return false;
	}
	return true;
}

/// The file that a new fid is for. If it is known already, the fid is not needed.
Node* remember(uint32_t fid, Attributes const& attributes, uint64_t since) {
	auto& node = nodes[attributes.st_ino];
	if (attributes.st_ino == root.attributes.st_ino) {
		server->clunk(fid);
		return &root;
	}
	if (node && node->fid != NoFid && !node->isStale) {
		server->clunk(fid);
		touch(*node);
	} else {
		if (!node) node = new Node;
		if (node->fid != NoFid) server->forget(node->fid);  // The server does not know it
		leaveAwake(*node);
		setAwake(*node, fid);
		node->isWatched = attributes.isWatched;
	}
	setAttributes(*node, attributes);
	node->until = timeLimit(*node, since);
	++node->lookups;
	return node;
}

fuse_entry_param entryOf(Node const& node, Node const& directory, std::string const& name) {
	fuse_entry_param entry{};
	entry.ino = reinterpret_cast<fuse_ino_t>(&node);
	entry.attr = node.attributes;
	entry.attr_timeout = timeOf(node);
	entry.entry_timeout = timeOf(directory, name);
	return entry;
}

void confirmEntry(Question const& request, Node* node, Node* directory, std::string const& name) {
	if (!node->isWriting()) {
		auto const entry = entryOf(*node, *directory, name);
		fuse_reply_entry(request, &entry);
		return;
	}
	onceWritten(*node, [=] {
		server->send(together(getAttrAndWatch(node->fid)), [=, since = changeCount](Responses& responses) {
			readAttributes(responses[0], *node, since);
			auto const entry = entryOf(*node, *directory, name);
			fuse_reply_entry(request, &entry);
		});
	});
}

void dropAhead(Node& node) {
	if (auto const ahead = std::exchange(node.ahead, {})) server->clunk(ahead->fid);
}

void arrive(Block& block, Response&& response);

/// A name was added to or removed from a directory by this client, or is about to be.
void changeNames(Node& directory, std::string_view name, bool exists) {
	directory.listing.reset();
	if (!directory.names) return;
	if (exists) {
		directory.names->emplace(name);
	} else if (auto const found = directory.names->find(name); found != directory.names->end()) {
		directory.names->erase(found);
	}
}
/// To be called before the request for it is sent: the answers to later ones are new enough.
void aboutToChange(Node& directory, std::string const& name) {
	if (!options.news) return;
	changed(directory);
	directory.listing.reset();
	if (auto* const file = lastChild(directory, name)) changed(*file);
	if (auto const child = directory.children.find(name); child != directory.children.end()) {
		child->second.until = {};
	}
}
void learnNames(Node& directory, std::set<std::string, std::less<>> names, uint64_t since) {
	auto until = Clock::now() + seconds(options.timeout);
	if (options.news && directory.isWatched) {
		until = timeLimit(directory, since);
		if (until == Clock::time_point{}) return;
	}
	directory.names = std::move(names);
	directory.namesUntil = until;
}
bool hasKnownNames(Node const& directory) {
	return options.knowNames && directory.names && Clock::now() < directory.namesUntil
			&& (!options.news || !directory.isWatched || isInTouch());
}

void replyMissing(Question const& request, double time) {
	if (!options.news || time == 0) {
		fuse_reply_err(request, ENOENT);
		return;
	}
	fuse_entry_param missing{};
	missing.entry_timeout = time;
	fuse_reply_entry(request, &missing);
}

void forgetLocks(OpenFile const& file);
bool releaseAnyLock(OpenFile* file, std::function<void()> done);

void closeFile(OpenFile* file) {
	onceWritten(*file->node, [=] {
		file->isClosing = file->uses > 0;
		if (file->isClosing) return;
		// The server would do that with the clunk. But that gets lost with a connection, and then it keeps the locks
		auto const goOn = [=] { closeFile(file); };
		if (releaseAnyLock(file, goOn)) return;
		server->clunk(file->fid);
		forgetLocks(*file);
		openFiles.erase(file);
		delete file;
	});
}
/// The server has opened it. Close it again if nobody waits for it any more.
void replyOpened(Question const& request, OpenFile* file, fuse_file_info const& info) {
	file->isUnsafe = Clock::now() < file->node->unsafeUntil;
	openFiles.insert(file);
	if (fuse_reply_open(request, &info) != 0) closeFile(file);
}

// ---- Files that got shorter -----------------------------------------------------------------------------------------
//
// The kernel reads and appends up to the size that it knows. This program can tell it that a file is longer, but not
// that it is shorter: it only believes that as an answer to a question of its own, and only if nothing else was told
// about the file meanwhile. So somebody has to ask before a program gets a lock. It is another process: if this one
// is killed while a thread of it waits for the mount, it can never end, and all that use the mount hang. The other
// process does not have the connection to the kernel open, so that ends with this one. It looks for a name that
// nobody else finds, as the file can have been renamed or removed.

constexpr char MeasuredName[] = ".mount.9pfuse-measured";

struct Measured {
	uint64_t number;  ///< Of the question
	int      error;
	uint64_t inode;
	off_t    size;    ///< As the kernel knows it now
};

/// The file that the other process asks for
struct Measuring {
	uint64_t inode;
	unsigned ownChanges;  ///< When its attributes were read
	off_t    size{-1};    ///< The latest answer: others can have changed it since
};
std::optional<Measuring> measuring;
pid_t    measurer{0};         ///< The other process, or 0 if there is none
int      measurerSocket{-1};  ///< This and the numbers are only used by the thread of refreshLocked()
uint64_t measureNumber{0};
uint64_t measuredNumber{0};

/// The other process. The socket ends when this one does.
[[noreturn]] void measure(int channel, std::string const& path) {
	// Above all, not the connection to the kernel
	if (dup2(channel, 0) != 0 || close_range(3, ~0U, 0) != 0 || chdir("/") != 0) _exit(1);
	uint64_t number;
	while (recv(0, &number, sizeof(number), 0) == sizeof(number)) {
		struct statx found{};
		// Only the lookup asks this program. Then it is what the kernel knows
		bool const isFound = statx(AT_FDCWD, path.c_str(), AT_STATX_DONT_SYNC | AT_SYMLINK_NOFOLLOW,
				STATX_SIZE | STATX_INO, &found) == 0;
		Measured const answer{number, isFound ? 0 : errno, found.stx_ino, static_cast<off_t>(found.stx_size)};
		if (send(0, &answer, sizeof(answer), MSG_NOSIGNAL) != sizeof(answer)) break;
	}
	_exit(0);
}

/// Before there are other threads. Without it, all goes on as well as it can.
void startMeasuring(std::string const& mountPoint) {
	int channel[2];
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, channel) != 0) {
		report("can not learn when locked files get shorter", LOG_WARNING);
		return;
	}
	auto const path = mountPoint + "/" + MeasuredName;
	auto const process = fork();
	if (process == 0) measure(channel[1], path);
	close(channel[1]);
	if (process < 0) {
		close(channel[0]);
		report("can not learn when locked files get shorter", LOG_WARNING);
		return;
	}
	// Whoever makes a file in the root of the mount keeps it waiting, for as long as the server is away
	timeval const limit{2, 0};
	setsockopt(channel[0], SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
	measurerSocket = channel[0];
	measurer = process;
}

/// Answer the other process. A program that changes the file at this moment knows its size better.
void replyMeasured(Question const& request) {
	auto const found = measuring ? nodes.find(measuring->inode) : nodes.end();
	auto* const node = found == nodes.end() ? nullptr : found->second;
	if (!node || node->isWriting() || node->ownChanges != measuring->ownChanges) {
		fuse_reply_err(request, ENOENT);
		return;
	}
	fuse_entry_param entry{};
	entry.ino = reinterpret_cast<fuse_ino_t>(node);
	entry.attr = node->attributes;
	measuring->size = node->attributes.st_size;
	++node->lookups;
	fuse_reply_entry(request, &entry);
}

/// Have the other process ask, without the lock of 'state'. Returns what it saw, if it was in time.
std::optional<Measured> askMeasurer() {
	auto const number = ++measureNumber;
	Measured answer{};
	while (measuredNumber + 1 < number) {  // It was too slow the last time
		if (recv(measurerSocket, &answer, sizeof(answer), MSG_DONTWAIT) != sizeof(answer)) break;
		measuredNumber = answer.number;
	}
	if (measuredNumber + 1 < number) {
		--measureNumber;
		return {};
	}
	if (send(measurerSocket, &number, sizeof(number), MSG_NOSIGNAL) == sizeof(number)) {
		auto const size = recv(measurerSocket, &answer, sizeof(answer), 0);
		if (size == sizeof(answer)) {
			measuredNumber = number;
			return answer;
		}
		if (size < 0 && (errno == EAGAIN || errno == EINTR)) return {};
	}
	report("can not learn any more when locked files get shorter: the process for that has ended", LOG_WARNING);
	close(measurerSocket);
	std::lock_guard lock{state};
	waitpid(measurer, nullptr, WNOHANG);
	measurer = 0;
	return {};
}

/// Have the kernel learn that a file is shorter than it may believe. Returns whether it knows the size now.
bool correctSize(std::unique_lock<std::recursive_mutex>& lock, uint64_t inode, unsigned ownChanges) {
	if (measurer == 0) return false;
	measuring = Measuring{inode, ownChanges};
	bool isRight = false;
	// A program that opens the file or writes at the same moment can make the kernel ignore the answer
	for (int attempt = 0; attempt < 3 && !isRight && measurer != 0; ++attempt) {
		lock.unlock();
		auto const answer = askMeasurer();
		if (answer && !answer->error) {  // Or the kernel would remember the file for that name
			fuse_lowlevel_notify_inval_entry(session, FUSE_ROOT_ID, MeasuredName, sizeof(MeasuredName) - 1);
		}
		lock.lock();
		if (!answer || answer->error) break;
		isRight = answer->inode == inode && answer->size == measuring->size;
	}
	auto const size = std::exchange(measuring, {})->size;
	auto const found = nodes.find(inode);
	if (isRight && found != nodes.end() && found->second && found->second->ownChanges == ownChanges
			&& found->second->attributes.st_size == size) {
		found->second->kernelSize = found->second->kernelMost = size;
	}
	return isRight;
}

void lookup(Question const& request, fuse_ino_t parent, char const* name) {
	std::lock_guard lock{state};
	if (measurer != 0 && parent == FUSE_ROOT_ID && request.asker() == measurer) {
		replyMeasured(request);
		return;
	}
	auto& directory = *nodeOf(parent);
	touch(directory);
	if (hasKnownNames(directory) && directory.names->find(name) == directory.names->end()) {
		replyMissing(request, options.kernelTime);
		return;
	}
	if (auto const child = knownChild(directory, name)) {
		if (child->inode == 0) {
			replyMissing(request, options.kernelTime);
			return;
		}
		if (auto* const node = lastChild(directory, name); node && isKnown(*node)) {
			++node->lookups;
			touch(*node);
			auto const entry = entryOf(*node, directory, name);
			fuse_reply_entry(request, &entry);
			return;
		}
	}
	if (!areAwake(request, {&directory}, [=, name = std::string{name}] { lookup(request, parent, name.c_str()); })) {
		return;
	}
	auto const fid = server->newFid();
	auto requests = together(walk(directory.fid, fid, name), getAttrAndWatch(fid));
	uint32_t opened = NoFid;
	constexpr uint32_t Size = 64 * 1024;
	if (options.openAhead && directory.habit > 1) {
		--directory.habit;
		opened = server->newFid();
		requests.push_back(walk(directory.fid, opened, name));
		requests.push_back(std::move(Request{LOpen}.add(opened).add(uint32_t{O_RDONLY})));
		requests.push_back(read(opened, 0, Size));
	}
	server->send(std::move(requests), [=, name = std::string{name}, directory = &directory, since = changeCount]
			(Responses& responses) {
		std::shared_ptr<Ahead> ahead;
		if (opened != NoFid) {
			if (responses[2].error()) {
				server->forget(opened);
			} else if (responses[3].error() || responses[4].error()) {
				server->clunk(opened);
			} else {
				ahead = std::make_shared<Ahead>();
				ahead->fid = opened;
				ahead->block = std::make_shared<Block>();
				ahead->block->size = Size;
				ahead->until = Clock::now() + std::chrono::seconds{1};
				arrive(*ahead->block, std::move(responses[4]));
			}
		}
		Attributes attributes;
		int error = responses[0].error();
		if (error) {
			server->forget(fid);
		} else if (!readAttributes(responses[1], attributes)) {
			server->clunk(fid);
			error = responses[1].error() == ENOENT ? ENOENT : EIO;  // Somebody can have removed it in between
		}
		if (error) {
			if (ahead) server->clunk(ahead->fid);
			if (error == ENOENT) {
				learnChild(*directory, name, 0, since);
				replyMissing(request, options.news && directory->isWatched ? timeOf(*directory, name) : 0);
			} else {
				fuse_reply_err(request, error);
			}
			return;
		}
		if (ahead) {
			auto const known = nodes.find(attributes.st_ino);
			if (known != nodes.end() && known->second && known->second->isWriting()) {
				server->clunk(ahead->fid);
				ahead.reset();
			}
		}
		auto* node = remember(fid, attributes, since);
		learnChild(*directory, name, attributes.st_ino, since);
		place(*node, *directory, name);
		if (ahead) {
			dropAhead(*node);
			ahead->block->changes = node->changes;
			node->ahead = ahead;
		}
		confirmEntry(request, node, directory, name);
	});
}

struct Forgotten {
	Node*    node;
	uint64_t number;   ///< The last request that can be about it
	bool     isQuiet;  ///< Nothing waits for writes to the file, which could make more requests
};
std::deque<Forgotten> forgotten;

/// If a program was killed, the kernel can forget a node while there are requests for it. So it is kept until they are
/// answered, and its fid too: with another file under the same number, they would change that.
void deleteForgotten() {
	while (!forgotten.empty()) {
		auto& [node, number, isQuiet] = forgotten.front();
		if (node->isWriting() || !node->written.empty() || node->pins > 0) return;
		if (!isQuiet) {
			isQuiet = true;
			number = server->lastNumber();
		}
		if (!server->isAnsweredUpTo(number)) return;
		auto* const old = node;
		forgotten.pop_front();
		if (old->isStale) {
			server->forget(old->fid);
		} else if (old->fid != NoFid) {
			server->clunk(old->fid);
		}
		delete old;
	}
}

void forgetNode(fuse_ino_t inode, uint64_t lookups) {
	std::lock_guard lock{state};
	auto* node = nodeOf(inode);
	if (node == &root) return;
	node->lookups -= std::min(lookups, node->lookups);
	if (node->lookups > 0) return;
	nodes.erase(node->attributes.st_ino);
	leaveAwake(*node);
	dropAhead(*node);
	forgotten.push_back({node, server->lastNumber(), false});
	deleteForgotten();
}
void forget(fuse_req_t request, fuse_ino_t inode, uint64_t lookups) {
	forgetNode(inode, lookups);
	fuse_reply_none(request);
}
void forgetMulti(fuse_req_t request, size_t count, fuse_forget_data* forgets) {
	for (size_t i = 0; i < count; ++i) forgetNode(forgets[i].ino, forgets[i].nlookup);
	fuse_reply_none(request);
}

/// One that the server has open, for writing if there is such a one, or null
OpenFile* openOf(Node const& node) {
	OpenFile* result = nullptr;
	for (auto* const file : openFiles) {
		if (file->node != &node || file->isLockLost || file->isClosing) continue;
		result = file;
		if ((file->flags & O_ACCMODE) != O_RDONLY) break;
	}
	return result;
}

/// Send requests about the attributes of a file, that 'make' makes for a fid. If the last name of the file was removed,
/// the server only knows it for the fids that have it open.
void sendAbout(Node* node, std::function<std::vector<Request>(uint32_t fid)> const& make, Done const& done) {
	auto const sendOpen = [=](OpenFile* file) {
		++file->uses;
		server->send(make(file->fid), [=](Responses& responses) {
			done(responses);
			if (--file->uses == 0 && file->isClosing) closeFile(file);
		});
	};
	if (node->attributes.st_nlink == 0) {
		if (auto* const file = openOf(*node)) {
			sendOpen(file);
			return;
		}
	}
	server->send(make(node->fid), [=](Responses& responses) {
		auto* const file = responses[0].error() == ENOENT ? openOf(*node) : nullptr;
		file ? sendOpen(file) : done(responses);
	});
}

void getattr(Question const& request, fuse_ino_t inode, fuse_file_info*) {
	std::lock_guard lock{state};
	auto* node = nodeOf(inode);
	touch(*node);
	if (isKnown(*node)) {
		fuse_reply_attr(request, &node->attributes, timeOf(*node));
		return;
	}
	if (!areAwake(request, {node}, [=] { getattr(request, inode, nullptr); })) {
		return;
	}
	onceWritten(*node, [=] {
		auto const make = [node](uint32_t fid) {
			return together(fid == node->fid ? getAttrAndWatch(fid) : getAttr(fid));
		};
		sendAbout(node, make, [=, since = changeCount](Responses& responses) {
			if (!readAttributes(responses[0], *node, since)) {
				fuse_reply_err(request, responses[0].error() ? responses[0].error() : EIO);
				return;
			}
			fuse_reply_attr(request, &node->attributes, timeOf(*node));
		});
	});
}

void setattr(Question const& request, fuse_ino_t inode, struct stat* wanted, int what, fuse_file_info*) {
	uint32_t valid = 0;
	auto const add = [&](int ours, uint32_t theirs) { if (what & ours) valid |= theirs; };
	add(FUSE_SET_ATTR_MODE, 0x1);
	add(FUSE_SET_ATTR_UID, 0x2);
	add(FUSE_SET_ATTR_GID, 0x4);
	add(FUSE_SET_ATTR_SIZE, 0x8);
	add(FUSE_SET_ATTR_ATIME, 0x10 | 0x80);
	add(FUSE_SET_ATTR_MTIME, 0x20 | 0x100);
	add(FUSE_SET_ATTR_ATIME_NOW, 0x10);
	add(FUSE_SET_ATTR_MTIME_NOW, 0x20);
	std::lock_guard lock{state};
	auto* node = nodeOf(inode);
	auto const asked = *wanted;
	if (!areAwake(request, {node}, [=] { auto copy = asked; setattr(request, inode, &copy, what, nullptr); })) {
		return;
	}
	auto const change = [=] {
		++node->changes;
		++node->ownChanges;
		changed(*node);
		auto const make = [=](uint32_t fid) {
			auto setAttr = Request{SetAttr};
			setAttr.add(fid).add(valid).add(uint32_t{asked.st_mode & 07777}).add(uint32_t{asked.st_uid})
				.add(uint32_t{asked.st_gid}).add(static_cast<uint64_t>(asked.st_size));
			for (auto const& time : {asked.st_atim, asked.st_mtim}) {
				setAttr.add(static_cast<uint64_t>(time.tv_sec)).add(static_cast<uint64_t>(time.tv_nsec));
			}
			return together(std::move(setAttr), fid == node->fid ? getAttrAndWatch(fid) : getAttr(fid));
		};
		sendAbout(node, make, [=, since = changeCount](Responses& responses) {
			if (int const error = responses[0].error()) {
				fuse_reply_err(request, error);
			} else if (!readAttributes(responses[1], *node, since)) {
				fuse_reply_err(request, EIO);
			} else {
				fuse_reply_attr(request, &node->attributes, timeOf(*node));
			}
		});
	};
	if (options.ordered && node->laterWrites.empty()) {
		change();
	} else {
		onceWritten(*node, change);
	}
}

// ---- Reading --------------------------------------------------------------------------------------------------------

/// Request a block. 'request' is for a batch of the caller, or null to send it now.
std::shared_ptr<Block> newBlock(OpenFile& file, uint64_t offset, uint32_t size) {
	auto block = std::make_shared<Block>();
	block->offset = offset;
	block->size = size;
	block->changes = file.node->changes;
	file.blocks.push_back(block);
	return block;
}

void arrive(Block& block, Response&& response) {
	block.isHere = true;
	block.error = response.error();
	block.response = std::move(response);
	if (!block.error) block.data = block.response.bytes(block.response.get<uint32_t>());
	for (auto& what : std::exchange(block.waiting, {})) what(block);
}

void requestBlock(OpenFile& file, uint64_t offset, uint32_t size) {
	auto block = newBlock(file, offset, size);
	server->send(together(read(file.fid, offset, size)), [block](Responses& responses) {
		arrive(*block, std::move(responses[0]));
	});
}

void replyData(Question const& request, Block const& block, uint64_t offset, size_t size) {
	if (block.error) {
		fuse_reply_err(request, block.error);
		return;
	}
	auto const from = std::min<size_t>(offset - block.offset, block.data.size());
	auto const data = block.data.substr(from, size);
	fuse_reply_buf(request, data.data(), data.size());
}

using Blocks = std::vector<std::shared_ptr<Block>>;

/// The blocks that together have all of a range, in order, or none if a part of it was not asked for.
Blocks findBlocks(Blocks const& blocks, uint64_t offset, size_t size) {
	Blocks found;
	for (auto const end = offset + size; offset < end;) {
		auto const next = std::find_if(blocks.begin(), blocks.end(), [&](auto const& block) {
			return block->offset <= offset && offset < block->offset + block->size;
		});
		if (next == blocks.end()) return {};
		found.push_back(*next);
		offset = (*next)->offset + (*next)->size;
	}
	return found;
}

/// Reply with a range from blocks that are all here. A block that is not full is the end of the file.
void replyBlocks(Question const& request, Blocks const& blocks, uint64_t offset, size_t size) {
	std::vector<iovec> parts;
	for (auto const& block : blocks) {
		if (block->error) {
			fuse_reply_err(request, block->error);
			return;
		}
		auto const from = std::min<size_t>(offset - block->offset, block->data.size());
		auto const part = block->data.substr(from, size);
		parts.push_back({const_cast<char*>(part.data()), part.size()});
		offset += part.size();
		size -= part.size();
		if (block->data.size() < block->size) break;
	}
	fuse_reply_iov(request, parts.data(), static_cast<int>(parts.size()));
}

void readFile(Question const& request, fuse_ino_t, size_t size, off_t at, fuse_file_info* info) {
	auto const offset = static_cast<uint64_t>(at);
	std::lock_guard lock{state};
	auto& file = *reinterpret_cast<OpenFile*>(info->fh);
	onceWritten(*file.node, [=, &file] {
		auto const fileSize = static_cast<uint64_t>(file.node->attributes.st_size);
		// The kernel reads ahead too, so requests of a program that reads in order can be a little out of order
		file.isSequential = file.isSequential && offset <= file.next + BlockSize && file.next <= offset + BlockSize;
		if (!file.isSequential && offset == file.next) file.isSequential = true;
		file.next = std::max(file.isSequential ? file.next : 0, offset + size);

		// Forget what is behind, and what was read before a change
		auto& blocks = file.blocks;
		blocks.erase(std::remove_if(blocks.begin(), blocks.end(), [&](auto const& block) {
			return block->changes != file.node->changes ||
				(block->isHere && (!file.isSequential || block->offset + block->size + BlockSize <= offset));
		}), blocks.end());

		if (options.window > 0 && file.isSequential && fileSize > size) {
			uint64_t ahead = offset / BlockSize * BlockSize;
			for (auto const& block : blocks) ahead = std::max(ahead, block->offset + block->size);
			while (ahead < fileSize && ahead < offset + uint64_t{options.window} * BlockSize) {
				requestBlock(file, ahead, BlockSize);
				ahead += BlockSize;
			}
		}
		// Newer kernels ask for more than a block at once
		if (auto const parts = findBlocks(blocks, offset, size); !parts.empty()) {
			auto const missing = std::make_shared<size_t>(0);
			for (auto const& part : parts) {
				if (part->isHere) continue;
				++*missing;
				part->waiting.push_back([=](Block&) {
					if (--*missing == 0) replyBlocks(request, parts, offset, size);
				});
			}
			if (*missing == 0) replyBlocks(request, parts, offset, size);
			return;
		}
		server->send(together(read(file.fid, offset, static_cast<uint32_t>(size))), [=](Responses& responses) {
			Block block{};
			block.offset = offset;
			arrive(block, std::move(responses[0]));
			replyData(request, block, offset, size);
		});
	});
}

void open(Question const& request, fuse_ino_t inode, fuse_file_info* info) {
	std::lock_guard lock{state};
	auto* node = nodeOf(inode);
	auto const opened = *info;
	if (!areAwake(request, {node}, [=] { auto copy = opened; open(request, inode, &copy); })) {
		return;
	}
	bool const isTruncated = (opened.flags & O_TRUNC) != 0;  // libfuse has the kernel leave that to this program
	bool const isRead = (opened.flags & O_ACCMODE) == O_RDONLY && !isTruncated;
	if (isRead && !node->places.empty()) {
		auto const parent = nodes.find(node->places.back().directory);
		if (parent != nodes.end() && parent->second) parent->second->habit = std::min(parent->second->habit + 2, 8);
	}
	if (node->ahead) {
		auto const ahead = node->ahead;
		if (isRead && !node->isWriting() && ahead->block->changes == node->changes && Clock::now() < ahead->until) {
			node->ahead.reset();
			auto reply = opened;
			auto* const file = newOpenFile(node, ahead->fid);
			file->blocks.push_back(ahead->block);
			reply.fh = reinterpret_cast<uint64_t>(file);
			reply.keep_cache = true;  // The attributes are as new as this, and the kernel has compared them
			replyOpened(request, file, reply);
			return;
		}
		dropAhead(*node);
	}
	onceWritten(*node, [=] {
		if (isTruncated) {
			changed(*node);
			++node->changes;
			++node->ownChanges;
		}
		auto* file = newOpenFile(node, server->newFid());
		file->flags = static_cast<uint32_t>(opened.flags & (O_ACCMODE | O_DIRECT));
		auto requests = together(walk(node->fid, file->fid),
				std::move(Request{LOpen}.add(file->fid).add(file->flags | (isTruncated ? O_TRUNC : 0U))),
				getAttr(file->fid));
		// What the file most likely is going to be read for. The size is from the lookup just before.
		auto const size = static_cast<uint64_t>(node->attributes.st_size);
		std::shared_ptr<Block> first;
		if (options.prefetch && isRead && size > 0 && size <= BlockSize) {
			requests.push_back(read(file->fid, 0, BlockSize));
			first = newBlock(*file, 0, BlockSize);
		}
		server->send(std::move(requests), [=, since = changeCount](Responses& responses) {
			int error = responses[0].error();
			if (error) {
				server->forget(file->fid);
			} else if ((error = responses[1].error()) != 0) {
				server->clunk(file->fid);
			}
			if (error) {
				delete file;
				changed(*node);
				// Removed or replaced. The kernel tries again with this error, and asks what the name is now
				fuse_reply_err(request, error == ENOENT ? ESTALE : error);
				return;
			}
			auto const before = node->attributes;
			readAttributes(responses[2], *node, since);
			auto reply = opened;
			reply.fh = reinterpret_cast<uint64_t>(file);
			// Close to open: what the kernel remembers is good if the file is still the same
			reply.keep_cache = before.st_size == node->attributes.st_size
					&& before.st_mtim.tv_sec == node->attributes.st_mtim.tv_sec
					&& before.st_mtim.tv_nsec == node->attributes.st_mtim.tv_nsec;
			if (!reply.keep_cache) {  // The reply has no attributes, and the kernel would go on to use the old size
				fuse_lowlevel_notify_inval_inode(session, reinterpret_cast<fuse_ino_t>(node), -1, 0);
			}
			if (first) arrive(*first, std::move(responses[3]));
			replyOpened(request, file, reply);
		});
	});
}

// ---- Writing --------------------------------------------------------------------------------------------------------

/// How to open a file that was made
struct Opening {
	uint32_t fid;
	uint32_t flags;
	mode_t   mode;  ///< That it was made with
};

/// Find out whether an earlier attempt to make something has made the file that has this name now, although its answer
/// was lost, and open it. 'done' gets 0 with a fid of the file and its attributes if so. It gets EEXIST if not, or if
/// the server can not be sure, and otherwise an error. Programs make files to lock others out, so nothing but a clear
/// answer of the server counts. See libapsio's docs/lost-answers.md
///
/// All is one batch. If the connection is lost once more, that is repeated as a whole, but a fid that belongs to no
/// node yet would not be found again.
void askWhoMade(uint32_t directoryFid, std::string const& name, std::vector<Attempt> attempts,
				std::optional<Opening> const& opening, std::function<void(int, uint32_t, Attributes const&)> done) {
	if (attempts.empty()) {
		done(EEXIST, NoFid, {});
		return;
	}
	auto const last = std::move(attempts.back());
	attempts.pop_back();
	auto const fid = server->newFid();
	auto const question = "/made/" + last.connection + "/" + std::to_string(last.number) + "/" + name;
	auto requests = together(walk(directoryFid, fid, question), getAttrAndWatch(fid));
	if (opening) {
		// Whoever makes a file can write to it even if its mode does not allow that. So that is changed for a moment
		mode_t const needed = opening->flags == O_RDONLY ? S_IRUSR
			: opening->flags == O_WRONLY ? S_IWUSR : S_IRUSR | S_IWUSR;
		bool const isChanged = (opening->mode & needed) != needed;
		auto const addMode = [&](mode_t mode) {
			constexpr uint32_t OnlyMode = 0x1;
			auto request = Request{SetAttr};
			request.add(fid).add(OnlyMode).add(uint32_t{mode & 07777}).add(uint32_t{0}).add(uint32_t{0});
			for (int i = 0; i < 5; ++i) request.add(uint64_t{0});  // The size and times
			requests.push_back(std::move(request));
		};
		if (isChanged) addMode(opening->mode | needed);
		requests.push_back(walk(fid, opening->fid));
		requests.push_back(std::move(Request{LOpen}.add(opening->fid).add(opening->flags)));
		if (isChanged) addMode(opening->mode);
	}
	server->send(std::move(requests), [=, attempts = std::move(attempts), done = std::move(done)](Responses& responses) {
		if (int const error = responses[0].error()) {
			server->forget(fid);
			error == ENOENT ? askWhoMade(directoryFid, name, attempts, opening, done) : done(error, NoFid, {});
			return;
		}
		Attributes attributes;
		int error = responses[1].error();
		if (!error && !readAttributes(responses[1], attributes)) error = EIO;
		for (size_t i = 2; i < responses.size() && !error; ++i) error = responses[i].error();
		if (error) {
			server->clunk(fid);
			done(error, NoFid, {});
			return;
		}
		done(0, fid, attributes);
	});
}

void create(Question const& request, fuse_ino_t parent, char const* name, mode_t mode, fuse_file_info* info) {
	auto const opened = *info;
	std::lock_guard lock{state};
	auto* const directory = nodeOf(parent);
	if (!areAwake(request, {directory}, [=, name = std::string{name}] {
		auto copy = opened;
		create(request, parent, name.c_str(), mode, &copy);
	})) {
		return;
	}
	auto const parentFid = directory->fid;
	auto const fid = server->newFid();
	auto const nodeFid = server->newFid();
	aboutToChange(*directory, name);
	changeNames(*directory, name, true);  // Even if it fails: then somebody else may have created it
	server->send(together(walk(parentFid, fid),
			std::move(Request{LCreate}.add(fid).add(name).add(uint32_t(opened.flags & (O_ACCMODE | O_EXCL | O_TRUNC)))
					.add(uint32_t{mode & 07777}).add(uint32_t{getgid()})),
			walk(parentFid, nodeFid, name), getAttrAndWatch(nodeFid)),
			[=, name = std::string{name}, since = changeCount](Responses& responses) {
		// The kernel gets the file, which is open with this fid
		auto const finish = [=](uint32_t foundFid, uint32_t openFid, Attributes const& attributes) {
			auto* node = remember(foundFid, attributes, since);
			learnChild(*directory, name, attributes.st_ino, since);
			place(*node, *directory, name);
			auto const entry = entryOf(*node, *directory, name);
			auto* const file = newOpenFile(node, openFid);
			file->flags = static_cast<uint32_t>(opened.flags & O_ACCMODE);
			openFiles.insert(file);
			auto reply = opened;
			reply.fh = reinterpret_cast<uint64_t>(file);
			if (fuse_reply_create(request, &entry, &reply) != 0) {
				closeFile(file);
				forgetNode(entry.ino, 1);
			}
		};
		auto const fail = [=](int error) {
			// If somebody else was faster, the kernel tries again with this error, and opens the file
			fuse_reply_err(request, error == EEXIST && !(opened.flags & O_EXCL) ? ESTALE : error);
		};
		int error = responses[0].error();
		Attributes attributes;
		if (error) {
			server->forget(fid);
		} else if ((error = responses[1].error()) != 0) {
			server->clunk(fid);
		}
		bool const isFound = !responses[2].error();
		bool const isRead = isFound && readAttributes(responses[3], attributes);
		if (!error && !isRead) {
			server->clunk(fid);
			error = EIO;
		}
		if (!error) {
			finish(nodeFid, fid, attributes);
			return;
		}
		isFound ? server->clunk(nodeFid) : server->forget(nodeFid);
		if (error != EEXIST || responses[1].attempts.empty()) {
			fail(error);
			return;
		}
		Opening const opening{server->newFid(), static_cast<uint32_t>(opened.flags & O_ACCMODE), mode & 07777};
		askWhoMade(directory->fid, name, std::move(responses[1].attempts), opening,
				[=](int problem, uint32_t madeFid, Attributes const& made) {
			if (problem) {
				server->clunk(opening.fid);  // It may be open. If not, the server only says so
				fail(problem);
			} else {
				finish(madeFid, opening.fid, made);
			}
		});
	});
}

void sendWrites(Node& node);

/// A write was answered.
void finishWrite(Node& node, std::list<Writing>::iterator write, int error) {
	if (error) {
		node.error = error;
	} else {
		node.wroteAt = Clock::now();
	}
	node.writes.erase(write);
	changed(node);  // Attributes that were asked for meanwhile can be those of before
	sendWrites(node);
	if (!node.held.empty()) {
		// As soon as any write is done, not this one: by then all are done, and the network has nothing to do
		auto const [next, length] = node.held.front();
		node.held.pop_front();
		fuse_reply_write(next, length);
	}
	if (!node.isWriting()) {
		for (auto& what : std::exchange(node.written, {})) what();
	}
}

/// Send the writes that have to wait for no other one any more.
void sendWrites(Node& node) {
	auto& later = node.laterWrites;
	for (auto next = later.begin(); next != later.end();) {
		auto const isBefore = [&](Writing const& other) { return other.overlaps(*next); };
		if (std::any_of(node.writes.begin(), node.writes.end(), isBefore) ||
			std::any_of(later.begin(), next, isBefore)) {
			++next;
			continue;
		}
		auto const write = next;
		node.writes.splice(node.writes.end(), later, write);
		server->send(std::exchange(write->request, {}), [&node, write](Responses& responses) {
			int const error = responses[0].error();
			finishWrite(node, write, error ? error : responses[0].get<uint32_t>() == write->size ? 0 : EIO);
		});
		next = later.begin();  // If the server was given up, the answer has come already, and has changed this list
	}
}

/// The program goes on while the server writes, up to a limit. Errors are reported when it closes the file or syncs.
void writeFile(Question const& request, fuse_ino_t inode, char const* data, size_t size, off_t offset,
			   fuse_file_info* info) {
	std::lock_guard lock{state};
	auto* node = nodeOf(inode);
	auto& file = *reinterpret_cast<OpenFile*>(info->fh);
	file.hasWritten = true;
	node->kernelSize = std::max(node->kernelSize, offset + static_cast<off_t>(size));
	node->kernelMost = std::max(node->kernelMost, offset + static_cast<off_t>(size));
	++node->changes;
	++node->ownChanges;
	changed(*node);
	auto const at = static_cast<uint64_t>(offset);
	node->laterWrites.push_back({at, size, together(std::move(Request{Write}.add(file.fid).add(at)
			.add(static_cast<uint32_t>(size)).addData(data, size)))});
	if (!options.writeBehind) {
		onceWritten(*node, [=] {
			int const error = std::exchange(node->error, 0);
			error ? fuse_reply_err(request, error) : fuse_reply_write(request, size);
		});
	} else if (node->writes.size() + node->laterWrites.size() <= MaxWritesBehind) {
		fuse_reply_write(request, size);
	} else {
		node->held.emplace_back(request, size);
	}
	sendWrites(*node);
}

void sync(Question const& request, OpenFile& file, bool onDisk) {
	std::lock_guard lock{state};
	auto* node = file.node;
	auto const finish = [=] { fuse_reply_err(request, std::exchange(node->error, 0)); };
	if (!onDisk) {
		onceWritten(*node, finish);
		return;
	}
	auto const fid = file.fid;
	auto const synced = [=, file = &file](Response& response) {
		if (int const error = response.error()) {
			node->error = error;
		} else if (openFiles.count(file) == 0) {
			return;  // The program was killed
		} else if (file->isUnsafe) {
			node->error = EIO;
			file->isUnsafe = false;
			node->unsafeUntil = {};
		} else if (!node->isWriting()) {
			node->wroteAt = {};
		}
	};
	if (options.ordered && node->laterWrites.empty()) {
		server->send(together(std::move(Request{FSync}.add(fid).add(uint32_t{0}))), [=](Responses& responses) {
			synced(responses[0]);
			onceWritten(*node, finish);
		});
		return;
	}
	onceWritten(*node, [=] {
		server->send(together(std::move(Request{FSync}.add(fid).add(uint32_t{0}))), [=](Responses& responses) {
			synced(responses[0]);
			finish();
		});
	});
}
void fsync(Question const& request, fuse_ino_t, int, fuse_file_info* info) {
	sync(request, *reinterpret_cast<OpenFile*>(info->fh), true);
}
void releaseLocksOf(OpenFile& file, LockOwner owner, std::function<void()> done);

/// A program closes a file: it can still be open elsewhere.
void flush(Question const& request, fuse_ino_t, fuse_file_info* info) {
	auto& file = *reinterpret_cast<OpenFile*>(info->fh);
	std::lock_guard lock{state};
	releaseLocksOf(file, {info->lock_owner, false}, [=, &file, number = file.number] {
		if (!findOpen(&file, number) || !file.hasWritten) {
			fuse_reply_err(request, 0);
		} else {
			sync(request, file, options.syncOnClose);
		}
	});
}
void release(Question const& request, fuse_ino_t, fuse_file_info* info) {
	auto* file = reinterpret_cast<OpenFile*>(info->fh);
	fuse_reply_err(request, 0);
	std::lock_guard lock{state};
	closeFile(file);
}

// ---- Directories ----------------------------------------------------------------------------------------------------

/// Remove a name from a directory, by a request for that.
void replyRemoved(Question const& request, Node const& directory, std::string const& name, Request remove,
				  std::function<void()> onSuccess, Place const& newPlace = {}) {
	auto const* const node = lastChild(directory, name);
	Removal removal{directory.fid, name, node ? node->attributes.st_ino : 0, newPlace.directory, newPlace.name};
	server->send(together(std::move(remove)), [=](Responses& responses) {
		int const error = responses[0].error();
		if (!error) onSuccess();
		fuse_reply_err(request, error);
	}, {Purpose::Normal, std::move(removal)});
}

/// Make a directory or a link, with a request for that. 'linked' is the inode number for a hard link.
void makeNode(Question const& request, fuse_ino_t parent, char const* name, Request make, uint64_t linked = 0) {
	auto* const directory = nodeOf(parent);
	bool const isDirectory = make.type() == MkDir;
	bool const isLink = make.type() == Link;
	auto const fid = server->newFid();
	aboutToChange(*directory, name);
	changeNames(*directory, name, true);
	server->send(together(std::move(make), walk(directory->fid, fid, name), getAttrAndWatch(fid)),
			[=, name = std::string{name}, since = changeCount](Responses& responses) {
		auto const finish = [=](int problem, uint32_t foundFid, Attributes const& attributes) {
			if (problem) {
				fuse_reply_err(request, problem);
				return;
			}
			auto* const node = remember(foundFid, attributes, since);
			learnChild(*directory, name, attributes.st_ino, since);
			place(*node, *directory, name);
			if (isDirectory) learnNames(*node, {}, since);
			confirmEntry(request, node, directory, name);
		};
		Attributes attributes;
		int error = responses[0].error();
		bool const isFound = !responses[1].error();
		bool const isRead = isFound && readAttributes(responses[2], attributes);
		// The kernel knew that there was no such name. So it was this request, before the connection was lost
		if (error == EEXIST && isLink && responses[0].isRepeated && isRead && attributes.st_ino == linked) error = 0;
		if (!error && isRead) {
			finish(0, fid, attributes);
			return;
		}
		isFound ? server->clunk(fid) : server->forget(fid);
		if (error == EEXIST && !responses[0].attempts.empty()) {
			askWhoMade(directory->fid, name, std::move(responses[0].attempts), {}, finish);
		} else {
			finish(error ? error : EIO, NoFid, {});
		}
	});
}
void mkdir(Question const& request, fuse_ino_t parent, char const* name, mode_t mode) {
	std::lock_guard lock{state};
	if (!areAwake(request, {nodeOf(parent)},
			[=, name = std::string{name}] { mkdir(request, parent, name.c_str(), mode); })) {
		return;
	}
	makeNode(request, parent, name, std::move(Request{MkDir}.add(nodeOf(parent)->fid).add(name)
			.add(uint32_t{mode & 07777}).add(uint32_t{getgid()})));
}
void symlink(Question const& request, char const* target, fuse_ino_t parent, char const* name) {
	std::lock_guard lock{state};
	if (!areAwake(request, {nodeOf(parent)}, [=, target = std::string{target}, name = std::string{name}] {
		symlink(request, target.c_str(), parent, name.c_str());
	})) {
		return;
	}
	makeNode(request, parent, name, std::move(Request{Symlink}.add(nodeOf(parent)->fid).add(name).add(target)
			.add(uint32_t{getgid()})));
}
void link(Question const& request, fuse_ino_t inode, fuse_ino_t parent, char const* name) {
	std::lock_guard lock{state};
	auto* const node = nodeOf(inode);
	if (!areAwake(request, {node, nodeOf(parent)},
			[=, name = std::string{name}] { link(request, inode, parent, name.c_str()); })) {
		return;
	}
	changed(*node);
	makeNode(request, parent, name, std::move(Request{Link}.add(nodeOf(parent)->fid).add(node->fid).add(name)),
			node->attributes.st_ino);
}
void readlink(Question const& request, fuse_ino_t inode) {
	std::lock_guard lock{state};
	auto* const node = nodeOf(inode);
	if (!node->target.empty() && isKnown(*node)) {
		fuse_reply_readlink(request, node->target.c_str());
		return;
	}
	if (!areAwake(request, {node}, [=] { readlink(request, inode); })) {
		return;
	}
	server->send(together(std::move(Request{ReadLink}.add(node->fid))), [=](Responses& responses) {
		if (int const error = responses[0].error()) {
			fuse_reply_err(request, error);
			return;
		}
		node->target = responses[0].bytes(responses[0].get<uint16_t>());
		fuse_reply_readlink(request, node->target.c_str());
	});
}
void removeName(Question const& request, fuse_ino_t parent, char const* name, uint32_t flags) {
	std::lock_guard lock{state};
	auto* directory = nodeOf(parent);
	if (!areAwake(request, {directory},
			[=, name = std::string{name}] { removeName(request, parent, name.c_str(), flags); })) {
		return;
	}
	aboutToChange(*directory, name);
	replyRemoved(request, *directory, name, std::move(Request{UnlinkAt}.add(directory->fid).add(name).add(flags)),
			[directory, name = std::string{name}] {
		changeNames(*directory, name, false);
		if (auto* const node = lastChild(*directory, name)) unplace(*node, *directory, name);
	});
}
void unlink(Question const& request, fuse_ino_t parent, char const* name) { removeName(request, parent, name, 0); }
void rmdir(Question const& request, fuse_ino_t parent, char const* name) { removeName(request, parent, name, 0x200); }
void rename(Question const& request, fuse_ino_t parent, char const* name, fuse_ino_t newParent, char const* newName,
			unsigned int flags) {
	if (flags) {
		fuse_reply_err(request, EINVAL);
		return;
	}
	auto* from = nodeOf(parent);
	auto* to = nodeOf(newParent);
	std::lock_guard lock{state};
	if (!areAwake(request, {from, to}, [=, name = std::string{name}, newName = std::string{newName}] {
		rename(request, parent, name.c_str(), newParent, newName.c_str(), flags);
	})) {
		return;
	}
	aboutToChange(*from, name);
	aboutToChange(*to, newName);
	changeNames(*to, newName, true);
	replyRemoved(request, *from, name,
			std::move(Request{RenameAt}.add(from->fid).add(name).add(to->fid).add(newName)),
			[=, name = std::string{name}, newName = std::string{newName}] {
		changeNames(*from, name, false);
		auto* const node = lastChild(*from, name);
		auto* const old = lastChild(*to, newName);
		if (old && old != node) unplace(*old, *to, newName);
		if (node) {
			unplace(*node, *from, name);
			place(*node, *to, newName);
		}
		if (auto const child = from->children.find(name); child != from->children.end()) {
			to->children[newName] = {child->second.inode, {}};  // To find the node when it changes again
			from->children.erase(name);
		}
	}, {to->attributes.st_ino, newName});
}

void finishDirectory(OpenDirectory* directory) {
	if (directory->pending > 0) return;
	if (directory->isComplete && !directory->error && !directory->isLearned && !directory->isReleased) {
		directory->isLearned = true;
		std::set<std::string, std::less<>> names;
		for (auto const& entry : directory->entries) names.insert(entry.name);
		if (options.news) {  // So that it can be used again
			auto const listing = std::make_shared<std::deque<Entry>>(directory->entries);
			for (auto& entry : *listing) entry.fid = NoFid;
			directory->node->names.reset();
			learnNames(*directory->node, std::move(names), directory->since);
			if (directory->node->isWatched && directory->node->names) directory->node->listing = listing;
		} else {
			learnNames(*directory->node, std::move(names), directory->since);
		}
	}
	for (auto& what : std::exchange(directory->waiting, {})) what();
	if (directory->isReleased) {
		for (auto const& entry : directory->entries) if (entry.fid != NoFid) server->clunk(entry.fid);
		if (directory->fid != NoFid) server->clunk(directory->fid);
		openDirectories.erase(directory);
		delete directory;
	}
}

void takeListing(OpenDirectory* directory, Response& response);

void askForListing(OpenDirectory* directory, uint64_t from) {
	directory->next.reset();
	++directory->pending;
	server->send(together(std::move(Request{ReadDir}.add(directory->fid).add(from).add(ListingSize))),
			[=](Responses& responses) {
		--directory->pending;
		responses[0].error() ? void(directory->error = EIO) : takeListing(directory, responses[0]);
		finishDirectory(directory);
	});
}

/// Take a part of the listing, and ask for the attributes of all its entries and for the next part at once.
void takeListing(OpenDirectory* directory, Response& response) {
	auto const size = response.get<uint32_t>();
	Response unused;
	if (size == 0) {
		directory->isComplete = true;
		return;
	}
	if (size > ListingSize) {  // More than was asked for
		directory->error = EIO;
		return;
	}
	if (directory->isReleased) return;  // The kernel may have forgotten the node
	makeRoom();
	uint64_t next = 0;
	std::vector<Request> requests;
	size_t const first = directory->entries.size();
	for (auto left = size; left > 0 && !response.isShort();) {
		Entry entry;
		response.get<uint8_t>();
		response.get<uint32_t>();
		entry.inode = response.get<uint64_t>();
		next = response.get<uint64_t>();
		entry.type = response.get<uint8_t>();
		entry.name = response.bytes(response.get<uint16_t>());
		left -= static_cast<uint32_t>(std::min<size_t>(left, 24 + entry.name.size()));
		// If there are too many fids, the kernel has to look the others up one by one
		bool const hasRoom = server->countFids() < options.maxFids + options.maxFids / 4;
		if (entry.name != "." && entry.name != ".." && hasRoom) {
			entry.fid = server->newFid();
			requests.push_back(walk(directory->node->fid, entry.fid, entry.name));
			requests.push_back(getAttrAndWatch(entry.fid));
			entry.since = changeCount;
		}
		directory->entries.push_back(std::move(entry));
	}
	size_t const last = directory->entries.size();

	// The next part is likely to be empty. It is needed to know that, but nothing has to wait for it to be sent. In a very
	// large directory, the program takes what is here first, as each entry has a fid until then
	if (last - std::min(last, directory->taken) < options.maxFids / 4) {
		askForListing(directory, next);
	} else {
		directory->next = next;
	}
	if (requests.empty()) return;
	++directory->pending;
	server->send(std::move(requests), [=](Responses& responses) {
		--directory->pending;
		size_t at = 0;
		for (size_t i = first; i < last; ++i) {
			auto& entry = directory->entries[i];
			if (entry.fid == NoFid) continue;
			int const error = responses[at].error();
			if (error || !readAttributes(responses[at + 1], entry.attributes)) {
				error ? server->forget(entry.fid) : server->clunk(entry.fid);
				entry.fid = NoFid;
				// Removed meanwhile. With other errors the name stays, and whoever uses it is told the error
				if (!error || error == ENOENT) entry.error = ENOENT;
			}
			entry.isHere = true;
			at += 2;
		}
		finishDirectory(directory);
	});
}

void replyOpened(Question const& request, OpenDirectory* directory, fuse_file_info reply) {
	reply.fh = reinterpret_cast<uint64_t>(directory);
	openDirectories.insert(directory);
	if (fuse_reply_open(request, &reply) == 0) return;
	directory->isReleased = true;
	finishDirectory(directory);
}

void opendir(Question const& request, fuse_ino_t inode, fuse_file_info* info) {
	auto const opened = *info;
	std::lock_guard lock{state};
	if (!areAwake(request, {nodeOf(inode)}, [=] { auto copy = opened; opendir(request, inode, &copy); })) {
		return;
	}
	auto* directory = new OpenDirectory{nodeOf(inode)};
	directory->since = changeCount;
	if (directory->node->listing && hasKnownNames(*directory->node)) {
		directory->entries = *directory->node->listing;
		directory->isComplete = directory->isLearned = true;
		replyOpened(request, directory, opened);
		return;
	}
	directory->fid = server->newFid();
	server->send(together(walk(directory->node->fid, directory->fid),
			std::move(Request{LOpen}.add(directory->fid).add(uint32_t{O_RDONLY | O_DIRECTORY})),
			std::move(Request{ReadDir}.add(directory->fid).add(uint64_t{0}).add(ListingSize))),
			[=](Responses& responses) {
		int error = responses[0].error();
		if (error) {
			server->forget(directory->fid);
		} else if ((error = responses[1].error()) != 0 || (error = responses[2].error()) != 0) {
			server->clunk(directory->fid);
		}
		if (error) {
			delete directory;
			fuse_reply_err(request, error);
			return;
		}
		takeListing(directory, responses[2]);
		replyOpened(request, directory, opened);
	});
}

void list(Question const& request, size_t size, off_t offset, OpenDirectory* directory, bool withAttributes) {
	std::lock_guard lock{state};
	directory->taken = std::max(directory->taken, static_cast<size_t>(offset));
	auto const reply = [=] {
		if (request.isAnswered()) return;
		if (directory->error) {
			fuse_reply_err(request, directory->error);
			return;
		}
		std::vector<char> data(size);
		size_t used = 0;
		for (size_t i = static_cast<size_t>(offset); i < directory->entries.size(); ++i) {
			auto& entry = directory->entries[i];
			if (entry.error) continue;
			fuse_entry_param known{};
			known.attr.st_ino = entry.inode;
			known.attr.st_mode = static_cast<mode_t>(entry.type) << 12;
			auto const next = static_cast<off_t>(i + 1);
			auto* const to = data.data() + used;
			auto const add = [&] {
				return withAttributes
					? fuse_add_direntry_plus(nullptr, to, size - used, entry.name.c_str(), &known, next)
					: fuse_add_direntry(nullptr, to, size - used, entry.name.c_str(), &known.attr, next);
			};
			if (fuse_add_direntry_plus(nullptr, nullptr, 0, entry.name.c_str(), &known, next) > size - used) break;
			if (withAttributes && entry.fid != NoFid) {
				auto* const node = remember(entry.fid, entry.attributes, entry.since);
				entry.fid = NoFid;
				learnChild(*directory->node, entry.name, entry.attributes.st_ino, entry.since);
				place(*node, *directory->node, entry.name);
				known = entryOf(*node, *directory->node, entry.name);
			} else if (withAttributes && knownChild(*directory->node, entry.name)) {
				if (auto* const node = lastChild(*directory->node, entry.name); node && isKnown(*node)) {
					++node->lookups;
					touch(*node);
					known = entryOf(*node, *directory->node, entry.name);
				}
			}
			used += add();
		}
		if (used == 0 && directory->next) {
			directory->taken = directory->entries.size();
			directory->waiting.push_back([=] { list(request, size, offset, directory, withAttributes); });
			askForListing(directory, *directory->next);
			return;
		}
		fuse_reply_buf(request, data.data(), used);
	};
	if (directory->pending == 0) {
		reply();
	} else {
		directory->waiting.push_back(reply);
	}
}
void readdir(Question const& request, fuse_ino_t, size_t size, off_t offset, fuse_file_info* info) {
	list(request, size, offset, reinterpret_cast<OpenDirectory*>(info->fh), false);
}
void readdirplus(Question const& request, fuse_ino_t, size_t size, off_t offset, fuse_file_info* info) {
	list(request, size, offset, reinterpret_cast<OpenDirectory*>(info->fh), true);
}
void releasedir(Question const& request, fuse_ino_t, fuse_file_info* info) {
	auto* directory = reinterpret_cast<OpenDirectory*>(info->fh);
	fuse_reply_err(request, 0);
	std::lock_guard lock{state};
	directory->isReleased = true;
	finishDirectory(directory);
}

void statfs(Question const& request, fuse_ino_t inode) {
	std::lock_guard lock{state};
	auto* const node = nodeOf(inode ? inode : FUSE_ROOT_ID);
	if (!areAwake(request, {node}, [=] { statfs(request, inode); })) {
		return;
	}
	server->send(together(std::move(Request{Statfs}.add(node->fid))),
			[=](Responses& responses) {
		auto& response = responses[0];
		if (int const error = response.error()) {
			fuse_reply_err(request, error);
			return;
		}
		struct statvfs space{};
		response.get<uint32_t>();  // The type of the file system
		space.f_bsize = space.f_frsize = response.get<uint32_t>();
		space.f_blocks = response.get<uint64_t>();
		space.f_bfree = response.get<uint64_t>();
		space.f_bavail = response.get<uint64_t>();
		space.f_files = response.get<uint64_t>();
		space.f_ffree = space.f_favail = response.get<uint64_t>();
		space.f_fsid = response.get<uint64_t>();
		space.f_namemax = response.get<uint32_t>();
		response.isShort() ? fuse_reply_err(request, EIO) : fuse_reply_statfs(request, &space);
	});
}

// ---- Locks ----------------------------------------------------------------------------------------------------------
//
// The server never waits for a lock, so this program asks again and again for programs that wait. It releases all locks
// when a connection ends. So on a new one they have to be taken again, and somebody else can have been faster: then the
// file that was locked is closed, as programs must not go on to change what others have locked now.

enum class LockType : uint8_t { Shared, Exclusive, None };
enum class LockStatus : uint8_t { Success, Blocked, Failed, Grace };

constexpr uint64_t LastOffset = std::numeric_limits<int64_t>::max();  ///< Of a range up to the end of any file
// Flags for locks, see libapsio's docs/kept-locks.md. Other servers ignore them
constexpr uint32_t Reclaim = 2;  ///< The client had the lock on an earlier connection
constexpr uint32_t Keep = 4;     ///< Do not release the lock at once if the connection ends
constexpr uint32_t Recent = 8;   ///< The client has heard from the server a short time ago
constexpr std::chrono::seconds RecentTime{25};  ///< Less than the 30 seconds that locks are kept
constexpr auto LockPause = std::chrono::milliseconds{5};  ///< The first one, and then twice as long up to the last
constexpr auto MaxLockPause = std::chrono::milliseconds{250};

/// A program that waits for a lock
struct LockWait {
	Question          request;
	HeldLock          wanted;
	uint64_t          file;    ///< Its number
	bool              isPatient;
	Clock::duration   pause{LockPause};
	Clock::time_point next{};
};
std::list<LockWait> lockWaits;  ///< Those for which nothing was sent to the server
size_t wantingLocks{0};         ///< At most so many locks are not taken again yet

/// A file that was locked, so that the kernel has to read it again
struct Refreshing {
	Question   request;  ///< It is answered when that is done
	fuse_ino_t inode;
	off_t      size;     ///< How long the file is now, or 0 if the kernel knows that it is as long
	bool       isShorter;  ///< Than the kernel may believe
	uint64_t   number;     ///< Of the file at the server
	unsigned   ownChanges;  ///< When its size was read
};
std::deque<Refreshing> toRefresh;
std::condition_variable_any refreshWork;

/// Tells the locks of this mount from those of others, also when they are left over from an earlier connection.
std::string const& lockPrefix() {
	static std::string const prefix = [] {
		std::random_device random;
		char text[32];
		snprintf(text, sizeof(text), "%08x%08x-", random(), random());
		return std::string{text};
	}();
	return prefix;
}

/// The rest of a request for a lock, or about one
Request& addLock(Request& request, HeldLock const& lock) {
	char owner[32];
	snprintf(owner, sizeof(owner), "%c%" PRIx64, lock.owner.isFlock ? 'f' : 'p', lock.owner.number);
	// No length means up to the end of any file. That would reach the place for 'flock' too, see setFlock()
	bool const isToEnd = lock.last == LastOffset && !options.ordered;
	return request.add(lock.first).add(isToEnd ? 0 : lock.last - lock.first + 1).add(lock.process)
			.add(std::string_view{lockPrefix() + owner});
}
Request askLock(HeldLock const& lock, LockType type, uint32_t flags = 0) {
	Request request{Lock};
	request.add(lock.file->fid).add(static_cast<uint8_t>(type)).add(flags | Keep);
	return std::move(addLock(request, lock));
}
LockType typeOf(HeldLock const& lock) { return lock.isExclusive ? LockType::Exclusive : LockType::Shared; }
Request askAgain(HeldLock const& lock) {
	bool const isRecent = server->sinceStart() - lock.sureUntil < RecentTime;
	return askLock(lock, typeOf(lock), Reclaim | (isRecent ? Recent : 0U));
}
Request askWhoLocks(HeldLock const& lock) {
	Request request{GetLock};
	request.add(lock.file->fid).add(static_cast<uint8_t>(typeOf(lock)));
	return std::move(addLock(request, lock));
}

/// Who has a lock that is in the way
struct LockHolder {
	LockType    type;
	uint64_t    first;
	uint64_t    last;
	uint32_t    process;
	std::string client;

	explicit LockHolder(Response& response) :
		type{response.get<uint8_t>()}, first{response.get<uint64_t>()}, last{response.get<uint64_t>()},
		process{response.get<uint32_t>()}, client{response.bytes(response.get<uint16_t>())} {
		last = last == 0 ? LastOffset : first + last - 1;
	}
	bool isOurs() const { return client.compare(0, lockPrefix().size(), lockPrefix()) == 0; }
};

/// Whether the server keeps a lock only for an earlier connection, whose end it has not noticed yet: this client does
/// not know of such a lock.
bool isLeftOver(Node const& node, LockHolder const& holder, HeldLock const& wanted) {
	if (!server->isAgain() || holder.type == LockType::None || !holder.isOurs()) return false;
	return std::none_of(node.locks.begin(), node.locks.end(), [&](HeldLock const& held) {
		return !(held.owner == wanted.owner) && held.first <= holder.last && holder.first <= held.last;
	});
}

/// Whether another program of this mount has a lock that is in the way.
bool isLockedHere(Node const& node, HeldLock const& wanted) {
	return std::any_of(node.locks.begin(), node.locks.end(), [&](HeldLock const& held) {
		return !(held.owner == wanted.owner) && (held.isExclusive || wanted.isExclusive)
				&& held.first <= wanted.last && wanted.first <= held.last;
	});
}

uint64_t lastLockId{0};

/// Take a range out of the locks of an owner.
void removeLocks(Node& node, LockOwner const& owner, uint64_t first, uint64_t last) {
	std::vector<HeldLock> kept;
	for (auto const& held : node.locks) {
		if (!(held.owner == owner) || held.last < first || last < held.first) {
			kept.push_back(held);
			continue;
		}
		if (held.first < first) {
			kept.push_back(held);
			kept.back().last = first - 1;
			kept.back().id = ++lastLockId;
		}
		if (last < held.last) {
			kept.push_back(held);
			kept.back().first = last + 1;
			kept.back().id = ++lastLockId;
		}
	}
	node.locks = std::move(kept);
}
void addHeldLock(Node& node, HeldLock lock) {
	removeLocks(node, lock.owner, lock.first, lock.last);
	lock.id = ++lastLockId;
	node.locks.push_back(lock);
}

/// An owner is about to share a range that it may have for itself now.
void weakenLocks(Node& node, HeldLock const& shared) {
	std::vector<HeldLock> strong;
	for (auto const& held : node.locks) {
		if (held.owner == shared.owner && held.isExclusive && held.first <= shared.last && shared.first <= held.last) {
			strong.push_back(held);
		}
	}
	for (auto held : strong) {
		held.first = std::max(held.first, shared.first);
		held.last = std::min(held.last, shared.last);
		held.isExclusive = false;
		addHeldLock(node, held);
	}
}

/// The file is closed, or the server has closed it.
void forgetLocks(OpenFile const& file) {
	auto& locks = file.node->locks;
	locks.erase(std::remove_if(locks.begin(), locks.end(), [&](auto const& held) { return held.file == &file; }),
			locks.end());
	for (auto wait = lockWaits.begin(); wait != lockWaits.end();) {
		if (wait->file != file.number) {
			++wait;
			continue;
		}
		auto const request = wait->request;
		wait = lockWaits.erase(wait);
		fuse_reply_err(request, EIO);
	}
}

/// Programs of this mount that wait for a lock of the file do not have to wait for the next time.
void retrySoon(Node const& node) {
	for (auto& wait : lockWaits) {
		if (wait.wanted.file->node != &node) continue;
		wait.next = {};
		wait.pause = LockPause;
	}
	lockWork.notify_all();
}

/// Release a range. What was written under the lock has to be at the server before anybody else can get it.
void releaseLock(OpenFile* file, HeldLock range, std::function<void(int)> done) {
	onceWritten(*file->node, [=, number = file->number]() mutable {
		auto const& locks = file->node->locks;
		auto const isSame = [&](HeldLock const& held) { return held.owner == range.owner; };
		auto const held = std::find_if(locks.begin(), locks.end(), isSame);
		if (!findOpen(file, number) || held == locks.end()) {
			done(0);
			return;
		}
		range.process = held->process;  // The kernel does not tell it now, and to the server it is a part of the owner
		// Now, not after the answer: if that is lost, the lock must not be taken again
		removeLocks(*file->node, range.owner, range.first, range.last);
		server->send(together(askLock(range, LockType::None)), [=](Responses& responses) {
			int error = responses[0].error();
			if (!error && responses[0].get<uint8_t>() != 0) error = ENOLCK;
			if (auto* const same = findOpen(file, number)) retrySoon(*same->node);
			done(error);
		});
	});
}
/// Release a lock that was taken through this file. False if there is none.
bool releaseAnyLock(OpenFile* file, std::function<void()> done) {
	auto const& locks = file->node->locks;
	auto const found = std::find_if(locks.begin(), locks.end(), [&](auto const& held) { return held.file == file; });
	if (found == locks.end()) return false;
	releaseLock(file, *found, [=](int) { done(); });
	return true;
}
/// A process has closed the file somewhere, and loses all its locks of it, whatever else it has open.
void releaseLocksOf(OpenFile& file, LockOwner owner, std::function<void()> done) {
	auto const& locks = file.node->locks;
	auto const found = std::find_if(locks.begin(), locks.end(), [&](auto const& held) { return held.owner == owner; });
	if (found == locks.end()) {
		done();
		return;
	}
	auto range = *found;
	range.file = &file;
	range.first = 0;
	range.last = LastOffset;
	releaseLock(&file, range, [=](int) { done(); });
}

/// Somebody else has the lock.
void waitForLock(LockWait wait) {
	if (wait.request.isInterrupted()) {
		fuse_reply_err(wait.request, EINTR);
		return;
	}
	wait.next = Clock::now() + wait.pause;
	wait.pause = std::min<Clock::duration>(wait.pause * 2, MaxLockPause);
	lockWaits.push_back(std::move(wait));
	lockWork.notify_all();
}

/// The program has it. What was read before can be older than what the last owner has written.
void takeLock(LockWait const& wait, OpenFile const& file, Response& response, uint64_t since) {
	auto& node = *file.node;
	node.wasLocked = true;
	addHeldLock(node, wait.wanted);
	if (wait.request.isAnswered()) {  // The program was killed
		releaseLock(wait.wanted.file, wait.wanted, [](int) {});
		return;
	}
	++node.changes;
	off_t size = 0;
	bool isShorter = false;
	if (!node.isWriting() && readAttributes(response, node, since)) {
		isShorter = node.attributes.st_size < node.kernelMost;
		if (node.attributes.st_size > node.kernelSize) size = node.kernelSize = node.attributes.st_size;
	} else {
		changed(node);
	}
	toRefresh.push_back({wait.request, reinterpret_cast<fuse_ino_t>(&node), size, isShorter, node.attributes.st_ino,
			node.ownChanges});
	refreshWork.notify_all();
}

void askForLock(LockWait const& wait) {
	auto* const file = wait.wanted.file;
	if (isLockedHere(*file->node, wait.wanted)) {
		wait.isPatient ? waitForLock(wait) : void(fuse_reply_err(wait.request, EAGAIN));
		return;
	}
	// It is the weaker one that has to be taken again if the answer is lost
	if (!wait.wanted.isExclusive) weakenLocks(*file->node, wait.wanted);
	server->send(together(askLock(wait.wanted, typeOf(wait.wanted)), getAttrAndWatch(file->node->fid)),
			[=, since = changeCount](Responses& responses) {
		auto* const same = findOpen(file, wait.file);
		int const error = responses[0].error();
		auto const status = LockStatus{error ? uint8_t{0} : responses[0].get<uint8_t>()};
		if (error || !same || status == LockStatus::Failed) {
			fuse_reply_err(wait.request, error ? error : same ? ENOLCK : EIO);
		} else if (status == LockStatus::Success) {
			takeLock(wait, *same, responses[1], since);
		} else if (wait.isPatient || status == LockStatus::Grace) {
			waitForLock(wait);
		} else if (!server->isAgain()) {
			fuse_reply_err(wait.request, EAGAIN);
		} else {
			server->send(together(askWhoLocks(wait.wanted)), [=](Responses& answers) {
				auto* const still = findOpen(file, wait.file);
				if (still && !answers[0].error()) {
					LockHolder const holder{answers[0]};
					if (holder.type == LockType::None || isLeftOver(*still->node, holder, wait.wanted)) {
						waitForLock(wait);
						return;
					}
				}
				fuse_reply_err(wait.request, EAGAIN);
			});
		}
	});
}

void changeLock(Question const& request, OpenFile* file, HeldLock const& wanted, LockType type, bool isPatient) {
	if (file->isLockLost && type != LockType::None) {
		fuse_reply_err(request, ESTALE);
	} else if (file->isLockLost) {
		fuse_reply_err(request, 0);  // It has none any more
	} else if (type == LockType::None) {
		releaseLock(file, wanted, [=](int error) { fuse_reply_err(request, error); });
	} else {
		askForLock(LockWait{request, wanted, file->number, isPatient});
	}
}

HeldLock lockOf(fuse_file_info const& info, struct flock const& lock) {
	auto* const file = reinterpret_cast<OpenFile*>(info.fh);
	auto const first = static_cast<uint64_t>(lock.l_start);
	return {file, {info.lock_owner, false}, first,
			lock.l_len == 0 ? LastOffset : first + static_cast<uint64_t>(lock.l_len) - 1,
			lock.l_type == F_WRLCK, static_cast<uint32_t>(lock.l_pid)};
}

void setLock(Question const& request, fuse_ino_t, fuse_file_info* info, struct flock* lock, int isPatient) {
	std::lock_guard guard{state};
	auto const type = lock->l_type == F_UNLCK ? LockType::None
		: lock->l_type == F_WRLCK ? LockType::Exclusive : LockType::Shared;
	changeLock(request, reinterpret_cast<OpenFile*>(info->fh), lockOf(*info, *lock), type, isPatient != 0);
}

/// Locks of 'flock' do not conflict with those of 'fcntl' on a local disk, and some programs take both. So they lock a
/// place that 'fcntl' can not reach. The kernel's 9P client locks up to the end, so both respect each other.
void setFlock(Question const& request, fuse_ino_t, fuse_file_info* info, int operation) {
	std::lock_guard lock{state};
	auto* const file = reinterpret_cast<OpenFile*>(info->fh);
	int const what = operation & ~LOCK_NB;
	// Other servers may pass locks on to their kernel, which has no such place
	auto const place = options.ordered ? LastOffset + 1 : 0;
	HeldLock const wanted{file, {file->number, true}, place, options.ordered ? place : LastOffset, what == LOCK_EX, 0};
	auto const type = what == LOCK_UN ? LockType::None : what == LOCK_EX ? LockType::Exclusive : LockType::Shared;
	changeLock(request, file, wanted, type, (operation & LOCK_NB) == 0);
}

void getLock(Question const& request, fuse_ino_t, fuse_file_info* info, struct flock* lock) {
	std::lock_guard guard{state};
	auto const wanted = lockOf(*info, *lock);
	server->send(together(askWhoLocks(wanted)), [=, number = wanted.file->number, asked = *lock](Responses& responses) {
		if (int const error = responses[0].error()) {
			fuse_reply_err(request, error);
			return;
		}
		LockHolder const holder{responses[0]};
		auto* const file = findOpen(wanted.file, number);
		auto reply = asked;
		if (holder.type == LockType::None || !file || isLeftOver(*file->node, holder, wanted)) {
			reply.l_type = F_UNLCK;
		} else {
			reply.l_type = holder.type == LockType::Exclusive ? F_WRLCK : F_RDLCK;
			reply.l_whence = SEEK_SET;
			reply.l_start = static_cast<off_t>(std::min(holder.first, LastOffset));
			reply.l_len = holder.last >= LastOffset ? 0 : static_cast<off_t>(holder.last - holder.first + 1);
			reply.l_pid = holder.isOurs() ? static_cast<pid_t>(holder.process) : 0;  // A process of another computer
		}
		fuse_reply_lock(request, &reply);
	});
}

/// Somebody else can have the lock, so the program must not change the file any more. Its requests get errors as if the
/// file was gone, and those that wait to be sent again too.
void loseLock(OpenFile& file) {
	auto const& places = file.node->places;
	report("a lock was lost. The program has to open the file again: " + (places.empty() ? "" : places.back().name),
			LOG_ERR);
	file.isLockLost = true;
	forgetLocks(file);
	server->drop(file.fid);
}

/// A lock of the old connection was asked for again.
void takeLockAgain(OpenFile& file, uint64_t id, Response& response, Response& whoLocks) {
	auto& locks = file.node->locks;
	auto const lock = std::find_if(locks.begin(), locks.end(), [&](auto const& held) { return held.id == id; });
	if (lock == locks.end() || file.isLockLost) return;  // Released meanwhile
	int const error = response.error();
	auto const status = LockStatus{error ? uint8_t{0} : response.get<uint8_t>()};
	if (!error && status == LockStatus::Success) {
		lock->isWanting = false;
		return;
	}
	bool isWanting = !error && status == LockStatus::Grace;
	if (!error && status == LockStatus::Blocked && !whoLocks.error()) {
		LockHolder const holder{whoLocks};
		// Until the server has released it for the old connection, nobody else can get it
		isWanting = holder.type == LockType::None || isLeftOver(*file.node, holder, *lock);
	}
	if (!isWanting) {
		loseLock(file);
		return;
	}
	lock->isWanting = true;
	++wantingLocks;
	lockWork.notify_all();
}

/// Add requests for the locks of a file, two for each. Returns their numbers.
std::vector<uint64_t> askForLocksAgain(OpenFile const& file, std::vector<Request>& requests) {
	std::vector<uint64_t> result;
	for (auto& held : file.node->locks) {
		if (held.file != &file) continue;
		// If it is still wanting since an earlier loss, somebody may have had it meanwhile
		if (!held.isWanting) held.sureUntil = server->lastSeen();
		requests.push_back(askAgain(held));
		requests.push_back(askWhoLocks(held));
		held.isWanting = true;
		result.push_back(held.id);
	}
	return result;
}

/// Ask for all locks that the server had for the old connection.
void askForWantingLocks() {
	wantingLocks = 0;
	for (auto* const file : openFiles) {
		auto const& locks = file->node->locks;
		for (auto const& held : locks) {
			if (held.file != file || !held.isWanting) continue;
			++wantingLocks;
			server->send(together(askAgain(held), askWhoLocks(held)),
					[file, number = file->number, id = held.id](Responses& responses) {
				if (auto* const same = findOpen(file, number)) takeLockAgain(*same, id, responses[0], responses[1]);
			});
		}
	}
}

/// Ask again for locks that others had.
[[noreturn]] void retryLocks() {
	std::unique_lock lock{state};
	auto nextWanting = Clock::time_point{};
	auto wantingSince = nextWanting;
	while (true) {
		auto const now = Clock::now();
		auto next = Clock::time_point::max();
		std::list<LockWait> due;
		for (auto each = lockWaits.begin(); each != lockWaits.end();) {
			auto const wait = each++;
			if (wait->next <= now || wait->request.isAnswered() || wait->request.isInterrupted()) {
				due.splice(due.end(), lockWaits, wait);
			} else {
				next = std::min(next, wait->next);
			}
		}
		for (auto const& wait : due) {
			if (wait.request.isInterrupted()) {
				fuse_reply_err(wait.request, EINTR);
			} else if (!wait.request.isAnswered()) {
				askForLock(wait);
			}
		}
		if (wantingLocks > 0 && !server->isParked()) {
			if (nextWanting <= now) {
				askForWantingLocks();
				// Often the server is about to notice the end of the old connection. Then every moment counts, as
				// others can take the lock. Later, many clients could be asking
				if (now > nextWanting + MaxLockPause) wantingSince = now;
				nextWanting = now + (now < wantingSince + std::chrono::seconds{3} ? LockPause : MaxLockPause);
			}
			next = std::min(next, nextWanting);
		}
		if (next == Clock::time_point::max()) {
			lockWork.wait(lock);
		} else {
			lockWork.wait_until(lock, next);
		}
	}
}

/// Have the kernel read files again that were locked. It waits for reads that go on, so nobody else may wait for this.
[[noreturn]] void refreshLocked() {
	std::unique_lock lock{state};
	while (true) {
		refreshWork.wait(lock, [] { return !toRefresh.empty(); });
		auto const [request, inode, size, isShorter, number, ownChanges] = toRefresh.front();
		toRefresh.pop_front();
		if (isShorter) {
			lock.unlock();
			fuse_lowlevel_notify_inval_inode(session, inode, 0, 0);
			lock.lock();
			if (correctSize(lock, number, ownChanges)) {
				fuse_reply_err(request, 0);
				continue;
			}
		}
		lock.unlock();
		// The kernel has to know the size before the program goes on. To append, it does not ask for a new one. And an
		// answer to 'stat' is given to the program, but not used by the kernel, if this function is called for another
		// program meanwhile: then the kernel finds nothing to read in a file that was empty. Storing the last byte makes
		// the size larger. It is not the real one, but the kernel forgets it again at once. Never store it if the size
		// is known: others with a shared lock could read it. For files that got shorter, see correctSize()
		if (size > 0) {
			char last = 0;
			fuse_bufvec data = FUSE_BUFVEC_INIT(1);
			data.buf[0].mem = &last;
			fuse_lowlevel_notify_store(session, inode, size - 1, &data, FUSE_BUF_NO_SPLICE);
		}
		fuse_lowlevel_notify_inval_inode(session, inode, 0, 0);
		lock.lock();
		fuse_reply_err(request, 0);
	}
}

// ---- Connecting again -----------------------------------------------------------------------------------------------
//
// The server has forgotten all fids. Files are looked for by the names they had, one level of directories after
// another, and get the same fids as before, so that all requests that wait are still right. What was not answered is
// sent again. Whoever has removed or renamed a file meanwhile makes it stale: the kernel looks for its name again then,
// but programs that have it open get errors.

constexpr size_t MaxAtOnce = 5000;  ///< Files, as there are only so many tags

struct Recovery {
	std::deque<std::vector<uint64_t>> levels;  ///< Inode numbers of nodes, with those of directories first
	std::unordered_set<uint64_t>      asked;   ///< Those that were looked for by their last name
	size_t                            pending{0};
	size_t                            stale{0};
};

/// Drop what belonged to the old connection, and find out in which order nodes have to be looked for.
std::shared_ptr<Recovery> planRecovery() {
	auto plan = std::make_shared<Recovery>();
	forgetAll();
	auto const now = Clock::now();
	std::unordered_map<uint64_t, std::vector<uint64_t>> children;
	std::vector<Node*> found;
	for (auto const& [inode, node] : nodes) {
		if (!node) continue;
		if (auto const ahead = std::exchange(node->ahead, {})) server->forget(ahead->fid);
		if (node->wroteAt != Clock::time_point{} && now < node->wroteAt + UnsafeTime) {
			// Until somebody syncs the file, or it would have been written again
			node->unsafeUntil = now + 10 * UnsafeTime;
		}
		node->wroteAt = {};
		if (node == &root || node->fid == NoFid) continue;
		node->isStale = true;
		found.push_back(node);
	}
	// If the server has renamed a file, but its answer was lost, only the new name is right. Otherwise the last one is
	for (auto const& removal : server->sentRemovals()) {
		auto const each = nodes.find(removal.inode);
		if (removal.newDirectory == 0 || each == nodes.end() || !each->second) continue;
		auto& places = each->second->places;
		Place const place{removal.newDirectory, removal.newName};
		if (std::find(places.begin(), places.end(), place) == places.end()) places.insert(places.begin(), place);
	}
	// Files that are asleep can stay so, but not the directories of others
	for (size_t i = 0; i < found.size(); ++i) {
		auto const& places = found[i]->places;
		if (!places.empty()) children[places.back().directory].push_back(found[i]->attributes.st_ino);
		for (auto const& place : places) {
			auto const above = nodes.find(place.directory);
			auto* const directory = above == nodes.end() ? nullptr : above->second;
			if (!directory || directory->fid != NoFid) continue;
			setAwake(*directory, server->unusedFid());
			directory->isStale = true;
			found.push_back(directory);
		}
	}
	for (auto const& each : forgotten) each.node->isStale = each.node->fid != NoFid;
	for (auto* const file : openFiles) {
		if (now < file->node->unsafeUntil) file->isUnsafe = true;
	}
	for (auto* const directory : openDirectories) {
		for (auto& entry : directory->entries) {
			if (entry.isHere && entry.fid != NoFid) server->forget(std::exchange(entry.fid, NoFid));
		}
	}
	std::vector<uint64_t> level{root.attributes.st_ino};
	while (!level.empty()) {
		std::vector<uint64_t> next;
		for (auto const inode : level) {
			auto const below = children.find(inode);
			if (below == children.end()) continue;
			next.insert(next.end(), below->second.begin(), below->second.end());
			children.erase(below);  // Each only once, whatever the parents are
		}
		for (size_t at = 0; at < next.size(); at += MaxAtOnce) {
			auto const end = next.begin() + static_cast<std::ptrdiff_t>(std::min(at + MaxAtOnce, next.size()));
			plan->levels.emplace_back(next.begin() + static_cast<std::ptrdiff_t>(at), end);
		}
		level = std::move(next);
	}
	return plan;
}

void sendRecovery(std::shared_ptr<Recovery> const& plan, std::vector<Request> requests, Done done,
				  void (*next)(std::shared_ptr<Recovery> const&)) {
	++plan->pending;
	server->send(std::move(requests), [=](Responses& responses) {
		done(responses);
		if (--plan->pending == 0) next(plan);
	}, {Purpose::Recovery});
}

void finishRecovery(std::shared_ptr<Recovery> const& plan) {
	report(plan->stale == 0 ? "connected again"
			: "connected again. Files that were not found any more: " + std::to_string(plan->stale), LOG_NOTICE);
	server->resume();
	if (options.news) listen();
}

/// Open again what programs have open.
void recoverOpen(std::shared_ptr<Recovery> const& plan) {
	++plan->pending;
	for (auto* const file : openFiles) {
		if (file->node->isStale) forgetLocks(*file);
		if (file->node->isStale || file->isLockLost) continue;
		auto const fid = file->fid;
		auto requests = together(walk(file->node->fid, fid), std::move(Request{LOpen}.add(fid).add(file->flags)));
		auto const locks = askForLocksAgain(*file, requests);
		sendRecovery(plan, std::move(requests), [=, number = file->number](Responses& responses) {
			bool const isOpen = !responses[0].error() && !responses[1].error();
			if (!responses[0].error() && !isOpen) server->drop(fid);
			auto* const same = findOpen(file, number);
			if (!same) return;
			if (!isOpen) forgetLocks(*same);
			for (size_t i = 0; isOpen && i < locks.size(); ++i) {
				takeLockAgain(*same, locks[i], responses[2 + 2 * i], responses[3 + 2 * i]);
			}
		}, finishRecovery);
	}
	for (auto* const directory : openDirectories) {
		if (directory->node->isStale || directory->fid == NoFid || directory->isComplete) continue;
		auto const fid = directory->fid;
		sendRecovery(plan, together(walk(directory->node->fid, fid),
				std::move(Request{LOpen}.add(fid).add(uint32_t{O_RDONLY | O_DIRECTORY}))), [=](Responses& responses) {
			if (!responses[0].error() && responses[1].error()) server->drop(fid);
		}, finishRecovery);
	}
	if (--plan->pending == 0) finishRecovery(plan);
}

/// Where the last name of a file is, if the server knows that directory
Node const* directoryOf(Node const& node) {
	if (node.places.empty()) return nullptr;
	auto const found = nodes.find(node.places.back().directory);
	auto const* const directory = found == nodes.end() ? nullptr : found->second;
	return directory && !directory->isStale && directory->fid != NoFid ? directory : nullptr;
}

/// Files that were not found can have other names. A directory that is found by another one has files below it, so they
/// are looked for before any other name is tried, and directories before files.
void lookElsewhere(Recovery& plan) {
	std::vector<uint64_t> next;
	std::vector<Node*> directories;
	std::vector<Node*> files;
	for (auto const& [inode, node] : nodes) {
		if (!node || !node->isStale) continue;
		if (plan.asked.count(inode) == 0 && directoryOf(*node)) {
			next.push_back(inode);
		} else if (node->places.size() > 1) {
			(S_ISDIR(node->attributes.st_mode) ? directories : files).push_back(node);
		}
	}
	if (next.empty()) {
		for (auto* const node : directories.empty() ? files : directories) {
			node->places.pop_back();
			plan.asked.erase(node->attributes.st_ino);
			next.push_back(node->attributes.st_ino);
		}
	}
	for (size_t at = 0; at < next.size(); at += MaxAtOnce) {
		auto const end = next.begin() + static_cast<std::ptrdiff_t>(std::min(at + MaxAtOnce, next.size()));
		plan.levels.emplace_back(next.begin() + static_cast<std::ptrdiff_t>(at), end);
	}
}

/// Find the files of the next level.
void recoverNodes(std::shared_ptr<Recovery> const& plan) {
	if (plan->levels.empty()) lookElsewhere(*plan);
	if (plan->levels.empty()) {
		plan->stale = static_cast<size_t>(std::count_if(nodes.begin(), nodes.end(),
				[](auto const& each) { return each.second && each.second->isStale; }));
		recoverOpen(plan);
		return;
	}
	auto const level = std::move(plan->levels.front());
	plan->levels.pop_front();
	++plan->pending;
	for (auto const inode : level) {
		auto const found = nodes.find(inode);
		if (found == nodes.end() || !found->second) continue;  // Forgotten meanwhile
		auto const* const node = found->second;
		auto const* const parent = directoryOf(*node);
		if (!parent) continue;
		plan->asked.insert(inode);
		auto const fid = node->fid;
		sendRecovery(plan, together(walk(parent->fid, fid, node->places.back().name), getAttrAndWatch(fid)),
				[=](Responses& responses) {
			if (responses[0].error()) return;
			Attributes attributes;
			bool const isRead = readAttributes(responses[1], attributes);
			auto const known = nodes.find(inode);
			auto* const same = known == nodes.end() ? nullptr : known->second;
			if (!same || same->fid != fid) return;  // Forgotten: a clunk for the fid is going to be sent
			bool const isSameType = (attributes.st_mode & S_IFMT) == (same->attributes.st_mode & S_IFMT);
			if (!isRead || attributes.st_ino != inode || !isSameType) {
				server->drop(fid);  // Another file has the name now
				return;
			}
			setAttributes(*same, attributes);
			same->isWatched = attributes.isWatched;
			same->isStale = false;
		}, recoverNodes);
	}
	if (--plan->pending == 0) recoverNodes(plan);
}

// ---- Start ----------------------------------------------------------------------------------------------------------

void init(void*, fuse_conn_info* connection) {
	connection->max_read = MessageSize;  // The same as in the options of the mount
	connection->max_write = WriteSize;
	connection->max_background = 64;
	connection->congestion_threshold = 48;
	fuse_set_feature_flag(connection, FUSE_CAP_READDIRPLUS);
	fuse_unset_feature_flag(connection, FUSE_CAP_READDIRPLUS_AUTO);
	fuse_set_feature_flag(connection, FUSE_CAP_PARALLEL_DIROPS);
}

fuse_lowlevel_ops allOperations() {
	fuse_lowlevel_ops operations{};
	operations.init = init;
	operations.lookup = Asking<lookup>::call;
	operations.forget = forget;
	operations.forget_multi = forgetMulti;
	operations.getattr = Asking<getattr>::call;
	operations.setattr = Asking<setattr>::call;
	operations.open = Asking<open>::call;
	operations.read = Asking<readFile>::call;
	operations.write = Asking<writeFile>::call;
	operations.flush = Asking<flush>::call;
	operations.fsync = Asking<fsync>::call;
	operations.getlk = Asking<getLock>::call;
	operations.setlk = Asking<setLock>::call;
	operations.flock = Asking<setFlock>::call;
	operations.release = Asking<release>::call;
	operations.create = Asking<create>::call;
	operations.mkdir = Asking<mkdir>::call;
	operations.symlink = Asking<symlink>::call;
	operations.link = Asking<link>::call;
	operations.readlink = Asking<readlink>::call;
	operations.unlink = Asking<unlink>::call;
	operations.rmdir = Asking<rmdir>::call;
	operations.rename = Asking<rename>::call;
	operations.opendir = Asking<opendir>::call;
	operations.readdir = Asking<readdir>::call;
	operations.readdirplus = Asking<readdirplus>::call;
	operations.releasedir = Asking<releasedir>::call;
	operations.statfs = Asking<statfs>::call;
	return operations;
}

/// Propose a version, and tell what the server answers. Empty if there is no answer that can be used.
std::string negotiate(char const* version) {
	std::string answer;
	server->send(together(std::move(Request{Version}.add(MessageSize).add(version))), [&](Responses& responses) {
		if (!responses[0].error() && responses[0].get<uint32_t>() >= WriteSize + 24) {
			answer = responses[0].bytes(responses[0].get<uint16_t>());
		}
	}, {Purpose::Recovery});
	return server->receiveOne() ? answer : std::string{};
}

/// The version with the promises that this program can use
std::string versionWith(bool news, bool creations) {
	return std::string{"9P2000.L+ordered"} + (news ? "+changes" : "") + (creations ? "+creations" : "");
}

/// Give this connection a name, by which the server knows what it has made after it was lost. The connection before
/// ends with that, and this waits until the server does nothing for it any more: what it had begun could otherwise
/// come after what is sent now, and remove or overwrite that. Returns what is wrong, or an empty string.
std::string nameConnection() {
	std::random_device random;
	char name[33];
	snprintf(name, sizeof(name), "%08x%08x%08x%08x", random(), random(), random(), random());
	auto const& last = server->lastName();
	auto const wanted = std::string{"/connection/"} + name + (last.empty() ? "" : "/" + last);
	auto const end = Clock::now() + SetUpLimit;
	for (auto pause = std::chrono::milliseconds{1};; pause = std::min(pause * 2, std::chrono::milliseconds{100})) {
		int error = 0;
		server->send(together(walk(root.fid, root.fid, wanted)), [&](Responses& responses) {
			error = responses[0].error();
		}, {Purpose::Recovery});
		if (!server->receiveOne()) return "the server does not answer";
		if (!error) {
			server->setName(name);
			return {};
		}
		if (error != EBUSY) return std::string{"the server does not take a name for the connection: "} + strerror(error);
		if (Clock::now() > end) return "the server still works for the connection before";
		std::this_thread::sleep_for(pause);
	}
}

/// Agree on the version and attach the root. The only place that waits for the server. Nothing else may be asked
/// meanwhile, as the next answer has to be the one that is waited for.
bool attach(char const* user, char const* tree) {
	bool isAccepted = false;
	auto const answer = options.ordered ? negotiate(versionWith(options.news, true).c_str()) : std::string{};
	bool const isNamed = answer == versionWith(true, true) || answer == versionWith(false, true);
	options.ordered = isNamed || answer == versionWith(true, false) || answer == versionWith(false, false);
	options.news = options.news && (answer == versionWith(true, true) || answer == versionWith(true, false));
	if (!options.ordered) {
		// The server may do things in another order: ask one thing at a time
		options.batch = false;
		if (negotiate("9P2000.L") != "9P2000.L") return false;
	}
	if (options.verbose) {
		fprintf(stderr, "%s: the server %s\n", Program,
				options.ordered ? "keeps requests in order" : "promises no order: slower");
		fprintf(stderr, "%s: the server %s\n", Program,
				options.news ? "tells what others change" : "does not tell what others change");
	}
	root.fid = server->newFid();
	server->send(together(std::move(Request{Attach}.add(root.fid).add(NoFid).add(user).add(tree).add(NoFid))),
			[&](Responses& responses) { isAccepted = !responses[0].error(); }, {Purpose::Recovery});
	if (!server->receiveOne() || !isAccepted) return false;
	if (isNamed && !nameConnection().empty()) return false;
	if (options.news) {
		newsFid = server->newFid();
		server->send(together(walk(root.fid, newsFid, "/changes")),
				[&](Responses& responses) { options.news = !responses[0].error(); }, {Purpose::Recovery});
		if (!server->receiveOne()) return false;
	}
	server->send(together(getAttrAndWatch(root.fid)), [&](Responses& responses) {
		Attributes attributes;
		isAccepted = readAttributes(responses[0], attributes);
		root.attributes = attributes;
		root.isWatched = attributes.isWatched;
	}, {Purpose::Recovery});
	if (!server->receiveOne() || !isAccepted) return false;
	if (options.news) listen();
	return true;
}

/// The same for a new connection to a server that has to be able to do the same, and with the same fids. Returns what
/// is wrong, or an empty string.
std::string attachAgain(char const* user, char const* tree) {
	auto const wanted = options.ordered ? versionWith(options.news, false) : std::string{"9P2000.L"};
	auto const answer = negotiate((options.ordered ? versionWith(options.news, true) : wanted).c_str());
	bool const isNamed = options.ordered && answer == versionWith(options.news, true);
	if (answer.empty()) return "the server does not answer";
	if (answer != wanted && !isNamed) return "the server can not do '" + wanted + "' any more";

	std::string problem;
	bool isAnswered = true;
	auto const ask = [&](Request request, char const* what) {
		if (!isAnswered || !problem.empty()) return Response{};
		Response answered;
		server->send(together(std::move(request)), [&](Responses& responses) { answered = std::move(responses[0]); },
				{Purpose::Recovery});
		isAnswered = server->receiveOne();
		if (!isAnswered) {
			problem = "the server does not answer";
		} else if (int const error = answered.error()) {
			problem = std::string{what} + ": " + strerror(error);
		}
		return answered;
	};
	ask(std::move(Request{Attach}.add(root.fid).add(NoFid).add(user).add(tree).add(NoFid)),
		"the server refuses the user or the tree");
	if (isNamed && problem.empty()) problem = nameConnection();
	if (options.news) ask(walk(root.fid, newsFid, "/changes"), "the server tells no changes");
	auto found = ask(getAttrAndWatch(root.fid), "can not look at the tree");
	if (!problem.empty()) return problem;

	Attributes attributes;
	if (!readAttributes(found, attributes)) return "the server sent invalid attributes";
	std::lock_guard lock{state};
	if (attributes.st_ino != root.attributes.st_ino) {  // Such as the directory below a disk that is not mounted yet
		return "the server has another directory there now";
	}
	root.attributes = attributes;
	root.isWatched = attributes.isWatched;
	return {};
}

struct Settings {
	tls_settings tls{};
	remote       from{};
	std::string  user;
	char const*  port{"5640"};
	bool allowOther{false};
	bool foreground{false};
	bool debug{false};
};

/// Make a new connection. Returns 0 or -1, as the functions of the helper do.
int connectTo(Settings const& settings, error* e) {
	int const fd = net_connect(settings.from.host, settings.port, e);
	if (fd < 0) return -1;
	SSL* const ssl = tls_connect(fd, &settings.tls, e);
	if (!ssl || net_ready(fd, e) != 0) {
		if (ssl) SSL_free(ssl);
		close(fd);
		return -1;
	}
	SSL_set_mode(ssl, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
	// The default. Without it, new keys and an answer that arrive together look as if there was nothing to read.
	// But OpenSSL has both already, so the network would be waited for in vain
	SSL_set_mode(ssl, SSL_MODE_AUTO_RETRY);
	SSL_set_read_ahead(ssl, 1);
	SSL_set_default_read_buffer_len(ssl, 256 * 1024);
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
	server->use(ssl, fd);
	return 0;
}

/// Take responses, and connect again whenever the connection ends.
void receive(Settings const& settings) {
	std::minstd_rand random{std::random_device{}()};
	while (true) {
		server->receive();
		server->lose();
		if (options.reconnect == 0) {
			report("the connection was lost", LOG_ERR);
			server->failAll();
			fuse_session_exit(session);
			return;
		}
		report("the connection was lost: connecting again");
		std::string last;
		for (double pause = 0.1;; pause = std::min(pause * 2, 10.0)) {
			error e{};
			std::string problem = connectTo(settings, &e) != 0 ? e.text
				: attachAgain(settings.user.c_str(), settings.from.path);
			if (problem.empty()) break;
			server->lose();
			if (problem != last) report(problem);  // Not again and again
			last = problem;
			// All clients of a server that was started again should not come at the same moment
			std::this_thread::sleep_for(seconds(pause * std::uniform_real_distribution{0.5, 1.5}(random)));
		}
		std::lock_guard lock{state};
		server->beginRecovery();
		recoverNodes(planRecovery());
	}
}

/// While the server is away, somebody has to look after the programs that wait.
[[noreturn]] void supervise() {
	std::unique_lock lock{state};
	while (true) {
		trouble.wait(lock, [] { return server->isParked() || Question::isAnyInterrupted(); });
		server->giveUp();
		if (server->isSilent(std::chrono::seconds{2})) Question::answerKilled();
		trouble.wait_for(lock, std::chrono::milliseconds{500});
	}
}

/// As fuse_session_loop does, but looks for responses of the server before it sleeps.
int serve() {
	fuse_buf buffer{};
	int result = 0;
	while (!fuse_session_exited(session)) {
		server->watch(fuse_session_fd(session));
		result = fuse_session_receive_buf(session, &buffer);
		if (result == -EINTR) continue;
		if (result <= 0) break;
		fuse_session_process_buf(session, &buffer);
	}
	free(buffer.mem);
	return result < 0 && result != -EINTR ? result : 0;
}

int fail(char const* what) {
	fprintf(stderr, "%s: %s\n", Program, what);
	return 1;
}

constexpr char Help[] =
	"Usage: mount.9pfuse <host>:<path> <mountpoint> -o cert=<file>,key=<file>[,...] [flags]\n"
	"\n"
	"Mount a 9P file system over TLS 1.3 with FUSE, as a normal user.\n"
	"Also used by 'mount -t 9pfuse <host>:<path> <mountpoint> -o ...'.\n"
	"Unmount it with: fusermount3 -u <mountpoint>\n"
	"\n"
	"Options, with -o or as long flags. See mount.9pfuse(8) for more of them:\n"
	"  cert=<file>        your certificate, followed by its issuers if any (PEM)\n"
	"  key=<file>         its private key, without a passphrase (PEM)\n"
	"  ca=<file>          authorities that may issue the server's certificate\n"
	"                     (default: those that the system trusts)\n"
	"  servername=<name>  name in the server's certificate, if it is not <host>\n"
	"  port=<number>      default 5640\n"
	"  uname=<user>       user on the server (default: the one in the certificate)\n"
	"  allow_other        let everyone on this computer use the mount\n"
	"  reconnect=<s>      how long programs wait for a lost server before they get\n"
	"                     errors (default 300), 0 to end the mount instead\n"
	"  sync-on-close      have the server put a file on its disk when it is closed\n"
	"Others are ro, nodev, nosuid, noexec and noatime. Defaults: nodev,nosuid\n"
	"\n"
	"Flags:\n"
	"  -r, --read-only    same as -o ro\n"
	"  -f, --dry-run      connect and check everything, but do not mount\n"
	"  -v, --verbose      say what the server can do\n"
	"      --foreground   do not go to the background\n"
	"      --help, --version\n";

constexpr helper_option KnownOptions[] = {
	{"cert", 1}, {"key", 1}, {"ca", 1}, {"servername", 1}, {"port", 1}, {"uname", 1},
	{"allow_other", 0}, {"allow-other", 0}, {"foreground", 0}, {"debug", 0}, {"sync-on-close", 0},
	{"no-batch", 0}, {"no-prefetch", 0}, {"no-write-behind", 0}, {"no-known-names", 0}, {"no-open-ahead", 0},
	{"no-server-checks", 0}, {"no-ordered", 0}, {"no-news", 0},
	{"reconnect", 1}, {"max-fids", 1}, {"records-per-key", 1}, {"spin", 1}, {"window", 1}, {"timeout", 1},
	{"remember", 1}, {"silence", 1}, {"kernel-time", 1},
	{nullptr, 0}
};

int setPort(Settings& settings, char const* value, error* e) {
	unsigned long port = 0;  // NOLINT(runtime/int): the type of parse_number
	if (parse_number(value, 1, 65535, &port) != 0) return fail(e, "invalid port: %s", value);
	settings.port = value;
	return 0;
}

int setNumber(unsigned& dest, char const* name, char const* value, unsigned long max,  // NOLINT(runtime/int)
			  error* e) {
	unsigned long number = 0;  // NOLINT(runtime/int): the type of parse_number
	if (parse_number(value, 0, max, &number) != 0) return fail(e, "invalid %s: %s", name, value);
	dest = static_cast<unsigned>(number);
	return 0;
}

int setMaxFids(char const* value, error* e) {
	if (setNumber(options.maxFids, "max-fids", value, 1U << 30, e) != 0) return -1;
	return options.maxFids < 64 ? fail(e, "invalid max-fids: %s", value) : 0;
}

int setSeconds(double& dest, std::string_view name, char const* value, error* e) {
	char* end = nullptr;
	double const seconds = strtod(value, &end);
	// The comparison is false for what is no number
	if (end == value || *end != '\0' || !(seconds >= 0 && seconds <= 86400) || (name == "silence" && seconds <= 0)) {
		return fail(e, "invalid %s: %s", std::string{name}.c_str(), value);
	}
	dest = seconds;
	return 0;
}

int setOption(void* context, char const* text, char const* value, error* e) {
	auto& settings = *static_cast<Settings*>(context);
	std::string_view const name = text;
	if (name == "cert") settings.tls.certificate = value;
	else if (name == "key") settings.tls.key = value;
	else if (name == "ca") settings.tls.authorities = value;
	else if (name == "servername") settings.tls.server_name = value;
	else if (name == "uname") settings.user = value;
	else if (name == "allow_other" || name == "allow-other") settings.allowOther = true;
	else if (name == "foreground") settings.foreground = true;
	else if (name == "debug") settings.debug = true;
	else if (name == "sync-on-close") options.syncOnClose = true;
	else if (name == "no-batch") options.batch = false;
	else if (name == "no-prefetch") options.prefetch = false;
	else if (name == "no-write-behind") options.writeBehind = false;
	else if (name == "no-known-names") options.knowNames = false;
	else if (name == "no-open-ahead") options.openAhead = false;
	else if (name == "no-server-checks") options.serverChecks = false;
	else if (name == "no-ordered") options.ordered = false;
	else if (name == "no-news") options.news = false;
	else if (name == "reconnect") return setNumber(options.reconnect, text, value, 7 * 86400, e);
	else if (name == "max-fids") return setMaxFids(value, e);
	else if (name == "records-per-key") return setNumber(options.recordsPerKey, text, value, 1U << 24, e);
	else if (name == "spin") return setNumber(options.spin, text, value, 1'000'000, e);
	else if (name == "window") return setNumber(options.window, text, value, 64, e);
	else if (name == "timeout") return setSeconds(options.timeout, name, value, e);
	else if (name == "remember") return setSeconds(options.remember, name, value, e);
	else if (name == "silence") return setSeconds(options.silence, name, value, e);
	else if (name == "kernel-time") return setSeconds(options.kernelTime, name, value, e);
	else if (name == "port") return setPort(settings, value, e);
	return 0;
}

/// What libfuse has to know. It takes a comma or a backslash within a value only after a backslash.
std::string mountOptions(mount_config const& config, Settings const& settings) {
	std::string result = "subtype=9pfuse,max_read=1048576,fsname=";
	for (char const* c = config.source; *c; ++c) {
		if (*c == ',' || *c == '\\') result += '\\';
		result += *c;
	}
	char flags[256];
	ms_flags_string(config.ms_flags, flags, sizeof(flags));
	if (config.ms_flags) result.append(",").append(flags);
	if (settings.allowOther) result += ",allow_other";
	if (settings.debug) result += ",debug";
	if (!options.serverChecks) result += ",default_permissions";
	return result;
}

}  // namespace

int main(int argc, char** argv) {
	static mount_config config;  // It keeps the values of all options
	Settings settings;
	helper_spec spec{};
	spec.name = Program;
	spec.source_kind = "<host>:<path>";
	spec.options = KnownOptions;
	spec.ms_flags = MS_NODEV | MS_NOSUID;
	spec.set = setOption;
	error e{};
	if (mount_config_parse(&config, &spec, &settings, argc, argv, &e) != 0) {
		fprintf(stderr, "%s: %s\nTry '%s --help'.\n", Program, e.text, Program);
		return 1;
	}
	if (config.action == ACTION_HELP) {
		fputs(Help, stdout);
		return 0;
	}
	if (config.action == ACTION_VERSION) {
		printf("%s %s\n", Program, APSIOD_VERSION);
		return 0;
	}
	if (config.fsdata[0]) return fail((std::string{"unknown option: "} + config.fsdata).c_str());
	if (config.mount_namespace) return fail("another mount namespace is not supported");
	options.verbose = config.verbose;
	auto& tls = settings.tls;
	if (!tls.certificate || !tls.key) return fail("the options cert= and key= are needed");

	auto const& from = settings.from;
	if (remote_parse(config.source, &settings.from, &e) != 0) return fail(e.text);
	if (settings.user.empty()) {
		char certified[256];
		if (tls_user_of(tls.certificate, certified, sizeof(certified), &e) != 0) return fail(e.text);
		settings.user = certified;
	}
	if (!tls.server_name) tls.server_name = from.host;

	// They are read again for each connection, and in the background the current directory is another one
	std::array<std::string, 3> paths;
	char const** const files[] = {&tls.certificate, &tls.key, &tls.authorities};
	for (size_t i = 0; i < paths.size(); ++i) {
		if (!*files[i]) continue;
		std::error_code failure;
		paths[i] = std::filesystem::absolute(*files[i], failure);
		if (failure) return fail("can not find the current directory");
		*files[i] = paths[i].c_str();
	}

	signal(SIGPIPE, SIG_IGN);
	openlog(Program, LOG_PID, LOG_DAEMON);
	server = new Connection;
	server->whenAnswered = deleteForgotten;
	if (connectTo(settings, &e) != 0) return fail(e.text);
	if (!attach(settings.user.c_str(), from.path)) return fail("the server refuses the user or the tree");
	if (config.fake) return 0;
	nodes[root.attributes.st_ino] = &root;

	std::error_code failure;
	auto const mountPoint = std::filesystem::canonical(config.target, failure);
	if (failure) return fail("can not find the directory to mount at");

	auto const operations = allOperations();
	auto fuseOptions = mountOptions(config, settings);
	char dash[] = "-o";
	char* arguments[] = {argv[0], dash, fuseOptions.data(), nullptr};
	fuse_args fuseArguments{3, arguments, 0};
	session = fuse_session_new(&fuseArguments, &operations, sizeof(operations), nullptr);
	if (!session || fuse_session_mount(session, config.target) != 0) return fail("can not mount");
	fuse_daemonize(settings.foreground);
	startMeasuring(mountPoint);
	std::thread{receive, std::cref(settings)}.detach();
	std::thread{supervise}.detach();
	std::thread{retryLocks}.detach();
	std::thread{refreshLocked}.detach();
	std::thread{keepInTouch}.detach();
	int const result = serve();
	std::lock_guard lock{state};  // Nobody may answer any more
	fuse_session_unmount(session);
	_exit(result ? 1 : 0);
}
