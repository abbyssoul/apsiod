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
 * apsiod unit tests: signals
 *	@file		test/test_signals.cpp
 ******************************************************************************/
#include "signals.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <thread>

#include <pthread.h>

using namespace apsiod;
using namespace std::chrono_literals;


namespace {

using Limit = Solace::Optional<std::chrono::nanoseconds>;

/// In a thread of its own, so that signals are blocked for nobody else.
template <typename Function>
void
onOtherThread(Function&& function) {
	auto thread = std::thread{function};
	thread.join();
}

}  // anonymous namespace


TEST(TestSignals, areToldOnce) {
	onOtherThread([]() {
		auto const signals = Signals{};
		pthread_kill(pthread_self(), SIGHUP);  // It waits until somebody asks
		auto const signal = signals.wait(Limit{5s});
		ASSERT_TRUE(signal);
		EXPECT_EQ(SIGHUP, *signal);
		EXPECT_FALSE(signals.wait(Limit{0s}));
	});
}


TEST(TestSignals, areWaitedForWithoutLimit) {
	onOtherThread([]() {
		auto const signals = Signals{};
		auto const self	   = pthread_self();
		auto	   sender  = std::thread{[self]() {
			std::this_thread::sleep_for(20ms);
			pthread_kill(self, SIGTERM);
		}};
		auto const signal = signals.wait(Limit{});
		sender.join();
		ASSERT_TRUE(signal);
		EXPECT_EQ(SIGTERM, *signal);
	});
}


TEST(TestSignals, areWaitedForNoLongerThanTheLimit) {
	onOtherThread([]() {
		auto const signals = Signals{};
		auto const start   = std::chrono::steady_clock::now();
		EXPECT_FALSE(signals.wait(Limit{-1s}));  // It is over already
		EXPECT_FALSE(signals.wait(Limit{20ms}));
		auto const passed = std::chrono::steady_clock::now() - start;
		EXPECT_LE(20ms, passed);
		EXPECT_GT(5s, passed);
	});
}


TEST(TestSignals, ofBrokenPipesNeverEndTheProcess) {
	onOtherThread([]() {
		auto const signals = Signals{};
		blockAllSignals();
		pthread_kill(pthread_self(), SIGPIPE);

		sigset_t none;
		sigemptyset(&none);
		pthread_sigmask(SIG_SETMASK, &none, nullptr);  // Would deliver it now
		EXPECT_FALSE(signals.wait(Limit{0s}));
	});
}
