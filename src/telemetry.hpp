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
 * apsiod: sends metrics to a collector
 *	@file		telemetry.hpp
 *	@brief		Metrics as OTLP, the protocol of OpenTelemetry, in JSON over HTTP.
 ******************************************************************************/
#pragma once
#ifndef APSIOD_TELEMETRY_HPP
#define APSIOD_TELEMETRY_HPP

#include "config.hpp"
#include "log.hpp"
#include "metrics.hpp"

#include <apsio/server.hpp>

#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <string_view>
#include <thread>


namespace apsiod {

/// What tells this daemon from others.
struct Identity {
	std::string host;
	std::string user;	   //!< The account that runs it
	std::string endpoint;  //!< What it listens on
	std::string version;
};


/// Numbers that are not in Metrics.
struct Extras {
	Solace::uint64						  lostLogLines{0};
	std::chrono::nanoseconds			  stalledFor{0};  //!< Since when the server's thread does not get to anything
	std::chrono::system_clock::time_point startedAt{};
	std::chrono::system_clock::time_point now{};
};


/**
 * Write all metrics as a request of OTLP. Counters are those since the start.
 * @param metrics Its peaks begin anew.
 */
std::string toOtlp(Metrics& metrics, Identity const& identity, Extras const& extras);


/**
 * Sends the metrics of a server at regular intervals, from a thread of its own. If the collector is slow or gone,
 * nobody waits for it: it gets the numbers next time, as they are totals. The server's thread is only asked for a sign
 * of life each second, which also tells how long others have to wait for it.
 */
class Telemetry {
public:
	using Clock = std::chrono::steady_clock;

	/// Time for the collector to take a request and answer it.
	static constexpr std::chrono::seconds RequestTime{5};

	/// The same at the end, when the last numbers are sent.
	static constexpr std::chrono::seconds ClosingTime{1};

	/// How often to look after the server's thread.
	static constexpr std::chrono::seconds ProbeInterval{1};

	/**
	 * Begin to send.
	 * @param server Has to outlive this.
	 * @param update Called by the thread of the server each second, for what has to be asked for there.
	 * @throws std::system_error If there can not be a thread.
	 */
	Telemetry(Collector const& collector, Identity identity, Metrics& metrics, Log& log, apsio::Server& server,
			  std::function<void()> update);

	/// Send the last numbers. This takes no longer than ClosingTime. The server must not run any more.
	~Telemetry();

	Telemetry(Telemetry const&)				= delete;
	Telemetry& operator= (Telemetry const&) = delete;

private:
	/// What the server's thread does as a sign of life.
	struct Answer final : public apsio::Task {
		explicit Answer(Telemetry& telemetry) noexcept
			: owner{telemetry} {}

		void run() noexcept override { owner.answer(); }

		Telemetry& owner;
	};

	void run() noexcept;

	/// Ask the server's thread for a sign of life, unless it still owes one.
	void probe() noexcept;

	void answer() noexcept;

	void send() noexcept;

	/// Send a request to the collector. @return What is wrong, or an empty text.
	std::string post(std::string_view body);

	/// Wait until the socket is ready. @return False if there is no time left.
	bool waitFor(int descriptor, short event, Clock::time_point& giveUpAt) const noexcept;  // NOLINT(runtime/int)

	Collector			  _collector;
	Identity			  _identity;
	Metrics&			  _metrics;
	Log&				  _log;
	apsio::Server&		  _server;
	std::function<void()> _update;

	std::chrono::system_clock::time_point _startedAt{std::chrono::system_clock::now()};
	std::atomic<Clock::rep>				  _askedAt{0};  //!< When a sign of life was asked for, or 0 if there was one
	Answer								  _answer{*this};
	bool								  _isFailing{false};
	int									  _stopEvent;  //!< An eventfd: it can be read once this has to stop
	std::thread							  _thread;
};

}  // End of namespace apsiod
#endif  // APSIOD_TELEMETRY_HPP
