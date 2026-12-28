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
#include "threadPool.hpp"

#include "signals.hpp"

#include <utility>  // std::exchange

using namespace apsiod;


ThreadPool::ThreadPool(Solace::uint16 count) {
	_threads.reserve(count);
	try {
		for (Solace::uint16 i = 0; i < count; ++i) {
			_threads.emplace_back([this]() noexcept { work(); });
		}
	} catch (...) {
		end();
		throw;
	}
}


ThreadPool::~ThreadPool() {
	end();
}


void
ThreadPool::end() noexcept {
	{
		auto const lock = std::lock_guard{_mutex};
		_isEnding = true;
	}
	_hasWork.notify_all();
	for (auto& thread : _threads) {
		thread.join();
	}
}


void
ThreadPool::execute(apsio::Task& task) noexcept {
	{
		auto const lock = std::lock_guard{_mutex};
		task.next = nullptr;
		(_last ? _last->next : _first) = &task;
		_last = &task;
	}
	_hasWork.notify_one();
}


void
ThreadPool::work() noexcept {
	blockAllSignals();
	while (auto* const task = waitForTask()) {
		task->run();
	}
}


apsio::Task*
ThreadPool::waitForTask() noexcept {
	auto lock = std::unique_lock{_mutex};
	_hasWork.wait(lock, [this]() { return _first || _isEnding; });
	auto* const task = _first;
	if (task) {
		_first = std::exchange(task->next, nullptr);
		if (!_first) {
			_last = nullptr;
		}
	}

	return task;
}
