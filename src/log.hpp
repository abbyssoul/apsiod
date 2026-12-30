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
 *	@brief		The log of the daemon and of the library, written to stderr without ever waiting for the reader.
 ******************************************************************************/
#pragma once
#ifndef APSIOD_LOG_HPP
#define APSIOD_LOG_HPP

#include <apsio/log.hpp>
#include <logq/log.hpp>


namespace apsiod {

/// The log of the daemon, which takes the lines of the library too. @see logq::Log
class Log final : public apsio::LogSink, public logq::Log {
public:
	explicit Log(apsio::LogLevel level = apsio::LogLevel::Info);

	/// Drop all lines that matter less than this.
	void setLevel(apsio::LogLevel level) noexcept;

	/// Log a line of the library.
	void write(apsio::LogLevel level, Solace::StringView text) noexcept override;
};

}  // End of namespace apsiod
#endif  // APSIOD_LOG_HPP
