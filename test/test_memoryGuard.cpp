/*
 *  Copyright (C) 2026 Ivan Ryabov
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
#include "memoryGuard.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <unistd.h>

// Clang tells of sanitizers in another way than GCC
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define APSIOD_HAS_OTHER_HEAP
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define APSIOD_HAS_OTHER_HEAP
#endif
#endif

using namespace apsiod;

namespace {

constexpr auto MiB = Solace::uint64{1024} * 1024;

/// What the kernel shows, in files of a test.
struct TestSystemMemory : public ::testing::Test {
	void SetUp() override { std::filesystem::create_directories(_groups / "a/b"); }
	void TearDown() override { std::filesystem::remove_all(_root); }

	void write(std::filesystem::path const& path, std::string const& content) const {
		std::filesystem::create_directories(path.parent_path());
		std::ofstream{path} << content;
	}

	void writeAvailable(int kibibytes) const {
		write(_proc / "meminfo", "MemTotal:       16384 kB\nMemFree:  1 kB\nMemAvailable:   " +
									 std::to_string(kibibytes) + " kB\n");
	}

	std::filesystem::path _root{std::filesystem::temp_directory_path() / ("apsiod-" + std::to_string(::getpid()))};
	std::filesystem::path _proc{_root / "proc"};
	std::filesystem::path _groups{_root / "groups"};
};

}  // anonymous namespace


TEST_F(TestSystemMemory, isWhatTheComputerHas) {
	writeAvailable(2048);
	auto const memory = SystemMemory{_proc, _groups};
	EXPECT_EQ(16 * MiB, memory.total());
	EXPECT_EQ(2 * MiB, *memory.available());

	writeAvailable(1024);  // It is read again
	EXPECT_EQ(1 * MiB, *memory.available());
}


TEST_F(TestSystemMemory, isWhatTheServiceMayUse) {
	writeAvailable(8192);
	write(_proc / "self/cgroup", "0::/a/b\n");
	write(_groups / "a/b/memory.max", "max\n");
	write(_groups / "a/memory.max", std::to_string(10 * MiB) + "\n");  // It holds for all groups in it
	write(_groups / "a/memory.current", std::to_string(9 * MiB) + "\n");
	write(_groups / "a/memory.stat", "anon 5\nfile 7\ninactive_file " + std::to_string(2 * MiB) + "\nslab 3\n");
	auto const memory = SystemMemory{_proc, _groups};
	EXPECT_EQ(10 * MiB, memory.total());
	EXPECT_EQ(3 * MiB, *memory.available());

	write(_groups / "a/memory.current", std::to_string(20 * MiB) + "\n");
	EXPECT_EQ(0U, *memory.available());

	write(_groups / "a/memory.current", std::to_string(1 * MiB) + "\n");
	EXPECT_EQ(8 * MiB, *memory.available());  // The computer has less than the group may use
}


TEST_F(TestSystemMemory, canBeUnknown) {
	EXPECT_TRUE((SystemMemory{_proc, _groups}.available().isNone()));
	write(_proc / "meminfo", "MemTotal: 5 kB\nMemAvailable:\n");
	EXPECT_TRUE((SystemMemory{_proc, _groups}.available().isNone()));
}


TEST(TestMemory, ofThisComputerIsKnown) {
	auto const memory = SystemMemory{};
	ASSERT_TRUE(memory.available().isSome());
	EXPECT_LT(0U, *memory.available());
	EXPECT_LE(*memory.available(), memory.total());
}


TEST(TestMemoryGuard, closesClientsOnlyIfItHasTo) {
	auto guard = MemoryGuard{1000 * MiB};
	auto decision = guard.decide(5000 * MiB, 100000);
	EXPECT_FALSE(decision.refusesClients);
	EXPECT_EQ(0U, decision.clientsToClose);
	EXPECT_EQ(MemoryGuard::Relaxed, decision.nextLook);

	decision = guard.decide(1600 * MiB, 100000);
	EXPECT_FALSE(decision.refusesClients);
	EXPECT_EQ(MemoryGuard::Alert, decision.nextLook);

	decision = guard.decide(1400 * MiB, 100000);
	EXPECT_TRUE(decision.refusesClients);
	EXPECT_EQ(0U, decision.clientsToClose);

	EXPECT_EQ(43U, guard.decide(999 * MiB, 100000).clientsToClose);  // 1 MiB is missing
	EXPECT_EQ(MemoryGuard::MaxAtOnce, guard.decide(0, 100000).clientsToClose);
	EXPECT_EQ(MemoryGuard::MaxAtOnce, guard.decide(500 * MiB, 100000).clientsToClose);
}


TEST(TestMemoryGuard, acceptsClientsAgainWhenThereIsMore) {
	auto guard = MemoryGuard{1000 * MiB};
	EXPECT_TRUE(guard.decide(1400 * MiB, 1000).refusesClients);
	EXPECT_TRUE(guard.decide(1900 * MiB, 1000).refusesClients);
	EXPECT_FALSE(guard.decide(2000 * MiB, 1000).refusesClients);
	EXPECT_FALSE(guard.decide(1600 * MiB, 1000).refusesClients);
}


TEST(TestMemoryGuard, leavesFewClientsAlone) {
	auto guard = MemoryGuard{1000 * MiB};
	EXPECT_EQ(1U, guard.decide(0, MemoryGuard::FewClients + 1).clientsToClose);
	auto const decision = guard.decide(0, MemoryGuard::FewClients);
	EXPECT_EQ(0U, decision.clientsToClose);
	EXPECT_FALSE(decision.refusesClients);
}


TEST(TestMemoryGuard, reserveDependsOnTheComputer) {
	EXPECT_EQ(128 * MiB, MemoryGuard::defaultReserve(0));
	EXPECT_EQ(128 * MiB, MemoryGuard::defaultReserve(1024 * MiB));
	EXPECT_EQ(800 * MiB, MemoryGuard::defaultReserve(8000 * MiB));
	EXPECT_EQ(2048 * MiB, MemoryGuard::defaultReserve(256 * 1024 * MiB));
}


TEST(TestHeapTrimmer, runsOneAtATimeAndThenPauses) {
	auto	   trimmer = HeapTrimmer{};
	auto const start   = HeapTrimmer::Clock::now();
	ASSERT_TRUE(trimmer.begin(start));
	EXPECT_FALSE(trimmer.begin(start + std::chrono::hours{1}));	 // The first has not run yet

	trimmer.cancel();
	ASSERT_TRUE(trimmer.begin(start));
	trimmer.run();
	EXPECT_FALSE(trimmer.begin(start + HeapTrimmer::MinPause / 2));
	EXPECT_TRUE(trimmer.begin(start + std::chrono::hours{1}));
}


TEST(TestHeapTrimmer, pausesLongerIfItIsSlow) {
	using std::chrono::milliseconds;
	EXPECT_EQ(HeapTrimmer::MinPause, HeapTrimmer::pauseAfter(milliseconds{0}));
	EXPECT_EQ(HeapTrimmer::MinPause, HeapTrimmer::pauseAfter(milliseconds{10}));
	EXPECT_EQ(milliseconds{4000}, HeapTrimmer::pauseAfter(milliseconds{200}));
}


TEST(TestHeapTrimmer, givesFreedMemoryBack) {
#if !defined(__GLIBC__) || defined(APSIOD_HAS_OTHER_HEAP)
	GTEST_SKIP() << "Another allocator";
#else
	auto const residentSize = []() {
		auto   file = std::ifstream{"/proc/self/statm"};
		size_t all = 0, resident = 0;
		file >> all >> resident;
		return resident * static_cast<size_t>(::sysconf(_SC_PAGESIZE));
	};

	// Like clients: many small blocks, and one after them that stays, so that the C library can not shrink the heap
	auto blocks = std::vector<std::unique_ptr<std::string>>(size_t{64} * 1024);
	for (auto& block : blocks) {
		block = std::make_unique<std::string>(1024, 'x');
	}
	auto const last = std::make_unique<std::string>(1024, 'x');
	blocks.clear();
	auto const before = residentSize();
	ASSERT_LT(64 * MiB, before);  // This is why it is needed

	auto trimmer = HeapTrimmer{};
	ASSERT_TRUE(trimmer.begin(HeapTrimmer::Clock::now()));
	trimmer.run();
	EXPECT_GT(before, residentSize() + 32 * MiB);
#endif
}
