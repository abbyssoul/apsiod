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
#include "signals.hpp"

#include <algorithm>
#include <csignal>
#include <ctime>

#include <pthread.h>

using namespace Solace;
using namespace apsiod;


void
apsiod::blockAllSignals() noexcept {
	sigset_t all;
	sigfillset(&all);
	pthread_sigmask(SIG_BLOCK, &all, nullptr);
}


Signals::Signals() noexcept {
	sigemptyset(&_signals);
	for (auto const signal : {SIGTERM, SIGINT, SIGHUP}) {
		sigaddset(&_signals, signal);
	}
	pthread_sigmask(SIG_BLOCK, &_signals, nullptr);

	// Clients can vanish at any time. To block the signal is not enough: it waits, and ends the daemon if anything
	// unblocks it later, as sanitizers do when a thread ends.
	std::signal(SIGPIPE, SIG_IGN);
}


Optional<int>
Signals::wait(Optional<std::chrono::nanoseconds> limit) const noexcept {
	auto time = timespec{};
	if (limit) {
		auto const left	   = std::max(*limit, std::chrono::nanoseconds{0});
		auto const seconds = std::chrono::floor<std::chrono::seconds>(left);
		time.tv_sec		   = seconds.count();
		time.tv_nsec	   = (left - seconds).count();
	}
	auto const signal = ::sigtimedwait(&_signals, nullptr, limit ? &time : nullptr);

	return signal > 0 ? Optional<int>{signal} : none;
}
