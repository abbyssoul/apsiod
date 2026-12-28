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
 * apsiod: threads for the server
 *	@file		threadPool.hpp
 ******************************************************************************/
#pragma once
#ifndef APSIOD_THREADPOOL_HPP
#define APSIOD_THREADPOOL_HPP

#include <apsio/workers.hpp>

#include <solace/types.hpp>

#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>


namespace apsiod {

/// A number of threads that do tasks in the order in which they came. Nothing is allocated for a task.
class ThreadPool final : public apsio::Executor {
public:
	/// @throws std::system_error If there can not be so many threads.
	explicit ThreadPool(Solace::uint16 count);

	/// Waits until all tasks are done.
	~ThreadPool();

	ThreadPool(ThreadPool const&)			  = delete;
	ThreadPool& operator= (ThreadPool const&) = delete;

	void execute(apsio::Task& task) noexcept override;

private:
	void work() noexcept;

	/// @return Null if there will be no more.
	apsio::Task* waitForTask() noexcept;

	void end() noexcept;

	std::mutex				 _mutex;
	std::condition_variable	 _hasWork;
	apsio::Task*			 _first{nullptr};
	apsio::Task*			 _last{nullptr};
	bool					 _isEnding{false};
	std::vector<std::thread> _threads;
};

}  // End of namespace apsiod
#endif  // APSIOD_THREADPOOL_HPP
