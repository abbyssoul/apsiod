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
 * @file: test/test_metrics.cpp
 *******************************************************************************/
#include "metrics.hpp"  // Class being tested

#include <gtest/gtest.h>

#include <numeric>

using namespace Solace;
using namespace apsiod;
using namespace std::chrono_literals;


namespace {

/// Index of the bucket that a duration is counted in
size_t
bucketOf(std::chrono::nanoseconds duration) {
	auto histogram = Histogram{};
	histogram.add(duration);
	for (size_t i = 0; i < histogram.buckets().size(); ++i) {
		if (histogram.buckets()[i].get() == 1) {
			return i;
		}
	}

	return histogram.buckets().size();
}

}  // anonymous namespace


TEST(TestMetrics, boundsBelongToTheirBucket) {
	EXPECT_EQ(0U, bucketOf(0ns));
	EXPECT_EQ(0U, bucketOf(-5us));
	EXPECT_EQ(0U, bucketOf(10us));
	EXPECT_EQ(1U, bucketOf(10us + 1ns));
	EXPECT_EQ(1U, bucketOf(25us));
	EXPECT_EQ(6U, bucketOf(1ms));
	EXPECT_EQ(17U, bucketOf(10s));
	EXPECT_EQ(18U, bucketOf(10s + 1ns));
	EXPECT_EQ(19U, bucketOf(60s));
	EXPECT_EQ(20U, bucketOf(60s + 1ns));
	EXPECT_EQ(20U, bucketOf(24h * 365));
}


TEST(TestMetrics, histogramHasTheSum) {
	auto histogram = Histogram{};
	histogram.add(3ms);
	histogram.add(4s);
	histogram.add(-1s);
	EXPECT_EQ(4003ms, histogram.sum());
}


TEST(TestMetrics, requestsAreCountedByType) {
	auto metrics = Metrics{2, 0};
	EXPECT_EQ(0U, metrics.typeCount());

	metrics.onRequest({.type = 116, .bytesRead = 100, .total = 1ms, .sending = 1us});
	metrics.onRequest({.type		 = 118,
					   .usedThread	 = true,
					   .bytesWritten = 7,
					   .receiving	 = 9s,
					   .total		 = 5ms,
					   .queued		 = 1ms,
					   .worked		 = 2ms});
	metrics.onRequest({.type = 116, .isError = true, .total = 1ms, .memoryWait = 3ms});

	ASSERT_EQ(2U, metrics.typeCount());
	EXPECT_EQ(116, metrics.type(0).code);
	EXPECT_EQ(1U, metrics.type(0).succeeded.get());
	EXPECT_EQ(1U, metrics.type(0).failed.get());
	EXPECT_EQ(2ms, metrics.type(0).duration.sum());
	EXPECT_EQ(0ms, metrics.type(0).onDisk.sum());
	EXPECT_EQ(118, metrics.type(1).code);
	EXPECT_EQ(2ms, metrics.type(1).onDisk.sum());
	EXPECT_EQ(1ms, metrics.waitForThread.sum());
	EXPECT_EQ(3ms, metrics.waitForMemory.sum());
	EXPECT_EQ(9s, metrics.receiving.sum());
	EXPECT_EQ(0U, metrics.receiving.buckets()[0].get());  // Only one did not arrive at once
	EXPECT_EQ(100U, metrics.bytesRead.get());
	EXPECT_EQ(7U, metrics.bytesWritten.get());
}


TEST(TestMetrics, typesAreLimited) {
	auto metrics = Metrics{0, 0};
	for (auto type = 0; type < 256; ++type) {
		metrics.onRequest({.type = static_cast<byte>(type)});
	}
	metrics.onRequest({.type = 0});

	ASSERT_EQ(Metrics::MaxTypes, metrics.typeCount());
	EXPECT_EQ(2U, metrics.type(0).succeeded.get());
	for (size_t i = 0; i < metrics.typeCount(); ++i) {
		EXPECT_EQ(i, metrics.type(i).code);
	}
}


TEST(TestMetrics, whatThreadsWorkOnDoesNotWait) {
	auto metrics = Metrics{2, 4};
	metrics.update({.sessions	   = 9,
					.fileWork	   = {.now = 5, .peak = 7},
					.sendWork	   = {.now = 3, .peak = 4},
					.waitForMemory = {.now = 1, .peak = 2}});
	EXPECT_EQ(9U, metrics.sessions.get());
	EXPECT_EQ(2U, metrics.busyFileThreads.get());
	EXPECT_EQ(3U, metrics.fileQueue.length.get());
	EXPECT_EQ(3U, metrics.busySendThreads.get());
	EXPECT_EQ(0U, metrics.sendQueue.length.get());
	EXPECT_EQ(1U, metrics.memoryQueue.length.get());

	// The peak lasts until it was read
	metrics.update({});
	EXPECT_EQ(0U, metrics.fileQueue.length.get());
	EXPECT_EQ(5U, metrics.fileQueue.peak.take());
	EXPECT_EQ(0U, metrics.fileQueue.peak.take());
	EXPECT_EQ(0U, metrics.sendQueue.peak.take());
	EXPECT_EQ(2U, metrics.memoryQueue.peak.take());
}
