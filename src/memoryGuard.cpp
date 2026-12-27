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

#include <algorithm>
#include <array>
#include <charconv>
#include <fstream>
#include <optional>
#include <string_view>

#include <fcntl.h>
#include <unistd.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

using namespace Solace;
using namespace apsiod;


namespace {

using Buffer = std::array<char, 8192>;  // The files that are read here are smaller, or begin with what is needed

int
openFile(std::string const& path) noexcept {
	return ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
}

/// Read a file of the kernel, which has new content each time.
std::string_view
contentOf(int file, Buffer& buffer) noexcept {
	auto const size = ::pread(file, buffer.data(), buffer.size(), 0);
	return {buffer.data(), size > 0 ? static_cast<size_t>(size) : 0};
}

/// Read the number after a name at the beginning of a line. The name can be empty, for a file with only a number.
std::optional<uint64>
numberOf(std::string_view text, std::string_view name) noexcept {
	while (!text.empty()) {
		auto const line = text.substr(0, text.find('\n'));
		if (line.starts_with(name)) {
			auto const digits = line.substr(std::min(line.find_first_not_of(' ', name.size()), line.size()));
			uint64	   number = 0;
			if (std::from_chars(digits.data(), digits.data() + digits.size(), number).ec == std::errc{}) {
				return number;
			}
			return std::nullopt;
		}
		text.remove_prefix(std::min(line.size() + 1, text.size()));
	}

	return std::nullopt;
}

/// The control group of this process, such as "/system.slice/apsiod.service". Empty if there is none.
std::string
findGroup(std::string const& procDirectory) {
	auto file = std::ifstream{procDirectory + "/self/cgroup"};
	for (std::string line; std::getline(file, line);) {
		if (line.starts_with("0::/")) {
			return line.substr(3);
		}
	}

	return {};
}

}  // anonymous namespace


SystemMemory::SystemMemory(std::string const& procDirectory, std::string const& controlGroups)
	: _information{openFile(procDirectory + "/meminfo")} {
	auto buffer = Buffer{};
	_total		= numberOf(contentOf(_information, buffer), "MemTotal:").value_or(0) * 1024;

	for (auto group = findGroup(procDirectory); group.size() > 1; group.resize(group.rfind('/'))) {
		auto const directory = controlGroups + group;
		for (auto const* const name : {"/memory.max", "/memory.high"}) {  // The latter slows it down, which is no better
			auto const file	 = openFile(directory + name);
			auto const limit = numberOf(contentOf(file, buffer), "");  // None if it is "max"
			if (file >= 0) {
				::close(file);
			}
			if (limit) {
				_groups.push_back(
					{openFile(directory + "/memory.current"), openFile(directory + "/memory.stat"), *limit});
				_total = std::min(_total, *limit);
			}
		}
	}
}


SystemMemory::~SystemMemory() {
	for (auto const& group : _groups) {
		::close(group.current);
		::close(group.statistics);
	}
	::close(_information);
}


Optional<uint64>
SystemMemory::available() const noexcept {
	auto	   buffer = Buffer{};
	auto const ofAll  = numberOf(contentOf(_information, buffer), "MemAvailable:");
	if (!ofAll) {
		return none;
	}

	auto least = *ofAll * 1024;
	for (auto const& group : _groups) {
		auto const current = numberOf(contentOf(group.current, buffer), "");
		if (!current) {
			continue;
		}
		// The kernel frees content of files if it has to
		auto const files = numberOf(contentOf(group.statistics, buffer), "inactive_file ").value_or(0);
		auto const used	 = *current - std::min(*current, files);
		least			 = std::min(least, group.limit - std::min(group.limit, used));
	}

	return Optional<uint64>{least};
}


uint64
MemoryGuard::defaultReserve(uint64 total) noexcept {
	constexpr auto MiB = uint64{1024} * 1024;
	return std::clamp(total / 10, 128 * MiB, 2048 * MiB);
}


MemoryGuard::Decision
MemoryGuard::decide(uint64 available, size_t clients) noexcept {
	// It takes more memory to accept clients again than to refuse them, or they would come and go all the time
	auto const enough = _reserve + _reserve / 2;
	_isRefusing		  = clients > FewClients && available < (_isRefusing ? 2 * _reserve : enough);

	auto decision			= Decision{};
	decision.refusesClients = _isRefusing;
	decision.nextLook		= available < 4 * _reserve ? Alert : Relaxed;
	if (available < _reserve && clients > FewClients) {
		auto const missing		= _reserve - available;
		decision.clientsToClose = std::min({static_cast<size_t>(missing / SizeOfClient) + 1, MaxAtOnce,
											clients - FewClients});
	}

	return decision;
}


bool
HeapTrimmer::begin(Clock::time_point now) noexcept {
	if (_isBusy.exchange(true, std::memory_order_acquire)) {
		return false;
	}
	if (now < _next) {
		cancel();
		return false;
	}

	return true;
}


void
HeapTrimmer::run() noexcept {
	auto const start = Clock::now();
#ifdef __GLIBC__
	::malloc_trim(0);
#endif
	auto const end = Clock::now();
	_next		   = end + pauseAfter(end - start);
	_isBusy.store(false, std::memory_order_release);
}


HeapTrimmer::Clock::duration
HeapTrimmer::pauseAfter(Clock::duration run) noexcept {
	return std::max<Clock::duration>(MinPause, run * PausePerRun);
}
