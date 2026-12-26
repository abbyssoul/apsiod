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
 * apsiod: log
 *	@file		log.hpp
 *	@brief		Lines for an administrator, written to stderr by a thread of its own.
 ******************************************************************************/
#pragma once
#ifndef APSIOD_LOG_HPP
#define APSIOD_LOG_HPP

#include <apsio/log.hpp>

#include <spdlog/logger.h>

#include <chrono>
#include <cstddef>
#include <memory>
#include <utility>  // std::forward


namespace spdlog::details {
class thread_pool;
}  // namespace spdlog::details


namespace apsiod {

/**
 * The log of the daemon and of the library. Whoever logs never waits for the reader: a thread writes the lines, and new
 * ones are dropped while the queue is full. A line tells afterwards how many are missing. Otherwise, a full disk or a
 * journal that hangs would stop the server for all clients.
 *
 * It writes to stderr: for journald if that reads it, which gets the priority of each line, and else with the time.
 */
class Log final : public apsio::LogSink {
public:
	/// Lines that can wait to be written. They take about 0.4 MiB, from the start.
	static constexpr std::size_t QueueSize = 1024;

	/// Time to write what is left at the end. After that, it is dropped.
	static constexpr std::chrono::seconds ClosingTime{2};

	explicit Log(apsio::LogLevel level = apsio::LogLevel::Info);

	/// Write what is left. This takes no longer than ClosingTime, unless stderr is a file on a disk that hangs.
	~Log() override;

	Log(Log const&)				= delete;
	Log& operator= (Log const&) = delete;

	/// Drop all lines that matter less than this.
	void setLevel(apsio::LogLevel level) noexcept;

	/// Number of lines that were dropped, as the log was not read in time. Any thread can ask.
	std::size_t lostLines() const noexcept;

	/// Log a line of the library.
	void write(apsio::LogLevel level, Solace::StringView text) noexcept override;

	template <typename... Args>
	void error(spdlog::format_string_t<Args...> format, Args&&... args) {
		_logger->error(format, std::forward<Args>(args)...);
	}

	template <typename... Args>
	void warning(spdlog::format_string_t<Args...> format, Args&&... args) {
		_logger->warn(format, std::forward<Args>(args)...);
	}

	template <typename... Args>
	void info(spdlog::format_string_t<Args...> format, Args&&... args) {
		_logger->info(format, std::forward<Args>(args)...);
	}

private:
	class Output;

	std::shared_ptr<spdlog::details::thread_pool> _thread;
	std::shared_ptr<Output>						  _output;
	std::shared_ptr<spdlog::logger>				  _logger;
};

}  // End of namespace apsiod
#endif  // APSIOD_LOG_HPP
