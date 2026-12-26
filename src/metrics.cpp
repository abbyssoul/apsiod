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
#include "metrics.hpp"

using namespace apsiod;


Metrics::Type*
Metrics::find(Solace::byte code) noexcept {
	if (auto const place = _placeOf[code]) {
		return &_types[place - 1U];
	}

	auto const count = _typeCount.load(std::memory_order_relaxed);
	if (count == _types.size()) {
		return nullptr;
	}

	_types[count].code = code;
	_placeOf[code]	   = static_cast<Solace::byte>(count + 1);
	_typeCount.store(count + 1, std::memory_order_release);	 // Now others can see it, with its code

	return &_types[count];
}


void
Metrics::onRequest(apsio::RequestReport const& report) noexcept {
	auto* const type = find(report.type);
	if (!type) {
		return;
	}

	(report.isError ? type->failed : type->succeeded).add(1);
	type->duration.add(report.total);
	if (report.usedThread) {
		type->onDisk.add(report.worked);
		waitForThread.add(report.queued);
	}
	if (report.receiving.count() > 0) {
		receiving.add(report.receiving);
	}
	if (report.memoryWait.count() > 0) {
		waitForMemory.add(report.memoryWait);
	}
	sending.add(report.sending);
	bytesRead.add(report.bytesRead);
	bytesWritten.add(report.bytesWritten);
}


void
Metrics::update(apsio::ServerStats const& stats) noexcept {
	auto const updateQueue = [](Queue& queue, apsio::Level level, std::size_t threads) {
		queue.length.set(level.now - std::min(level.now, threads));
		queue.peak.add(level.peak - std::min(level.peak, threads));
	};

	sessions.set(stats.sessions);
	busyFileThreads.set(std::min<std::size_t>(stats.fileWork.now, _fileThreads));
	busySendThreads.set(std::min<std::size_t>(stats.sendWork.now, _sendThreads));
	updateQueue(fileQueue, stats.fileWork, _fileThreads);
	updateQueue(sendQueue, stats.sendWork, _sendThreads);
	updateQueue(memoryQueue, stats.waitForMemory, 0);
	updateQueue(turnQueue, stats.waitForTurn, 0);
	memoryUsed.set(stats.memoryUsed);
	memoryLimit.set(stats.memoryLimit);
}
