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
 * apsiod Unit Test Suite
 * @file: test/test_telemetry.cpp
 *
 * test/integration has tests with a collector, which check that this is valid JSON.
 *******************************************************************************/
#include "telemetry.hpp"  // Class being tested

#include <gtest/gtest.h>

#include <algorithm>
#include <string>

using namespace apsiod;
using namespace std::chrono_literals;


namespace {

bool
contains(std::string const& text, std::string_view part) {
	return text.find(part) != std::string::npos;
}

std::string
write(Metrics& metrics, Identity const& identity = {"host", "alice", "unix:/run/x", "1.2.3"}) {
	auto const start = std::chrono::system_clock::time_point{100s};
	return toOtlp(metrics, identity, {.lostLogLines = 3, .stalledFor = 1500ms, .startedAt = start, .now = start + 1ns});
}

}  // anonymous namespace


TEST(TestTelemetry, tellsWhoItIs) {
	auto	   metrics = Metrics{0, 0};
	auto const text	   = write(metrics);
	EXPECT_TRUE(contains(text, R"({"key":"service.version","value":{"stringValue":"1.2.3"}})"));
	EXPECT_TRUE(contains(text, R"({"key":"service.instance.id","value":{"stringValue":"host/alice/unix:/run/x"}})"));
}


TEST(TestTelemetry, namesCanNotBreakTheText) {
	auto	   metrics = Metrics{0, 0};
	auto const text	   = write(metrics, {"a\"b", "c\\d", "e\nf\xc3\xa9", ""});
	EXPECT_TRUE(contains(text, R"("a\"b/c\\d/e?f??")"));
}


TEST(TestTelemetry, numbersHaveTheirForm) {
	auto metrics = Metrics{2, 1};
	metrics.onRequest({.type = 24, .total = 20us});
	metrics.onRequest({.type = 24, .isError = true, .total = 30s});

	auto const text = write(metrics);
	EXPECT_TRUE(contains(text, R"({"attributes":[{"key":"type","value":{"stringValue":"getattr"}},)"
							   R"({"key":"result","value":{"stringValue":"error"}}],)"
							   R"("startTimeUnixNano":"100000000000","timeUnixNano":"100000000001","asInt":"1"})"));
	EXPECT_TRUE(contains(text, R"("count":"2","sum":30.00002,"bucketCounts":["0","1","0",)"));
	EXPECT_TRUE(contains(text, R"("explicitBounds":[1e-05,2.5e-05,5e-05,1e-04,)"));
	EXPECT_TRUE(contains(text, R"("asInt":"3")"));  // Lost lines
	EXPECT_TRUE(contains(text, R"("asDouble":1.5})"));
	EXPECT_FALSE(contains(text, "disk.duration"));  // Nothing was done on a thread

	metrics.onRequest({.type = 116, .usedThread = true, .total = 5us, .worked = 1us});
	EXPECT_TRUE(contains(write(metrics), R"("name":"apsiod.disk.duration")"));
}


TEST(TestTelemetry, withoutRequestsThereAreNoEmptyMetrics) {
	auto	   metrics = Metrics{0, 0};
	auto const text	   = write(metrics);
	EXPECT_FALSE(contains(text, R"("dataPoints":[])"));
	EXPECT_FALSE(contains(text, "apsiod.requests"));
	EXPECT_EQ(std::ranges::count(text, '{'), std::ranges::count(text, '}'));
	EXPECT_EQ(std::ranges::count(text, '['), std::ranges::count(text, ']'));
}
