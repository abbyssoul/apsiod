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
#pragma once
#ifndef APSIOD_MEMORYGUARD_HPP
#define APSIOD_MEMORYGUARD_HPP

#include <apsio/server.hpp>

#include <solace/optional.hpp>
#include <solace/types.hpp>

#include <atomic>
#include <chrono>
#include <string>
#include <vector>


namespace apsiod {

/**
 * Tells how much memory the system has left for this process. What the server counts itself is not enough: the kernel
 * keeps data for each connection too, and with a network card that shares large blocks between packets, that is several
 * times what any counter of a process or a service shows.
 */
class SystemMemory {
public:
	/// @param procDirectory, controlGroups Where the kernel shows these: others are for tests.
	explicit SystemMemory(std::string const& procDirectory = "/proc",
						  std::string const& controlGroups = "/sys/fs/cgroup");
	~SystemMemory();

	SystemMemory(SystemMemory const&)			  = delete;
	SystemMemory& operator= (SystemMemory const&) = delete;

	/// Bytes that can be used before something is killed, or none if the system does not tell. It takes no memory.
	Solace::Optional<Solace::uint64> available() const noexcept;

	/// Memory of the computer, or the limit of the service if that is less. 0 if it is not known.
	Solace::uint64 total() const noexcept { return _total; }

private:
	/// A control group with a limit. These are those of the service, and of all that it is in.
	struct Group {
		int			   current{-1};
		int			   statistics{-1};
		Solace::uint64 limit{0};
	};

	int				   _information{-1};
	std::vector<Group> _groups;
	Solace::uint64	   _total{0};
};


/**
 * Decides how many clients have to go for the system not to run out of memory. Otherwise Linux ends a process, most
 * likely this one, and then all clients are gone.
 */
class MemoryGuard {
public:
	/// With this few clients, it is not they who take the memory, so to close their connections would not help.
	static constexpr size_t FewClients = 64;

	/// Least that the system gets back for a client. Too low is safe: more are closed next time, if it is needed.
	static constexpr Solace::uint64 SizeOfClient = 64 * 1024;

	/// Most clients to close at once: others wait meanwhile.
	static constexpr size_t MaxAtOnce = 500;

	/// How often to look, if there is a lot of memory, and if not.
	static constexpr std::chrono::milliseconds Relaxed{250};
	static constexpr std::chrono::milliseconds Alert{50};

	struct Decision {
		bool					  refusesClients{false};
		size_t					  clientsToClose{0};
		std::chrono::milliseconds nextLook{Relaxed};
	};

	/// @param reserve Bytes that are to be left.
	explicit MemoryGuard(Solace::uint64 reserve) noexcept
		: _reserve{reserve} {}

	Decision decide(Solace::uint64 available, size_t clients) noexcept;

	Solace::uint64 reserve() const noexcept { return _reserve; }

	/// Part of the memory to be left if the administrator does not say: a tenth, from 128 MiB to 2 GiB.
	static Solace::uint64 defaultReserve(Solace::uint64 total) noexcept;

private:
	Solace::uint64 _reserve;
	bool		   _isRefusing{false};
};


/**
 * Gives memory that was freed back to the system. The C library keeps most of it for later, so without this, closing
 * clients hardly helps the system, and new ones are refused long after there would be room for them.
 *
 * This takes time, and other threads that need memory can wait for it. So there is one run at a time, and a pause.
 */
class HeapTrimmer {
public:
	using Clock = std::chrono::steady_clock;

	/// Least time from the end of one run to the next.
	static constexpr std::chrono::seconds MinPause{1};

	/// The pause is at least this many times as long as the run before it, so runs take less than 5% of the time.
	static constexpr int PausePerRun = 20;

	/// Ask to run now. @return True if the caller has to call `run` or `cancel` next, on any thread.
	bool begin(Clock::time_point now) noexcept;

	/// Give memory back, and allow the next run after a pause.
	void run() noexcept;

	/// The run that was allowed does not take place.
	void cancel() noexcept { _isBusy.store(false, std::memory_order_release); }

	/// How long to wait after a run.
	static Clock::duration pauseAfter(Clock::duration run) noexcept;

private:
	std::atomic<bool> _isBusy{false};
	Clock::time_point _next{};  //!< Belongs to whoever has set _isBusy
};

}  // namespace apsiod
#endif  // APSIOD_MEMORYGUARD_HPP
