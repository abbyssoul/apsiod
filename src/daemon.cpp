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
#include "daemon.hpp"
#include "serviceManager.hpp"

#include <kasofs/extras/hostDriver.hpp>

#include <solace/output_utils.hpp>
#include <solace/posixErrorDomain.hpp>

#include <asio/ip/host_name.hpp>
#include <asio/bind_allocator.hpp>
#include <asio/post.hpp>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <exception>
#include <new>  // std::bad_alloc
#include <span>
#include <sstream>
#include <utility>  // std::exchange

#include <pwd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

using namespace Solace;
using namespace apsiod;


namespace {

/// Fids of one client. A client that caches keeps one for each file that it has seen.
constexpr uint32 MaxFids = 64 * 1024;

constexpr char VersionText[] = APSIOD_VERSION;


std::string
toString(StringView view) {
	return std::string{view.data(), view.size()};
}

/// Text of an error or an endpoint, for the log.
template <typename T>
std::string
describe(T const& value) {
	auto text = std::ostringstream{};
	text << value;
	return text.str();
}

/// Allow as many open files as an administrator permits: each file that a client uses takes one or two.
void
allowManyFiles() noexcept {
	rlimit limit;
	if (getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_cur < limit.rlim_max) {
		limit.rlim_cur = limit.rlim_max;
		setrlimit(RLIMIT_NOFILE, &limit);
	}
}

/// Whoever can read the key can pretend to be this server.
apsio::Result<void>
checkKeyFile(std::string const& path, Log& log) {
	struct stat status;
	if (::stat(path.c_str(), &status) != 0) {
		auto const error = errno;
		log.error("Can not use the key '{}': {}", path, std::generic_category().message(error));
		return makeSystemError(error, "tls-key");
	}
	if (status.st_mode & S_IRWXO) {
		log.error("The key '{}' is accessible to everybody: use chmod to protect it", path);
		return makeError(GenericError::PERM, "tls-key");
	}

	return Ok();
}

/// Remove the socket of a daemon that was killed. One that somebody listens on, or another kind of file, stays.
void
removeStaleSocket(StringView path) noexcept {
	sockaddr_un address{};
	struct stat status;
	if (path.size() >= sizeof(address.sun_path)) {
		return;
	}
	address.sun_family = AF_UNIX;
	std::ranges::copy(path, address.sun_path);
	if (lstat(address.sun_path, &status) != 0 || !S_ISSOCK(status.st_mode)) {
		return;
	}

	auto const fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0) {
		return;
	}
	if (::connect(fd, reinterpret_cast<sockaddr const*>(&address), sizeof(address)) != 0 && errno == ECONNREFUSED) {
		::unlink(address.sun_path);
	}
	::close(fd);
}

/**
 * Lets the user in that runs the daemon, if the process at the other end of a Unix socket can vouch for that: it is one
 * of the user, or of root, who could become that user anyway and mounts for others, or it is the gateway.
 */
class LocalPeers final : public apsio::Auth::Strategy {
public:
	/// @param gatewayUid Account of a gateway to trust, if any.
	LocalPeers(bool acceptsUsers, Optional<uint32> gatewayUid) noexcept
		: _acceptsUsers{acceptsUsers}
		, _gatewayUid{mv(gatewayUid)} {}

	apsio::Result<kasofs::User> authenticate(apsio::Auth::Claim const& claim) override {
		if (_acceptsUsers) {
			if (auto user = _users.authenticate(claim)) {
				return user;
			}
		}

		auto const& peer = claim.peer.user;
		if (!_gatewayUid || !peer || (*peer).uid != *_gatewayUid || (claim.uid && *claim.uid != geteuid())) {
			return makeError(GenericError::ACCES, "auth");
		}

		// The rule for this strategy has checked the name
		return Ok(kasofs::User{geteuid(), getegid()});
	}

private:
	apsio::Auth::PeerCredentials _users{apsio::Auth::PeerCredentials::Root::Anyone};
	bool						 _acceptsUsers;
	Optional<uint32>			 _gatewayUid;
};


/// Find the account of the gateway, if the configuration has one.
apsio::Result<Optional<uint32>>
findGateway(Config const& config, Log& log) {
	if (!config.acceptsGateway) {
		return Ok(Optional<uint32>{});
	}

	auto const		  name	  = toString(config.gatewayUser);
	auto const* const account = getpwnam(name.c_str());	 // NOLINT(runtime/threadsafe_fn): no other thread does this
	if (!account) {
		log.error("The gateway user '{}' has no account here", name);
		return makeError(GenericError::PERM, "gateway-user");
	}

	return Ok(Optional<uint32>{account->pw_uid});
}


/// The only rule: the user who runs the daemon is let in, if the endpoint's mechanism confirms who it is.
apsio::Result<apsio::Auth::Policy>
makePolicy(Config const& config, std::string const& userName, bool isLocal, Optional<uint32> gatewayUid) {
	auto strategy = std::unique_ptr<apsio::Auth::Strategy>{};
	if (isLocal) {
		strategy = std::make_unique<LocalPeers>(config.acceptsLocalUsers, mv(gatewayUid));
	} else {
		strategy = std::make_unique<apsio::Auth::CertificateUsers>();
	}

	auto rules = makeArrayOf<apsio::Auth::Policy::ACL>(
		apsio::Auth::Policy::ACL{{StringView{userName.data(), userName.size()}, "*"}, mv(strategy)});
	if (!rules) {
		return rules.moveError();
	}

	return Ok(apsio::Auth::Policy{rules.moveResult()});
}

apsio::TlsConfig
toTlsConfig(Config const& config) {
	auto const& files = config.tls;

	return apsio::TlsConfig{
		.certificateChainFile = toString(files.certificate),
		.privateKeyFile		  = toString(files.key),
		.userAuthoritiesFile  = toString(files.userAuthorities),
		.userDomain			  = toString(files.userDomain),
		.revocationListFile	  = toString(files.revoked),
		.pinnedKeysFile		  = toString(files.pinnedKeys),
		.usesKernel			  = !config.usesKernelTls || *config.usesKernelTls,
	};
}

/// Threads that the server gets. A gateway has nothing to do for them, and a check serves nobody.
uint16
countThreads(Config const& config, Daemon::Mode mode, Optional<uint16> const& wanted, uint16 byDefault) {
	if (config.isGateway() || mode == Daemon::Mode::Check) {
		return 0;
	}

	return wanted ? *wanted : byDefault;
}

/// Gives out memory that is reserved for one handler at a time, so that to wait for a timer does not need any.
template <typename T>
struct ReservedFor {
	using value_type = T;

	explicit ReservedFor(std::span<std::byte> memory) noexcept
		: storage{memory} {}
	template <typename U>
	ReservedFor(ReservedFor<U> const& other) noexcept  // NOLINT(runtime/explicit): allocators have to convert
		: storage{other.storage} {}

	T* allocate(size_t count) {
		if (count * sizeof(T) > storage.size()) {
			throw std::bad_alloc{};
		}
		return reinterpret_cast<T*>(storage.data());
	}
	void deallocate(T*, size_t) noexcept {}

	template <typename U>
	bool operator== (ReservedFor<U> const& other) const noexcept { return storage.data() == other.storage.data(); }

	std::span<std::byte> storage;
};

uint64
reserveOf(Config const& config, uint64 total) noexcept {
	return config.reserveMiB ? uint64{*config.reserveMiB} * 1024 * 1024 : MemoryGuard::defaultReserve(total);
}

/// Start threads. @return Where they take their work from, or nothing if there are none.
asio::any_io_executor
start(std::optional<asio::thread_pool>& threads, uint16 count) {
	return count > 0 ? asio::any_io_executor{threads.emplace(count).get_executor()} : asio::any_io_executor{};
}

}  // anonymous namespace


Daemon::Daemon(PassKey, Config const& config, Log& log, User user, Optional<uint32> gatewayUid, Mode mode)
	: _log{log}
	, _user{mv(user)}
	, _gatewayUid{mv(gatewayUid)}
	, _keyFile{toString(config.tls.key)}
	, _isGateway{config.isGateway()}
	, _collector{mode == Mode::Serve ? config.telemetry : none}
	, _endpoint{config.endpoints.empty() ? "systemd" : describe(config.endpoints[0])}
	, _metrics{_collector
				   ? std::make_unique<Metrics>(
						 countThreads(config, mode, config.fileThreads, Config::DefaultFileThreads),
						 countThreads(config, mode, config.sendThreads, 0))
				   : nullptr}
	, _memory{MemoryManager::size_type{config.memoryMiB} * 1024 * 1024}
	, _iocontext{1}
	, _vfs{kasofs::User{0, 0}, kasofs::FilePermissions{0555}}  // Nobody attaches as root, so nobody can change it
	, _server{_iocontext, _vfs, _memory,
			  apsio::Workers{
				  start(_fileThreads, countThreads(config, mode, config.fileThreads, Config::DefaultFileThreads)),
				  start(_sendThreads, countThreads(config, mode, config.sendThreads, 0))},
			  &log, _metrics.get()}
	, _guard{reserveOf(config, _systemMemory.total())}
	, _guardTimer{_iocontext}
	, _stopSignals{_iocontext}
	, _reloadSignals{_iocontext} {
	_hasFileThreads.store(_fileThreads.has_value(), std::memory_order_release);
}


Daemon::~Daemon() {
	terminate();
	_hasFileThreads.store(false, std::memory_order_release);
}


/// Close a file on a thread that may wait for the disk.
void
Daemon::closeLater(int descriptor) noexcept {
	struct Closing {
		explicit Closing(int fd) noexcept
			: descriptor{fd}
		{}
		Closing(Closing&& other) noexcept
			: descriptor{std::exchange(other.descriptor, -1)}
		{}
		~Closing() {
			if (descriptor >= 0) {
				::close(descriptor);
			}
		}

		void operator()() noexcept {}

		int descriptor;
	};

	auto closing = Closing{descriptor};  // It is closed when this is destroyed, wherever that is
	if (!_hasFileThreads.load(std::memory_order_acquire)) {
		return;
	}

	try {
		asio::post(*_fileThreads, mv(closing));
	} catch (std::exception const&) {  // No memory: it is closed here
	}
}


apsio::Result<std::unique_ptr<Daemon>>
Daemon::make(Config const& config, Log& log, Mode mode) {
	if (geteuid() == 0) {
		log.error("Run it as the user whose files it serves, not as root");
		return makeError(GenericError::PERM, "user");
	}

	auto const* const account = getpwuid(geteuid());  // NOLINT(runtime/threadsafe_fn): there are no threads yet
	if (!account) {
		log.error("User {} has no account here", geteuid());
		return makeError(GenericError::PERM, "user");
	}

	auto gateway = findGateway(config, log);
	if (!gateway) {
		return gateway.moveError();
	}

	allowManyFiles();
	auto daemon = std::make_unique<Daemon>(PassKey{}, config, log, User{account->pw_name, account->pw_dir},
										   gateway.moveResult(), mode);
	for (auto const& share : config.shares) {
		if (auto shared = daemon->share(share); !shared) {
			return shared.moveError();
		}
	}

	for (auto endpoint : config.endpoints) {
		if (mode == Mode::Check) {
			if (endpoint.protocol != apsio::kProtocolTLS) {
				continue;
			}
			// The real address may be in use, by the daemon that is to be restarted
			endpoint.address = StringLiteral{"127.0.0.1"};
			endpoint.service = StringLiteral{"0"};
		}
		if (auto listening = daemon->listen(config, endpoint); !listening) {
			return listening.moveError();
		}
	}

	if (config.usesSystemdSocket && mode == Mode::Serve) {
		if (auto listening = daemon->listenOnSystemdSocket(config); !listening) {
			return listening.moveError();
		}
	}

	return Ok(mv(daemon));
}


apsio::Result<void>
Daemon::share(Share const& share) {
	auto directory = toString(share.directory);
	if (directory.front() == '~') {
		directory.replace(0, 1, _user.home);
	}

	auto shared =
		kasofs::HostFS::make(StringView{directory.data(), directory.size()},
							 [this](int file) noexcept { closeLater(file); })
			.then([this](std::unique_ptr<kasofs::HostFS>&& driver) { return _vfs.registerFilesystem(mv(driver)); })
			.then([&](kasofs::VfsId id) { return _vfs.mount(_vfs.rootId(), share.name, id); })
			.then([](kasofs::INode::Id) {});
	if (!shared) {
		_log.error("Can not share '{}': {}", directory, describe(shared.getError()));
	}

	return shared;
}


apsio::Result<void>
Daemon::listenOnSystemdSocket(Config const& config) {
	auto const count = countInheritedSockets();
	if (count != 1) {
		_log.error("systemd has to pass one socket, not {}: start the socket unit, not the service", count);
		return makeError(GenericError::INVAL, "listen");
	}

	return listen(config, DialString{kProtocolUnix, "systemd", {}}, FirstInheritedSocket);
}


apsio::Result<void>
Daemon::listen(Config const& config, DialString const& endpoint, Optional<int> inheritedSocket) {
	auto const isLocal = endpoint.protocol == kProtocolUnix;
	auto	   policy  = makePolicy(config, _user.name, isLocal, _gatewayUid);
	if (!policy) {
		return policy.moveError();
	}

	apsio::Server::Config settings{};
	settings.authPolicy		= policy.moveResult();
	settings.maxConnections = config.maxClients;
	settings.maxFids		= MaxFids;
	settings.logsMessages	= config.logLevel == apsio::LogLevel::Debug;
	settings.forwardTo		= toString(config.forwardTo);
	if (isLocal) {
		settings.gatewayUid = _gatewayUid;
	}
	if (inheritedSocket) {
		settings.inheritedSocket = mv(inheritedSocket);
	} else if (isLocal) {
		removeStaleSocket(endpoint.address);
	} else {
		if (auto checked = checkKeyFile(_keyFile, _log); !checked) {
			return checked;
		}
		settings.tls = toTlsConfig(config);
	}

	auto listener = _server.listen(endpoint, mv(settings), *this);
	if (!listener) {
		_log.error("Can not listen on '{}': {}", describe(endpoint), describe(listener.getError()));
		return listener.moveError();
	}
	_listeners.emplace_back(listener.moveResult());

	return Ok();
}


void
Daemon::run() {
	_stopSignals.add(SIGTERM);
	_stopSignals.add(SIGINT);
	_stopSignals.async_wait([this](asio::error_code const& ec, int) {
		if (!ec) {
			_log.info("Stopping");
			notifyServiceManager("STOPPING=1");
			terminate();
		}
	});
	_reloadSignals.add(SIGHUP);
	waitForReload();

	if (_isGateway) {
		_log.info("Passing connections to the daemons of users");
	} else {
		_log.info("Serving the files of '{}'", _user.name);
	}
	if (_collector) {
		_telemetry.emplace(*_collector, Identity{asio::ip::host_name(), _user.name, _endpoint, VersionText},
						   *_metrics, _log, _iocontext, [this]() noexcept { _metrics->update(_server.takeStats()); });
		_log.info("Sending metrics to {}", (*_collector).name());
	}
	if (_guard.reserve() > 0) {
		if (!_systemMemory.available()) {
			_log.warning("Can not see how much memory is left. If it runs out, this can be ended with all clients");
		}
		guardMemory();
	}
	notifyServiceManager("READY=1");
	_iocontext.run();

	if (_telemetry) {  // It sends the numbers once more
		_metrics->update(_server.takeStats());
		_telemetry.reset();
	}
}


void
Daemon::guardMemory() noexcept {
	auto const available = _systemMemory.available();
	if (!available) {
		return;
	}

	auto const decision = _guard.decide(*available, _sessions.size());
	auto const leftMiB	= *available / (1024 * 1024);
	if (decision.refusesClients != _isShortOfMemory) {
		_isShortOfMemory = decision.refusesClients;
		_server.refuseClients(_isShortOfMemory);
		if (_isShortOfMemory) {
			_log.warning("The system has only {} MiB of memory left: no more clients than {} for now", leftMiB,
						 _sessions.size());
		} else {
			_log.info("The system has {} MiB of memory left: accepting clients again", leftMiB);
		}
	}

	if (decision.clientsToClose > 0 && !_listeners.empty()) {
		auto const ofEach = (decision.clientsToClose + _listeners.size() - 1) / _listeners.size();
		for (auto const& listener : _listeners) {
			_closedClients += listener->shedClients(ofEach);
		}
	}
	if (_isShortOfMemory) {
		returnMemory();
	}

	auto const now = std::chrono::steady_clock::now();
	if (_closedClients > 0 && now - _loggedClosedAt >= std::chrono::seconds{1}) {
		_log.warning("Closed the connections of {} clients to get memory back. {} MiB were left, {} clients are",
					 std::exchange(_closedClients, 0), leftMiB, _sessions.size());
		_loggedClosedAt = now;
	}

	guardMemoryAfter(decision.nextLook);
}


void
Daemon::returnMemory() noexcept {
	if (!_trimmer.begin(HeapTrimmer::Clock::now())) {
		return;
	}
	if (!_fileThreads) {
		_trimmer.run();
		return;
	}

	try {  // Only one waits at a time, and Asio is done with the storage before it calls the handler
		asio::post(*_fileThreads, asio::bind_allocator(ReservedFor<std::byte>{_trimmerStorage},
													   [this]() noexcept { _trimmer.run(); }));
	} catch (std::exception const&) {  // Try again next time
		_trimmer.cancel();
	}
}


void
Daemon::guardMemoryAfter(std::chrono::milliseconds delay) noexcept {
	auto const look = [this](auto const&... error) {
		if ((!error && ...) && !_listeners.empty()) {
			guardMemory();
		}
	};
	auto const allocator = ReservedFor<std::byte>{_guardStorage};
	try {
		_guardTimer.expires_after(delay);
		_guardTimer.async_wait(asio::bind_allocator(allocator, look));
	} catch (std::exception const&) {  // Asio has no memory for one more timer: do not wait, but let others go first
		asio::post(_iocontext, asio::bind_allocator(allocator, look));
	}
}


void
Daemon::waitForReload() {
	_reloadSignals.async_wait([this](asio::error_code const& ec, int) {
		if (!ec) {
			reload();
			waitForReload();
		}
	});
}


void
Daemon::reload() {
	auto isReloaded = _keyFile.empty() || checkKeyFile(_keyFile, _log);
	if (isReloaded) {
		for (auto const& listener : _listeners) {
			if (!listener->reloadCredentials()) {
				isReloaded = false;
			}
		}
	}

	if (isReloaded) {
		_log.info("Certificates were read again. Other settings need a restart");
	} else {
		_log.error("Certificates were NOT read again: the old ones stay in use");
	}
}


void
Daemon::terminate() {
	asio::error_code ignored;
	_stopSignals.cancel(ignored);
	_reloadSignals.cancel(ignored);
	_guardTimer.cancel();

	for (auto const& listener : _listeners) {
		listener->terminate();
	}
	_listeners.clear();

	auto const sessions = mv(_sessions);  // Sessions that end are removed from the list
	_sessions.clear();
	for (auto const& session : sessions) {
		session->terminate();
	}
}


void
Daemon::onSessionAccepted(DialString, std::shared_ptr<apsio::Session> session) {
	_sessions.insert(mv(session));  // The library logs who it is
}


void
Daemon::onSessionTerminated(std::shared_ptr<apsio::Session> session) {
	_sessions.erase(session);
	_log.info("Client disconnected. Clients now: {}", _sessions.size());
}


void
Daemon::onError(DialString endpoint, apsio::Error error) {
	try {
		_log.error("Error on '{}': {}", describe(endpoint), describe(error));
	} catch (std::exception const&) {  // It may be about that there is no memory
		_log.error("Error on an endpoint, and no memory to describe it");
	}
}
