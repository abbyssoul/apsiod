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
#include "log.hpp"

using namespace apsiod;


namespace {

logq::Level
toLogq(apsio::LogLevel level) noexcept {
	switch (level) {
	case apsio::LogLevel::Failure: return logq::Level::Failure;
	case apsio::LogLevel::Warning: return logq::Level::Warning;
	case apsio::LogLevel::Info: return logq::Level::Info;
	case apsio::LogLevel::Debug: break;
	}

	return logq::Level::Debug;
}

}  // anonymous namespace


Log::Log(apsio::LogLevel level)
	: logq::Log{{.level = toLogq(level)}} {}


void
Log::setLevel(apsio::LogLevel level) noexcept {
	logq::Log::setLevel(toLogq(level));
}


void
Log::write(apsio::LogLevel level, Solace::StringView text) noexcept {
	logq::Log::write(toLogq(level), {text.data(), text.size()});
}
