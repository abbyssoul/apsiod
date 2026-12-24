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
 * An experiment, not a product: a 9P2000.L client that does not wait.
 *
 * It mounts by FUSE. Everything the kernel asks for is sent as one batch of requests, which takes one round trip, and
 * the answer goes back when the last response has arrived. Nothing here blocks: one thread takes requests from the
 * kernel, the other takes responses from the server. The first also takes responses if they are expected soon, as
 * waking another thread can take longer than the server and the network do: see watch().
 *
 * Each idea can be turned off by an option, to measure what it is worth. See README.md.
 */
#define FUSE_USE_VERSION 317
#include <fuse_lowlevel.h>
#include <openssl/err.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <optional>
#include <set>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

extern "C" {
#include "net.h"
#include "tls.h"
}

namespace {

constexpr uint32_t MessageSize = 1024 * 1024;
constexpr uint32_t BlockSize = 512 * 1024;      ///< What one request reads ahead
constexpr uint32_t WriteSize = 1020 * 1024;     ///< A whole number of pages that fits into a message
constexpr unsigned MaxWritesBehind = 8;         ///< Of one file: how many a program does not wait for
constexpr uint32_t NoFid = ~0U;
constexpr uint64_t AllAttributes = 0x7ff;

struct Options {
	bool     batch{true};      ///< Send requests that depend on each other together
	bool     prefetch{true};   ///< Read small files while opening them
	unsigned window{8};        ///< Blocks to read ahead, 0 to leave it to the kernel
	bool     writeBehind{true};
	bool     syncOnClose{false};  ///< As NFS does
	bool     ordered{true};    ///< Ask for libapsio's docs/ordered-requests.md, and rely on it if the server agrees
	double   timeout{3};       ///< Seconds to remember names and attributes
	bool     knowNames{true};  ///< Say that a name does not exist if the whole directory is known
	bool     openAhead{true};  ///< Open and read files while looking them up, where that was useful before
	bool     serverChecks{true};  ///< Leave permissions to the server, instead of asking for attributes to check them
	unsigned spin{1000};       ///< Microseconds to look for a response before sleeping, 0 to sleep at once
} options;

using Clock = std::chrono::steady_clock;

// ---- Messages -------------------------------------------------------------------------------------------------------

enum Type : uint8_t {
	Statfs = 8, LOpen = 12, LCreate = 14, GetAttr = 24, SetAttr = 26, ReadDir = 40, FSync = 50, MkDir = 72,
	RenameAt = 74, UnlinkAt = 76, Version = 100, Attach = 104, Walk = 110, Read = 116, Write = 118, Clunk = 120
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

	std::string const& finish(uint16_t tag) {
		auto const size = static_cast<uint32_t>(_data.size());
		memcpy(_data.data(), &size, 4);
		memcpy(_data.data() + 5, &tag, 2);
		return _data;
	}

private:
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

class Connection {
public:
	Connection(SSL* ssl, int fd) : _ssl{ssl}, _fd{fd} {
		for (int tag = Tags; tag > 0; --tag) _freeTags.push_back(static_cast<uint16_t>(tag));
	}

	/// Send requests, and call 'done' with all responses. It is called from the thread that receives.
	void send(std::vector<Request> requests, Done done) {
		auto batch = std::make_shared<Batch>();
		batch->requests = std::move(requests);
		batch->responses.resize(batch->requests.size());
		batch->done = std::move(done);
		batch->sent = Clock::now();
		std::lock_guard lock{state};
		++_batches;
		if (options.batch) {
			if (batch->requests.size() == 1) {
				write(prepare(batch, 0));  // No copy of what may be a large write
				return;
			}
			std::string data;
			for (size_t i = 0; i < batch->requests.size(); ++i) data += prepare(batch, i);
			write(data);
		} else {
			write(prepare(batch, 0));
		}
	}

	/// Take responses until the connection ends.
	void receive() {
		while (receiveAll()) waitForData();
		std::lock_guard lock{state};
		_isLost = true;
		while (!_waiting.empty()) {
			auto [batch, index] = _waiting.begin()->second;
			_waiting.erase(_waiting.begin());
			complete(batch, index, Response{});
		}
	}

	/// Look for responses without sleeping, while few requests wait and the server is usually quick. Processors that
	/// have nothing to do sleep, and take 0.1 ms and more to wake up. With a thread that receives, that is once more for
	/// each request. Returns when 'other' has something to read, at the latest after options.spin.
	void watch(int other) {
		if (_batches == 0 || _batches > FewBatches || _usualTime > options.spin) return;
		auto const end = Clock::now() + std::chrono::microseconds{options.spin};
		pollfd watched[] = {{_fd, POLLIN, 0}, {other, POLLIN, 0}};
		while (_batches > 0 && Clock::now() < end) {
			if (poll(watched, 2, 0) <= 0) continue;
			if (watched[0].revents && !receiveAll()) return;  // The receiver notices the end as well
			if (watched[1].revents) return;
		}
	}

	/// Take the responses that are here. False if the connection has ended.
	bool receiveAll() {
		std::lock_guard lock{_receiving};
		while (!_hasFailed && hasData()) {
			if (!receiveOne()) _hasFailed = true;
		}
		if (_hasFailed) shutdown(_fd, SHUT_RDWR);  // Wakes the other thread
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
		auto const found = _waiting.find(tag);
		if (found == _waiting.end()) return false;
		auto [batch, index] = found->second;
		_waiting.erase(found);
		_freeTags.push_back(tag);
		complete(batch, index, Response{static_cast<uint8_t>(head[4]), std::move(body)});
		return true;
	}

	uint32_t newFid() {
		std::lock_guard lock{state};
		if (_freeFids.empty()) return ++_lastFid;
		auto const fid = _freeFids.back();
		_freeFids.pop_back();
		return fid;
	}
	/// The server handles requests in order, so the fid can be used again as soon as this is sent.
	void clunk(uint32_t fid) {
		std::vector<Request> request;
		request.push_back(std::move(Request{Clunk}.add(fid)));
		std::lock_guard lock{state};
		send(std::move(request), [](Responses&) {});
		_freeFids.push_back(fid);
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
		size_t               received{0};
		Done                 done;
		Clock::time_point    sent;
	};
	static constexpr int    Tags = 60000;
	static constexpr size_t FewBatches = 2;  ///< What one program waits for, and a file that it has closed before

	std::string const& prepare(std::shared_ptr<Batch> const& batch, size_t index) {
		auto const tag = _freeTags.front();
		_freeTags.pop_front();
		_waiting.emplace(tag, std::make_pair(batch, index));
		return batch->requests[index].finish(tag);
	}

	void complete(std::shared_ptr<Batch> batch, size_t index, Response&& response) {
		batch->responses[index] = std::move(response);
		++batch->received;
		if (!options.batch && batch->received < batch->requests.size()) {
			if (batch->responses[index].error()) {  // As a client that waits would do: the rest makes no sense
				batch->received = batch->requests.size();
			} else {
				if (_isLost) return complete(batch, index + 1, Response{});
				write(prepare(batch, index + 1));
				return;
			}
		}
		if (batch->received < batch->requests.size()) return;
		--_batches;
		auto const time = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - batch->sent).count();
		_usualTime = (_usualTime * 7 + std::min<int64_t>(time, 100'000)) / 8;
		batch->done(batch->responses);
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
	void waitLocked() {
		pollfd waited[] = {
			{_fd, static_cast<int16_t>(POLLIN | (_unsent.empty() ? 0 : POLLOUT)), 0},
			{_hasUnsent, POLLIN, 0}
		};
		_sslMutex.unlock();
		poll(waited, 2, -1);
		_sslMutex.lock();
		if (waited[1].revents) {
			eventfd_t count;
			eventfd_read(_hasUnsent, &count);
		}
		if (!_unsent.empty()) _unsent.erase(0, writeSome(_unsent.data(), _unsent.size()));
	}
	bool wait(int result) {
		int const why = SSL_get_error(_ssl, result);
		if (why != SSL_ERROR_WANT_WRITE && why != SSL_ERROR_WANT_READ) return false;
		waitLocked();
		return true;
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
		auto const done = _unsent.empty() ? writeSome(data.data(), data.size()) : 0;
		if (done == data.size()) return;
		_unsent.append(data, done, data.npos);
		eventfd_write(_hasUnsent, 1);
	}

	SSL*                 _ssl;
	int                  _fd;
	std::mutex           _sslMutex;
	std::string          _unsent;
	int                  _hasUnsent{eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)};
	std::deque<uint16_t> _freeTags;
	std::vector<uint32_t> _freeFids;
	uint32_t             _lastFid{0};
	bool                 _isLost{false};
	std::mutex           _receiving;     ///< Of the thread that takes responses. Locked before 'state'
	bool                 _hasFailed{false};  ///< Protected by _receiving
	std::atomic<size_t>  _batches{0};    ///< Sent, and not answered completely
	std::atomic<int64_t> _usualTime{0};  ///< Microseconds until a batch is answered
	std::unordered_map<uint16_t, std::pair<std::shared_ptr<Batch>, size_t>> _waiting;
};

Connection* server;
fuse_session* session;

template <typename... R>
std::vector<Request> together(R&&... requests) {
	std::vector<Request> result;
	(result.push_back(std::move(requests)), ...);
	return result;
}

Request walk(uint32_t fid, uint32_t newFid) { return std::move(Request{Walk}.add(fid).add(newFid).add(uint16_t{0})); }
Request walk(uint32_t fid, uint32_t newFid, std::string_view name) {
	return std::move(Request{Walk}.add(fid).add(newFid).add(uint16_t{1}).add(name));
}
Request getAttr(uint32_t fid) { return std::move(Request{GetAttr}.add(fid).add(AllAttributes)); }
Request read(uint32_t fid, uint64_t offset, uint32_t size) {
	return std::move(Request{Read}.add(fid).add(offset).add(size));
}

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

struct Node {
	uint32_t    fid{NoFid};
	uint64_t    lookups{0};
	struct stat attributes{};
	unsigned    writing{0};   ///< Requests to write without a response yet
	std::deque<std::pair<fuse_req_t, size_t>> held;  ///< Those of them that a program still waits for, and their sizes
	unsigned    changes{0};   ///< Counts what makes data that was read before useless
	int         error{0};     ///< Of a write that was already reported as done
	uint64_t    parent{0};    ///< Inode number of the directory it was looked up in
	int         habit{0};     ///< Of a directory: how often files were opened after they were looked up
	std::optional<std::set<std::string, std::less<>>> names;  ///< Of a directory: all of them
	Clock::time_point namesUntil;
	std::shared_ptr<Ahead> ahead;
	std::vector<std::function<void()>> written;  ///< What waits for writing to be done
};

struct OpenFile {
	Node*    node;
	uint32_t fid;
	bool     hasWritten{false};
	uint64_t next{0};       ///< Where a program that reads in order goes on
	bool     isSequential{true};
	std::vector<std::shared_ptr<Block>> blocks;  ///< Read ahead, or about to arrive
};

struct Entry {
	std::string name;
	uint32_t    fid{NoFid};
	uint8_t     type{0};
	uint64_t    inode{0};
	int         error{0};
	struct stat attributes{};
};

struct OpenDirectory {
	Node*              node;
	uint32_t           fid{NoFid};
	std::deque<Entry>  entries;
	size_t             pending{0};     ///< Batches that have not been answered
	bool               isComplete{false};
	bool               isLearned{false};
	bool               isReleased{false};
	int                error{0};
	std::vector<std::function<void()>> waiting;
};

Node root;
std::unordered_map<uint64_t, Node*> nodes;  ///< By inode number

Node* nodeOf(fuse_ino_t inode) { return inode == FUSE_ROOT_ID ? &root : reinterpret_cast<Node*>(inode); }

bool readAttributes(Response& response, struct stat& to) {
	if (response.error()) return false;
	response.get<uint64_t>();  // valid
	response.get<uint8_t>();   // qid
	response.get<uint32_t>();
	to = {};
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

/// Do something once nothing is being written to the file, so that the server knows its size and content.
void onceWritten(Node& node, std::function<void()> what) {
	if (node.writing == 0) {
		what();
	} else {
		node.written.push_back(std::move(what));
	}
}

/// The file that a new fid is for. If it is known already, the fid is not needed.
Node* remember(uint32_t fid, struct stat const& attributes) {
	auto& node = nodes[attributes.st_ino];
	if (attributes.st_ino == root.attributes.st_ino) {
		server->clunk(fid);
		return &root;
	}
	if (node) {
		server->clunk(fid);
	} else {
		node = new Node;
		node->fid = fid;
	}
	node->attributes = attributes;
	++node->lookups;
	return node;
}

fuse_entry_param entryOf(Node& node) {
	fuse_entry_param entry{};
	entry.ino = reinterpret_cast<fuse_ino_t>(&node);
	entry.attr = node.attributes;
	entry.attr_timeout = options.timeout;
	entry.entry_timeout = options.timeout;
	return entry;
}

void confirmEntry(fuse_req_t request, Node* node) {
	if (node->writing == 0) {
		auto const entry = entryOf(*node);
		fuse_reply_entry(request, &entry);
		return;
	}
	onceWritten(*node, [=] {
		server->send(together(getAttr(node->fid)), [=](Responses& responses) {
			readAttributes(responses[0], node->attributes);
			auto const entry = entryOf(*node);
			fuse_reply_entry(request, &entry);
		});
	});
}

Node* replyEntry(fuse_req_t request, uint32_t fid, struct stat const& attributes, bool confirm = true) {
	auto* node = remember(fid, attributes);
	if (confirm) confirmEntry(request, node);
	return node;
}

void dropAhead(Node& node) {
	if (auto const ahead = std::exchange(node.ahead, {})) server->clunk(ahead->fid);
}

void arrive(Block& block, Response&& response);

/// A name was added to or removed from a directory by this client.
void changeNames(Node& directory, std::string_view name, bool exists) {
	if (!directory.names) return;
	if (exists) {
		directory.names->emplace(name);
	} else if (auto const found = directory.names->find(name); found != directory.names->end()) {
		directory.names->erase(found);
	}
}
void learnNames(Node& directory, std::set<std::string, std::less<>> names) {
	directory.names = std::move(names);
	directory.namesUntil = Clock::now() + std::chrono::milliseconds{static_cast<int>(options.timeout * 1000)};
}

void lookup(fuse_req_t request, fuse_ino_t parent, char const* name) {
	std::lock_guard lock{state};
	auto& directory = *nodeOf(parent);
	if (options.knowNames && directory.names) {
		if (Clock::now() > directory.namesUntil) {
			directory.names.reset();
		} else if (directory.names->find(name) == directory.names->end()) {
			fuse_reply_err(request, ENOENT);
			return;
		}
	}
	auto const fid = server->newFid();
	auto requests = together(walk(directory.fid, fid, name), getAttr(fid));
	uint32_t opened = NoFid;
	constexpr uint32_t Size = 64 * 1024;
	if (options.openAhead && directory.habit > 1) {
		--directory.habit;
		opened = server->newFid();
		requests.push_back(walk(directory.fid, opened, name));
		requests.push_back(std::move(Request{LOpen}.add(opened).add(uint32_t{O_RDONLY})));
		requests.push_back(read(opened, 0, Size));
	}
	auto const parentInode = directory.attributes.st_ino;
	server->send(std::move(requests), [=](Responses& responses) {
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
		struct stat attributes;
		int error = responses[0].error();
		if (error) {
			server->forget(fid);
		} else if (!readAttributes(responses[1], attributes)) {
			server->clunk(fid);
			error = EIO;
		}
		if (error) {
			if (ahead) server->clunk(ahead->fid);
			fuse_reply_err(request, error);
			return;
		}
		if (ahead) {
			auto const known = nodes.find(attributes.st_ino);
			if (known != nodes.end() && known->second && known->second->writing > 0) {
				server->clunk(ahead->fid);
				ahead.reset();
			}
		}
		auto* node = replyEntry(request, fid, attributes, false);
		node->parent = parentInode;
		if (ahead) {
			dropAhead(*node);
			ahead->block->changes = node->changes;
			node->ahead = ahead;
		}
		confirmEntry(request, node);
	});
}

void forgetNode(fuse_ino_t inode, uint64_t lookups) {
	std::lock_guard lock{state};
	auto* node = nodeOf(inode);
	if (node == &root) return;
	node->lookups -= std::min(lookups, node->lookups);
	if (node->lookups > 0) return;
	nodes.erase(node->attributes.st_ino);
	dropAhead(*node);
	server->clunk(node->fid);
	delete node;
}
void forget(fuse_req_t request, fuse_ino_t inode, uint64_t lookups) {
	forgetNode(inode, lookups);
	fuse_reply_none(request);
}
void forgetMulti(fuse_req_t request, size_t count, fuse_forget_data* forgets) {
	for (size_t i = 0; i < count; ++i) forgetNode(forgets[i].ino, forgets[i].nlookup);
	fuse_reply_none(request);
}

void getattr(fuse_req_t request, fuse_ino_t inode, fuse_file_info*) {
	std::lock_guard lock{state};
	auto* node = nodeOf(inode);
	onceWritten(*node, [=] {
		server->send(together(getAttr(node->fid)), [=](Responses& responses) {
			if (!readAttributes(responses[0], node->attributes)) {
				fuse_reply_err(request, responses[0].error() ? responses[0].error() : EIO);
				return;
			}
			fuse_reply_attr(request, &node->attributes, options.timeout);
		});
	});
}

void setattr(fuse_req_t request, fuse_ino_t inode, struct stat* wanted, int what, fuse_file_info*) {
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
	auto const change = [=] {
		++node->changes;
		auto setAttr = Request{SetAttr};
		setAttr.add(node->fid).add(valid).add(uint32_t{asked.st_mode & 07777}).add(uint32_t{asked.st_uid})
			.add(uint32_t{asked.st_gid}).add(static_cast<uint64_t>(asked.st_size));
		for (auto const& time : {asked.st_atim, asked.st_mtim}) {
			setAttr.add(static_cast<uint64_t>(time.tv_sec)).add(static_cast<uint64_t>(time.tv_nsec));
		}
		server->send(together(setAttr, getAttr(node->fid)), [=](Responses& responses) {
			if (int const error = responses[0].error()) {
				fuse_reply_err(request, error);
			} else if (!readAttributes(responses[1], node->attributes)) {
				fuse_reply_err(request, EIO);
			} else {
				fuse_reply_attr(request, &node->attributes, options.timeout);
			}
		});
	};
	if (options.ordered) change();
	else onceWritten(*node, change);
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

void replyData(fuse_req_t request, Block const& block, uint64_t offset, size_t size) {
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
void replyBlocks(fuse_req_t request, Blocks const& blocks, uint64_t offset, size_t size) {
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

void readFile(fuse_req_t request, fuse_ino_t, size_t size, off_t at, fuse_file_info* info) {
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

void open(fuse_req_t request, fuse_ino_t inode, fuse_file_info* info) {
	std::lock_guard lock{state};
	auto* node = nodeOf(inode);
	auto const opened = *info;
	bool const isRead = (opened.flags & O_ACCMODE) == O_RDONLY;
	if (auto const parent = nodes.find(node->parent); isRead && parent != nodes.end() && parent->second) {
		parent->second->habit = std::min(parent->second->habit + 2, 8);
	}
	if (node->ahead) {
		auto const ahead = node->ahead;
		if (isRead && node->writing == 0 && ahead->block->changes == node->changes && Clock::now() < ahead->until) {
			node->ahead.reset();
			auto reply = opened;
			reply.fh = reinterpret_cast<uint64_t>(new OpenFile{node, ahead->fid, false, 0, true, {ahead->block}});
			reply.keep_cache = true;  // The attributes are as new as this, and the kernel has compared them
			fuse_reply_open(request, &reply);
			return;
		}
		dropAhead(*node);
	}
	onceWritten(*node, [=] {
		auto* file = new OpenFile{node, server->newFid(), false, 0, true, {}};
		auto requests = together(walk(node->fid, file->fid),
				std::move(Request{LOpen}.add(file->fid).add(uint32_t(opened.flags & (O_ACCMODE | O_DIRECT)))),
				getAttr(file->fid));
		// What the file most likely is going to be read for. The size is from the lookup just before.
		auto const size = static_cast<uint64_t>(node->attributes.st_size);
		std::shared_ptr<Block> first;
		if (options.prefetch && (opened.flags & O_ACCMODE) == O_RDONLY && size > 0 && size <= BlockSize) {
			requests.push_back(read(file->fid, 0, BlockSize));
			first = newBlock(*file, 0, BlockSize);
		}
		server->send(std::move(requests), [=](Responses& responses) {
			int error = responses[0].error();
			if (error) {
				server->forget(file->fid);
			} else if ((error = responses[1].error()) != 0) {
				server->clunk(file->fid);
			}
			if (error) {
				delete file;
				fuse_reply_err(request, error);
				return;
			}
			auto const before = node->attributes;
			readAttributes(responses[2], node->attributes);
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
			fuse_reply_open(request, &reply);
		});
	});
}

// ---- Writing --------------------------------------------------------------------------------------------------------

void create(fuse_req_t request, fuse_ino_t parent, char const* name, mode_t mode, fuse_file_info* info) {
	auto const opened = *info;
	std::lock_guard lock{state};
	auto const parentFid = nodeOf(parent)->fid;
	auto const fid = server->newFid();
	auto const nodeFid = server->newFid();
	changeNames(*nodeOf(parent), name, true);  // Even if it fails: then somebody else may have created it
	server->send(together(walk(parentFid, fid),
			std::move(Request{LCreate}.add(fid).add(name).add(uint32_t(opened.flags & (O_ACCMODE | O_EXCL | O_TRUNC)))
					.add(uint32_t{mode & 07777}).add(uint32_t{getgid()})),
			walk(parentFid, nodeFid, name), getAttr(nodeFid)), [=](Responses& responses) {
		int error = responses[0].error();
		struct stat attributes;
		if (error) {
			server->forget(fid);
		} else if ((error = responses[1].error()) != 0) {
			server->clunk(fid);
		} else if (responses[2].error() || !readAttributes(responses[3], attributes)) {
			server->clunk(fid);
			error = EIO;
		}
		if (error) {
			responses[2].error() ? server->forget(nodeFid) : server->clunk(nodeFid);
			fuse_reply_err(request, error);
			return;
		}
		auto* node = remember(nodeFid, attributes);
		auto const entry = entryOf(*node);
		auto reply = opened;
		reply.fh = reinterpret_cast<uint64_t>(new OpenFile{node, fid, false, 0, true, {}});
		fuse_reply_create(request, &entry, &reply);
	});
}

/// The program goes on while the server writes, up to a limit. Errors are reported when it closes the file or syncs.
void writeFile(fuse_req_t request, fuse_ino_t inode, char const* data, size_t size, off_t offset, fuse_file_info* info) {
	std::lock_guard lock{state};
	auto* node = nodeOf(inode);
	auto& file = *reinterpret_cast<OpenFile*>(info->fh);
	file.hasWritten = true;
	++node->changes;
	++node->writing;
	bool const goesOn = options.writeBehind;
	if (goesOn && node->writing <= MaxWritesBehind) {
		fuse_reply_write(request, size);
	} else if (goesOn) {
		node->held.emplace_back(request, size);
	}
	server->send(together(std::move(Request{Write}.add(file.fid).add(static_cast<uint64_t>(offset))
			.add(static_cast<uint32_t>(size)).addData(data, size))), [=](Responses& responses) {
		int const error = responses[0].error();
		auto const count = error ? 0 : responses[0].get<uint32_t>();
		if (goesOn) {
			if (error || count != size) node->error = error ? error : EIO;
		} else if (error) {
			fuse_reply_err(request, error);
		} else {
			fuse_reply_write(request, count);
		}
		--node->writing;
		if (!node->held.empty()) {
			// As soon as any write is done, not this one: by then all are done, and the network has nothing to do
			auto const [next, length] = node->held.front();
			node->held.pop_front();
			fuse_reply_write(next, length);
		}
		if (node->writing == 0) {
			for (auto& what : std::exchange(node->written, {})) what();
		}
	});
}

void sync(fuse_req_t request, OpenFile& file, bool onDisk) {
	std::lock_guard lock{state};
	auto* node = file.node;
	auto const finish = [=] { fuse_reply_err(request, std::exchange(node->error, 0)); };
	if (!onDisk) {
		onceWritten(*node, finish);
		return;
	}
	auto const fid = file.fid;
	if (options.ordered) {
		server->send(together(std::move(Request{FSync}.add(fid).add(uint32_t{0}))), [=](Responses& responses) {
			if (int const error = responses[0].error()) node->error = error;
			onceWritten(*node, finish);
		});
		return;
	}
	onceWritten(*node, [=] {
		server->send(together(std::move(Request{FSync}.add(fid).add(uint32_t{0}))), [=](Responses& responses) {
			if (int const error = responses[0].error()) node->error = error;
			finish();
		});
	});
}
void fsync(fuse_req_t request, fuse_ino_t, int, fuse_file_info* info) {
	sync(request, *reinterpret_cast<OpenFile*>(info->fh), true);
}
void flush(fuse_req_t request, fuse_ino_t, fuse_file_info* info) {
	auto& file = *reinterpret_cast<OpenFile*>(info->fh);
	if (!file.hasWritten) {
		fuse_reply_err(request, 0);
		return;
	}
	sync(request, file, options.syncOnClose);
}
void release(fuse_req_t request, fuse_ino_t, fuse_file_info* info) {
	auto* file = reinterpret_cast<OpenFile*>(info->fh);
	fuse_reply_err(request, 0);
	std::lock_guard lock{state};
	onceWritten(*file->node, [=] {
		server->clunk(file->fid);
		delete file;
	});
}

// ---- Directories ----------------------------------------------------------------------------------------------------

void replyDone(fuse_req_t request, std::vector<Request> requests, std::function<void()> onSuccess) {
	server->send(std::move(requests), [=](Responses& responses) {
		int const error = responses[0].error();
		if (!error) onSuccess();
		fuse_reply_err(request, error);
	});
}

void mkdir(fuse_req_t request, fuse_ino_t parent, char const* name, mode_t mode) {
	std::lock_guard lock{state};
	auto const parentFid = nodeOf(parent)->fid;
	auto const fid = server->newFid();
	changeNames(*nodeOf(parent), name, true);
	server->send(together(
			std::move(Request{MkDir}.add(parentFid).add(name).add(uint32_t{mode & 07777}).add(uint32_t{getgid()})),
			walk(parentFid, fid, name), getAttr(fid)), [=](Responses& responses) {
		struct stat attributes;
		int const error = responses[0].error();
		if (responses[1].error()) {
			server->forget(fid);
			fuse_reply_err(request, error ? error : EIO);
		} else if (error || !readAttributes(responses[2], attributes)) {
			server->clunk(fid);
			fuse_reply_err(request, error ? error : EIO);
		} else {
			learnNames(*replyEntry(request, fid, attributes), {});
		}
	});
}
void removeName(fuse_req_t request, fuse_ino_t parent, char const* name, uint32_t flags) {
	auto* directory = nodeOf(parent);
	replyDone(request, together(std::move(Request{UnlinkAt}.add(directory->fid).add(name).add(flags))),
			[directory, name = std::string{name}] { changeNames(*directory, name, false); });
}
void unlink(fuse_req_t request, fuse_ino_t parent, char const* name) { removeName(request, parent, name, 0); }
void rmdir(fuse_req_t request, fuse_ino_t parent, char const* name) { removeName(request, parent, name, 0x200); }
void rename(fuse_req_t request, fuse_ino_t parent, char const* name, fuse_ino_t newParent, char const* newName,
			unsigned int flags) {
	if (flags) {
		fuse_reply_err(request, EINVAL);
		return;
	}
	auto* from = nodeOf(parent);
	auto* to = nodeOf(newParent);
	std::lock_guard lock{state};
	changeNames(*to, newName, true);
	replyDone(request, together(std::move(Request{RenameAt}.add(from->fid).add(name).add(to->fid).add(newName))),
			[from, name = std::string{name}] { changeNames(*from, name, false); });
}

void finishDirectory(OpenDirectory* directory) {
	if (directory->pending > 0) return;
	if (directory->isComplete && !directory->error && !directory->isLearned) {
		directory->isLearned = true;
		std::set<std::string, std::less<>> names;
		for (auto const& entry : directory->entries) names.insert(entry.name);
		learnNames(*directory->node, std::move(names));
	}
	for (auto& what : std::exchange(directory->waiting, {})) what();
	if (directory->isReleased) {
		for (auto const& entry : directory->entries) if (entry.fid != NoFid) server->clunk(entry.fid);
		server->clunk(directory->fid);
		delete directory;
	}
}

/// Take a part of the listing, and ask for the attributes of all its entries and for the next part at once.
void takeListing(OpenDirectory* directory, Response& response) {
	auto const size = response.get<uint32_t>();
	Response unused;
	if (size == 0) {
		directory->isComplete = true;
		return;
	}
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
		if (entry.name != "." && entry.name != "..") {
			entry.fid = server->newFid();
			requests.push_back(walk(directory->node->fid, entry.fid, entry.name));
			requests.push_back(getAttr(entry.fid));
		}
		directory->entries.push_back(std::move(entry));
	}
	size_t const last = directory->entries.size();

	// The next part is likely to be empty. It is needed to know that, but nothing has to wait for it to be sent.
	++directory->pending;
	server->send(together(std::move(Request{ReadDir}.add(directory->fid).add(next).add(MessageSize / 16))),
			[=](Responses& responses) {
		--directory->pending;
		responses[0].error() ? void(directory->error = EIO) : takeListing(directory, responses[0]);
		finishDirectory(directory);
	});
	if (requests.empty()) return;
	++directory->pending;
	server->send(std::move(requests), [=](Responses& responses) {
		--directory->pending;
		size_t at = 0;
		for (size_t i = first; i < last; ++i) {
			auto& entry = directory->entries[i];
			if (entry.fid == NoFid) continue;
			bool const isThere = !responses[at].error();
			if (!isThere || !readAttributes(responses[at + 1], entry.attributes)) {
				isThere ? server->clunk(entry.fid) : server->forget(entry.fid);  // Removed meanwhile
				entry.fid = NoFid;
				entry.error = ENOENT;
			}
			at += 2;
		}
		finishDirectory(directory);
	});
}

void opendir(fuse_req_t request, fuse_ino_t inode, fuse_file_info* info) {
	auto const opened = *info;
	auto* directory = new OpenDirectory;
	directory->node = nodeOf(inode);
	directory->fid = server->newFid();
	server->send(together(walk(directory->node->fid, directory->fid),
			std::move(Request{LOpen}.add(directory->fid).add(uint32_t{O_RDONLY | O_DIRECTORY})),
			std::move(Request{ReadDir}.add(directory->fid).add(uint64_t{0}).add(MessageSize / 16))),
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
		auto reply = opened;
		reply.fh = reinterpret_cast<uint64_t>(directory);
		fuse_reply_open(request, &reply);
	});
}

void list(fuse_req_t request, size_t size, off_t offset, fuse_file_info* info, bool withAttributes) {
	std::lock_guard lock{state};
	auto* directory = reinterpret_cast<OpenDirectory*>(info->fh);
	auto const reply = [=] {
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
					? fuse_add_direntry_plus(request, to, size - used, entry.name.c_str(), &known, next)
					: fuse_add_direntry(request, to, size - used, entry.name.c_str(), &known.attr, next);
			};
			if (fuse_add_direntry_plus(request, nullptr, 0, entry.name.c_str(), &known, next) > size - used) break;
			if (withAttributes && entry.fid != NoFid) {
				known = entryOf(*remember(entry.fid, entry.attributes));
				entry.fid = NoFid;
			}
			used += add();
		}
		fuse_reply_buf(request, data.data(), used);
	};
	if (directory->pending == 0) {
		reply();
	} else {
		directory->waiting.push_back(reply);
	}
}
void readdir(fuse_req_t request, fuse_ino_t, size_t size, off_t offset, fuse_file_info* info) {
	list(request, size, offset, info, false);
}
void readdirplus(fuse_req_t request, fuse_ino_t, size_t size, off_t offset, fuse_file_info* info) {
	list(request, size, offset, info, true);
}
void releasedir(fuse_req_t request, fuse_ino_t, fuse_file_info* info) {
	auto* directory = reinterpret_cast<OpenDirectory*>(info->fh);
	fuse_reply_err(request, 0);
	std::lock_guard lock{state};
	directory->isReleased = true;
	finishDirectory(directory);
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

/// Propose a version, and tell what the server answers. Empty if there is no answer that can be used.
std::string negotiate(char const* version) {
	std::string answer;
	server->send(together(std::move(Request{Version}.add(MessageSize).add(version))), [&](Responses& responses) {
		if (!responses[0].error() && responses[0].get<uint32_t>() >= WriteSize + 24) {
			answer = responses[0].bytes(responses[0].get<uint16_t>());
		}
	});
	return server->receiveOne() ? answer : std::string{};
}

/// Agree on the version and attach the root. The only place that waits for the server.
bool attach(char const* user, char const* tree) {
	bool isAccepted = false;
	options.ordered = options.ordered && negotiate("9P2000.L+ordered") == "9P2000.L+ordered";
	if (!options.ordered) {
		// The server may do things in another order: ask one thing at a time
		options.batch = false;
		if (negotiate("9P2000.L") != "9P2000.L") return false;
	}
	fprintf(stderr, "fuse9p: the server %s\n", options.ordered ? "keeps requests in order" : "promises no order: slower");
	root.fid = server->newFid();
	server->send(together(std::move(Request{Attach}.add(root.fid).add(NoFid).add(user).add(tree).add(NoFid))),
			[&](Responses& responses) { isAccepted = !responses[0].error(); });
	if (!server->receiveOne() || !isAccepted) return false;
	server->send(together(getAttr(root.fid)),
			[&](Responses& responses) { isAccepted = readAttributes(responses[0], root.attributes); });
	return server->receiveOne() && isAccepted;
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
	fprintf(stderr, "fuse9p: %s\n", what);
	return 1;
}

}  // namespace

int main(int argc, char** argv) {
	tls_settings tls{};
	char const* user = nullptr;
	char const* port = "5640";
	std::string fuseOptions = "fsname=fuse9p,max_read=1048576";
	std::vector<char const*> places;
	for (int i = 1; i < argc; ++i) {
		std::string_view const all = argv[i];
		auto const equals = all.find('=');
		auto const name = all.substr(0, equals);
		char const* const value = equals == all.npos ? "" : argv[i] + equals + 1;
		if (name == "--cert") tls.certificate = value;
		else if (name == "--key") tls.key = value;
		else if (name == "--ca") tls.authorities = value;
		else if (name == "--user") user = value;
		else if (name == "--port") port = value;
		else if (name == "--allow-other") fuseOptions += ",allow_other";
		else if (name == "--no-batch") options.batch = false;
		else if (name == "--no-prefetch") options.prefetch = false;
		else if (name == "--no-write-behind") options.writeBehind = false;
		else if (name == "--sync-on-close") options.syncOnClose = true;
		else if (name == "--no-known-names") options.knowNames = false;
		else if (name == "--no-open-ahead") options.openAhead = false;
		else if (name == "--no-server-checks") options.serverChecks = false;
		else if (name == "--no-ordered") options.ordered = false;
		else if (name == "--spin") options.spin = static_cast<unsigned>(atoi(value));
		else if (name == "--window") options.window = static_cast<unsigned>(atoi(value));
		else if (name == "--debug") fuseOptions += ",debug";
		else if (name == "--timeout") options.timeout = atof(value);
		else if (all.substr(0, 2) == "--") return fail("unknown option, see README.md");
		else places.push_back(argv[i]);
	}
	if (!options.serverChecks) fuseOptions += ",default_permissions";
	error e{};
	remote from{};
	if (places.size() != 2 || !tls.certificate || !tls.key) {
		return fail("usage: fuse9p --cert=FILE --key=FILE [--ca=FILE ...] host:/tree directory");
	}
	if (remote_parse(places[0], &from, &e) != 0) return fail(e.text);
	char certified[256];
	if (!user) {
		if (tls_user_of(tls.certificate, certified, sizeof(certified), &e) != 0) return fail(e.text);
		user = certified;
	}
	tls.server_name = from.host;

	signal(SIGPIPE, SIG_IGN);
	int const fd = net_connect(from.host, port, &e);
	if (fd < 0) return fail(e.text);
	SSL* const ssl = tls_connect(fd, &tls, &e);
	if (!ssl || net_ready(fd, &e) != 0) return fail(e.text);
	SSL_set_mode(ssl, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
	SSL_clear_mode(ssl, SSL_MODE_AUTO_RETRY);
	SSL_set_read_ahead(ssl, 1);
	SSL_set_default_read_buffer_len(ssl, 256 * 1024);
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
	server = new Connection{ssl, fd};
	if (!attach(user, from.path)) return fail("the server refuses the user or the tree");
	nodes[root.attributes.st_ino] = &root;

	fuse_lowlevel_ops operations{};
	operations.init = init;
	operations.lookup = lookup;
	operations.forget = forget;
	operations.forget_multi = forgetMulti;
	operations.getattr = getattr;
	operations.setattr = setattr;
	operations.open = open;
	operations.read = readFile;
	operations.write = writeFile;
	operations.flush = flush;
	operations.fsync = fsync;
	operations.release = release;
	operations.create = create;
	operations.mkdir = mkdir;
	operations.unlink = unlink;
	operations.rmdir = rmdir;
	operations.rename = rename;
	operations.opendir = opendir;
	operations.readdir = readdir;
	operations.readdirplus = readdirplus;
	operations.releasedir = releasedir;

	char dash[] = "-o";
	char* arguments[] = {argv[0], dash, fuseOptions.data(), nullptr};
	fuse_args fuseArguments{3, arguments, 0};
	session = fuse_session_new(&fuseArguments, &operations, sizeof(operations), nullptr);
	if (!session || fuse_session_mount(session, places[1]) != 0) return fail("can not mount");
	fuse_daemonize(getenv("FUSE9P_FOREGROUND") != nullptr);
	std::thread receiver{[] {
		server->receive();
		fuse_session_exit(session);
	}};
	receiver.detach();
	int const result = serve();
	fuse_session_unmount(session);
	_exit(result ? 1 : 0);
}
