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
 * apsiod: numbers about the server at work
 *	@file		metrics.hpp
 *	@brief		Counts what the library reports. Another thread can read it at any time.
 ******************************************************************************/
#pragma once
#ifndef APSIOD_METRICS_HPP
#define APSIOD_METRICS_HPP

#include <apsio/metrics.hpp>
#include <metriq/metrics.hpp>

#include <solace/types.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>


namespace apsiod {

using metriq::Counter;
using metriq::Histogram;
using metriq::Peak;


/**
 * Counts for one server. All memory is taken at the start, and nothing here can wait or fail. The functions that change
 * numbers are for the thread of the server only.
 */
class Metrics final : public apsio::MetricsSink {
public:
	using Clock = std::chrono::steady_clock;

	/// All 9P dialects together have fewer types of requests.
	static constexpr std::size_t MaxTypes = 64;

	/// Requests of one type.
	struct Type {
		Solace::byte code{};
		Counter		 succeeded{};
		Counter		 failed{};
		Histogram	 duration{};
		Histogram	 onDisk{};  //!< Time on a thread for files
	};

	/// Something that waits for its turn.
	struct Queue {
		Counter length{};
		Peak	peak{};
	};

	Metrics(Solace::uint16 fileThreads, Solace::uint16 sendThreads) noexcept
		: _fileThreads{fileThreads}
		, _sendThreads{sendThreads} {}

	Metrics(Metrics const&)				= delete;
	Metrics& operator= (Metrics const&) = delete;

	// apsio::MetricsSink interface
	void onRequest(apsio::RequestReport const& report) noexcept override;
	void onHandshake(std::chrono::nanoseconds duration) noexcept override { handshakes.add(duration); }
	void onClient(apsio::ClientEvent event) noexcept override { clients[static_cast<std::size_t>(event)].add(1); }

	/// Take over how busy the server is.
	void update(apsio::ServerStats const& stats) noexcept;

	/// Types of requests that there were so far.
	std::size_t typeCount() const noexcept { return _typeCount.load(std::memory_order_acquire); }
	Type const& type(std::size_t index) const noexcept { return _types[index]; }

	Solace::uint16 fileThreads() const noexcept { return _fileThreads; }
	Solace::uint16 sendThreads() const noexcept { return _sendThreads; }

	std::array<Counter, apsio::ClientEventCount> clients{};
	Counter										 bytesRead{};
	Counter										 bytesWritten{};
	Histogram									 handshakes{};
	Histogram									 receiving{};  //!< Of requests that did not arrive at once
	Histogram									 waitForThread{};
	Histogram									 waitForMemory{};  //!< Of requests that had to wait
	Histogram									 sending{};

	Counter sessions{};
	Counter busyFileThreads{};
	Counter busySendThreads{};
	Queue	fileQueue{};
	Queue	sendQueue{};
	Queue	memoryQueue{};
	Queue	turnQueue{};
	Counter memoryUsed{};
	Counter memoryLimit{};

private:
	/// @return Where to count a request, or nullptr if there are too many types.
	Type* find(Solace::byte code) noexcept;

	std::array<Type, MaxTypes>	  _types{};
	std::array<Solace::byte, 256> _placeOf{};  //!< Index of a type plus one, or 0
	std::atomic<std::size_t>	  _typeCount{0};
	Solace::uint16				  _fileThreads;
	Solace::uint16				  _sendThreads;
};

}  // End of namespace apsiod
#endif  // APSIOD_METRICS_HPP
