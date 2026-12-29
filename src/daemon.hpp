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
#include "signals.hpp"
#include "telemetry.hpp"
#include "threadPool.hpp"

#include <apsio/server.hpp>

#include <kasofs/vfs.hpp>
#include <solace/memoryManager.hpp>

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <semaphore>
#include <string>


namespace apsiod {

/**
 * A server for the files of the user that runs it. Nobody else is let in, whatever their certificate says: every file
 * is accessed as that user, so anyone else would get the user's rights.
 *
 * Or a gateway: it verifies the certificates of all users, and passes each connection to the daemon of its user.
 *
 * What goes wrong is logged, along with the error that is returned.
 *
 * The thread that calls run is that of the server, and does nothing else. Another one waits for signals, and for the time
 * to look at the memory. Whatever it wants of the server, it has the first one do.
 */
class Daemon final {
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

	~Daemon();

	Daemon(Daemon const&)			  = delete;
	Daemon& operator= (Daemon const&) = delete;

	/// Serve until SIGTERM or SIGINT. SIGHUP reads the certificates again.
	/// @param signals Made before the log, and so before any thread.
	void run(Signals const& signals);

private:
	apsio::Result<void> makeServer();
	apsio::Result<void> share(Share const& share);
	apsio::Result<void> listen(Config const& config, Solace::DialString const& endpoint,
							   Solace::Optional<int> inheritedSocket = Solace::none);
	apsio::Result<void> listenOnSystemdSocket(Config const& config);
	void				closeLater(int descriptor) noexcept;

	/// Wait for signals, and look after the memory of the system, until the server has to stop.
	void control(Signals const& signals) noexcept;

	/// Have the server's thread do something, and wait for that. It can take long if that thread has much to do.
	template <typename Function>
	void onServer(Function&& function) noexcept;

	/// Read the certificates again.
	void reload() noexcept;

	/// Look how much memory the system has left, and close clients if it is too little. On the server's thread.
	/// @return How long to wait before the next time. None if the system does not tell.
	Solace::Optional<std::chrono::milliseconds> guardMemory() noexcept;

	/// Give memory that was freed back to the system, on a thread for files if there are any.
	void returnMemory() noexcept;

	/// What a thread does for returnMemory.
	struct Trimming final : public apsio::Task {
		explicit Trimming(HeapTrimmer& heap) noexcept
			: trimmer{heap} {}

		void run() noexcept override { trimmer.run(); }

		HeapTrimmer& trimmer;
	};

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
	std::atomic<bool>				_hasFileThreads{false};  //!< Files are closed until the end, so also without threads
	HeapTrimmer						_trimmer;
	Trimming						_trimming{_trimmer};
	kasofs::Vfs						_vfs;
	std::optional<ThreadPool>		_fileThreads;  //!< They wait for disks
	std::optional<ThreadPool>		_sendThreads;  //!< They send and encrypt what is large
	std::unique_ptr<apsio::Server>	_server;
	std::optional<Telemetry>		_telemetry;

	SystemMemory							_systemMemory;
	MemoryGuard								_guard;
	bool									_isShortOfMemory{false};
	size_t									_closedClients{0};  //!< Since that was logged
	std::chrono::steady_clock::time_point	_loggedClosedAt{};

	std::binary_semaphore	_isDone{0};	 //!< What onServer asked for
};

}  // End of namespace apsiod
#endif  // APSIOD_DAEMON_HPP
