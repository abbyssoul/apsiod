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
 * apsiod unit tests: threads for the server
 *	@file		test/test_threadPool.cpp
 ******************************************************************************/
#include "threadPool.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

using namespace apsiod;


namespace {

struct Note final : public apsio::Task {
	Note(std::vector<int>& list, int name) noexcept
		: notes{list}
		, number{name} {}

	void run() noexcept override { notes.push_back(number); }

	std::vector<int>& notes;
	int				  number;
};

/// Ends only when as many run at the same time as it is told.
struct Meeting {
	struct Guest final : public apsio::Task {
		explicit Guest(Meeting& place) noexcept
			: meeting{place} {}

		void run() noexcept override {
			auto lock = std::unique_lock{meeting.mutex};
			meeting.missing -= 1;
			meeting.hasCome.notify_all();
			meeting.hasCome.wait(lock, [this]() { return meeting.missing == 0; });
		}

		Meeting& meeting;
	};

	std::mutex				mutex{};
	std::condition_variable hasCome{};
	int						missing{0};
};

struct Count final : public apsio::Task {
	explicit Count(std::atomic<int>& total) noexcept
		: count{total} {}

	void run() noexcept override { count += 1; }

	std::atomic<int>& count;
};

}  // anonymous namespace


TEST(TestThreadPool, tasksAreDoneInOrderBeforeItEnds) {
	auto notes	  = std::vector<int>{};
	auto expected = std::vector<int>{};
	auto tasks	  = std::deque<Note>{};
	{
		auto pool = ThreadPool{1};
		for (int i = 0; i < 1000; ++i) {
			expected.push_back(i);
			pool.execute(tasks.emplace_back(notes, i));
		}
	}
	EXPECT_EQ(expected, notes);
}


TEST(TestThreadPool, threadsWorkAtTheSameTime) {
	auto meeting	= Meeting{};
	meeting.missing = 4;
	auto guests		= std::deque<Meeting::Guest>{};
	{
		auto pool = ThreadPool{4};
		for (int i = 0; i < 4; ++i) {
			pool.execute(guests.emplace_back(meeting));
		}
	}
	EXPECT_EQ(0, meeting.missing);
}


TEST(TestThreadPool, anyThreadCanGiveItTasks) {
	auto count = std::atomic<int>{0};
	auto tasks = std::vector<std::deque<Count>>(4);
	{
		auto pool	= ThreadPool{3};
		auto givers = std::vector<std::thread>{};
		for (auto& mine : tasks) {
			givers.emplace_back([&]() {
				for (int i = 0; i < 1000; ++i) {
					pool.execute(mine.emplace_back(count));
				}
			});
		}
		for (auto& giver : givers) {
			giver.join();
		}
	}
	EXPECT_EQ(4000, count);
}


TEST(TestThreadPool, canEndWithoutTasks) {
	auto const idle	 = ThreadPool{2};
	auto const empty = ThreadPool{0};
}
