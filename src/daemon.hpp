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
/*******************************************************************************
 * apsiod: the server
 *	@file		daemon.hpp
 *	@brief		Serves directories of this host as a configuration says.
 ******************************************************************************/
#pragma once
#ifndef APSIOD_DAEMON_HPP
#define APSIOD_DAEMON_HPP

#include "config.hpp"
#include "log.hpp"
#include "memoryGuard.hpp"
#include "metrics.hpp"
#include "telemetry.hpp"

#include <apsio/server.hpp>

#include <kasofs/vfs.hpp>
#include <solace/memoryManager.hpp>

#include <asio/io_context.hpp>
#include <asio/signal_set.hpp>
#include <asio/steady_timer.hpp>
#include <asio/thread_pool.hpp>

#include <atomic>
#include <array>
#include <chrono>
#include <cstddef>  // std::byte
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>


namespace apsiod {

/**
 * A server for the files of the user that runs it. Nobody else is let in, whatever their certificate says: every file
 * is accessed as that user, so anyone else would get the user's rights.
 *
 * Or a gateway: it verifies the certificates of all users, and passes each connection to the daemon of its user.
 *
 * What goes wrong is logged, along with the error that is returned.
 */
class Daemon final : private apsio::Observer {
private:
	struct PassKey {
		explicit PassKey() = default;
	};

	/// The account that runs the daemon.
	struct User {
		std::string name;
		std::string home;
	};

public:
	enum class Mode {
		Serve,
		Check  //!< Find mistakes only: no client can connect
	};

	/// Get everything ready: open the directories, read the certificates, and listen.
	/// @param log Has to outlive the daemon.
	static apsio::Result<std::unique_ptr<Daemon>> make(Config const& config, Log& log, Mode mode = Mode::Serve);

	Daemon(PassKey, Config const& config, Log& log, User user, Solace::Optional<Solace::uint32> gatewayUid, Mode mode);

	~Daemon() override;

	Daemon(Daemon const&)			  = delete;
	Daemon& operator= (Daemon const&) = delete;

	/// Serve until SIGTERM or SIGINT. SIGHUP reads the certificates again.
	void run();

private:
	apsio::Result<void> share(Share const& share);
	apsio::Result<void> listen(Config const& config, Solace::DialString const& endpoint,
							   Solace::Optional<int> inheritedSocket = Solace::none);
	apsio::Result<void> listenOnSystemdSocket(Config const& config);
	void				reload();
	void				waitForReload();
	void				terminate();
	void				closeLater(int descriptor) noexcept;

	/// Look how much memory the system has left, close clients if it is too little, and look again later.
	void guardMemory() noexcept;
	void guardMemoryAfter(std::chrono::milliseconds delay) noexcept;

	/// Give memory that was freed back to the system, on a thread for files if there are any.
	void returnMemory() noexcept;

	// apsio::Observer interface
	void onSessionAccepted(Solace::DialString endpoint, std::shared_ptr<apsio::Session> session) override;
	void onSessionTerminated(std::shared_ptr<apsio::Session> session) override;
	void onError(Solace::DialString endpoint, apsio::Error error) override;

	Log&							 _log;
	User							 _user;
	Solace::Optional<Solace::uint32> _gatewayUid;
	std::string						 _keyFile;  //!< Private key, or empty
	bool							 _isGateway;
	Solace::Optional<Collector>		 _collector;
	std::string						 _endpoint;	 //!< The first one, which tells this daemon from others
	std::unique_ptr<Metrics>		 _metrics;  //!< Or nullptr, if nobody wants them

	// The order matters: the server is destroyed before what it uses, and the threads before what they work on
	Solace::MemoryManager			_memory;
	asio::io_context				_iocontext;
	std::atomic<bool>				_hasFileThreads{false};  //!< Files are closed until the end, so also without threads
	HeapTrimmer						_trimmer;
	alignas(std::max_align_t) std::array<std::byte, 256> _trimmerStorage{};	 //!< For its work on a thread
	kasofs::Vfs						_vfs;
	std::optional<asio::thread_pool> _fileThreads;  //!< They wait for disks
	std::optional<asio::thread_pool> _sendThreads;  //!< They send and encrypt what is large
	apsio::Server					_server;
	std::optional<Telemetry>		_telemetry;

	SystemMemory								 _systemMemory;
	MemoryGuard									 _guard;
	asio::steady_timer							 _guardTimer;
	alignas(std::max_align_t) std::array<std::byte, 256> _guardStorage{};  //!< For its handler
	bool										 _isShortOfMemory{false};
	size_t										 _closedClients{0};	 //!< Since that was logged
	std::chrono::steady_clock::time_point		 _loggedClosedAt{};

	asio::signal_set				_stopSignals;
	asio::signal_set				_reloadSignals;

	std::vector<std::shared_ptr<apsio::Server::ConnectionListener>> _listeners;
	std::unordered_set<std::shared_ptr<apsio::Session>>				_sessions;
};

}  // End of namespace apsiod
#endif  // APSIOD_DAEMON_HPP
