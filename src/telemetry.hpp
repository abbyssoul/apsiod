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
 *	@brief		Which metrics there are. How they are sent is the work of libmetriq.
 ******************************************************************************/
#pragma once
#ifndef APSIOD_TELEMETRY_HPP
#define APSIOD_TELEMETRY_HPP

#include "config.hpp"
#include "log.hpp"
#include "metrics.hpp"

#include <apsio/server.hpp>
#include <metriq/exporter.hpp>
#include <metriq/otlp.hpp>

#include <functional>
#include <string>
#include <thread>


namespace apsiod {

/// What tells this daemon from others.
struct Identity {
	std::string host;
	std::string user;	   //!< The account that runs it
	std::string endpoint;  //!< What it listens on
	std::string version;
};


/// Attributes that all metrics have.
metriq::Resource resourceOf(Identity const& identity);


/**
 * Write all metrics but those about the loop, which the exporter adds. Counters are those since the start.
 * @param metrics Its peaks begin anew.
 */
void writeMetrics(metriq::Writer& out, Metrics& metrics, Solace::uint64 lostLogLines);


/**
 * Sends the metrics of a server at regular intervals, from a thread of its own. See metriq::Exporter: nobody waits for
 * the collector, and the server's thread is only asked for a sign of life each second.
 */
class Telemetry {
public:
	/**
	 * Begin to send.
	 * @param server Has to outlive this.
	 * @param update Called by the thread of the server each second, for what has to be asked for there.
	 * @throws std::system_error If there can not be a thread.
	 */
	Telemetry(Collector const& collector, Identity const& identity, Metrics& metrics, Log& log,
			  apsio::Server& server, std::function<void()> update);

	/// Send the last numbers, for metriq::Exporter::ClosingTime, or twice that if it is sending already. The server must
	/// not run any more.
	~Telemetry();

	Telemetry(Telemetry const&)				= delete;
	Telemetry& operator= (Telemetry const&) = delete;

private:
	/// What the server's thread does as a sign of life.
	struct Answer final : public apsio::Task {
		explicit Answer(metriq::Exporter& exporter) noexcept
			: owner{exporter} {}

		void run() noexcept override { owner.answer(); }

		metriq::Exporter& owner;
	};

	metriq::Exporter _exporter;
	Answer			 _answer{_exporter};
	std::thread		 _thread;
};

}  // End of namespace apsiod
#endif  // APSIOD_TELEMETRY_HPP
