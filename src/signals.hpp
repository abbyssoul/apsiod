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
 * apsiod: signals
 *	@file		signals.hpp
 ******************************************************************************/
#pragma once
#ifndef APSIOD_SIGNALS_HPP
#define APSIOD_SIGNALS_HPP

#include <solace/optional.hpp>

#include <chrono>

#include <signal.h>


namespace apsiod {

/// Keep all signals from the calling thread.
void blockAllSignals() noexcept;


/**
 * The signals that tell the daemon what to do: SIGTERM and SIGINT to stop, and SIGHUP to read the certificates again.
 * They wait until somebody asks for them. For that, no thread may take them: this blocks them for the one that makes
 * it, and for those that it starts later. So make it before any other thread. From then on, the whole process ignores
 * SIGPIPE.
 */
class Signals {
public:
	Signals() noexcept;

	/**
	 * Wait for a signal.
	 * @param limit Longest time to wait, or none for no limit.
	 * @return Its number, or none if there was none in time. That can also happen earlier.
	 */
	Solace::Optional<int> wait(Solace::Optional<std::chrono::nanoseconds> limit) const noexcept;

private:
	sigset_t _signals;
};

}  // End of namespace apsiod
#endif  // APSIOD_SIGNALS_HPP
