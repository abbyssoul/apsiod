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
#include "log.hpp"

#include <spdlog/async.h>
#include <spdlog/sinks/base_sink.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <string_view>

#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace apsiod;


namespace {

spdlog::level::level_enum
toSpdlog(apsio::LogLevel level) noexcept {
	switch (level) {
	case apsio::LogLevel::Failure: return spdlog::level::err;
	case apsio::LogLevel::Warning: return spdlog::level::warn;
	case apsio::LogLevel::Info: return spdlog::level::info;
	case apsio::LogLevel::Debug: break;
	}

	return spdlog::level::debug;
}


/// What journald takes for the priority of a line, see sd-daemon(3).
std::string_view
priorityOf(spdlog::level::level_enum level) noexcept {
	if (level >= spdlog::level::err) {
		return "<3>";
	}
	if (level == spdlog::level::warn) {
		return "<4>";
	}

	return level == spdlog::level::info ? "<6>" : "<7>";
}


/// Whether journald reads stderr. The variable alone does not tell: it is inherited when stderr goes somewhere else.
bool
isJournal() noexcept {
	auto const* const variable = std::getenv("JOURNAL_STREAM");
	struct stat		  status;
	if (!variable || ::fstat(STDERR_FILENO, &status) != 0) {
		return false;
	}

	auto const* const end = variable + std::strlen(variable);
	dev_t			  device{};
	ino_t			  inode{};
	auto const [separator, ec] = std::from_chars(variable, end, device);
	if (ec != std::errc{} || separator == end || *separator != ':') {
		return false;
	}
	auto const [last, error] = std::from_chars(separator + 1, end, inode);

	return error == std::errc{} && last == end && device == status.st_dev && inode == status.st_ino;
}


/// Signals are for the thread of the server, and SIGPIPE for nobody, see dropBrokenPipe().
void
blockSignals() noexcept {
	sigset_t all;
	sigfillset(&all);
	pthread_sigmask(SIG_BLOCK, &all, nullptr);
}

/// A reader that is gone does not end the daemon. The signal waits for the thread that wrote, which blocks it: take it,
/// so that nothing that unblocks signals later, such as a sanitizer when the thread ends, delivers it.
void
dropBrokenPipe() noexcept {
	sigset_t brokenPipe;
	sigemptyset(&brokenPipe);
	sigaddset(&brokenPipe, SIGPIPE);
	auto const now = timespec{};
	while (sigtimedwait(&brokenPipe, nullptr, &now) < 0 && errno == EINTR) {}
}

}  // anonymous namespace


/// Writes to stderr. Only the thread of the log uses it, but for giveUpAfter().
class Log::Output final : public spdlog::sinks::base_sink<spdlog::details::null_mutex> {
public:
	using Clock = std::chrono::steady_clock;

	explicit Output(spdlog::details::thread_pool& queue)
		: _queue{queue}
		, _isJournal{isJournal()} {
		set_pattern_("%Y-%m-%d %H:%M:%S.%e %l: %v");
	}

	/// Do not wait for the reader any more once this time has passed.
	void giveUpAfter(Clock::duration time) noexcept { _end = (Clock::now() + time).time_since_epoch().count(); }

protected:
	void sink_it_(spdlog::details::log_msg const& message) override {
		writeLine(message);

		// Those that are missing came after all that were in the queue
		auto const lost = _queue.discard_counter();
		if (lost != _reported && _queue.queue_size() == 0) {
			auto text = spdlog::memory_buf_t{};
			fmt::format_to(std::back_inserter(text), "{} lines are missing here: the log was not read in time",
						   lost - _reported);
			_reported = lost;
			writeLine({message.logger_name, spdlog::level::warn, {text.data(), text.size()}});
		}
	}

	void flush_() override {}  // Nothing is kept

private:
	void writeLine(spdlog::details::log_msg const& message) {
		auto line = spdlog::memory_buf_t{};
		if (_isJournal) {
			line.append(priorityOf(message.level));
			line.append(message.payload);
			line.push_back('\n');
		} else {
			formatter_->format(message, line);
		}

		auto rest = std::string_view{line.data(), line.size()};
		while (!rest.empty() && waitForReader()) {
			auto const size = ::write(STDERR_FILENO, rest.data(), rest.size());
			if (size > 0) {
				rest.remove_prefix(static_cast<size_t>(size));
			} else if (size == 0 || (errno != EINTR && errno != EAGAIN)) {
				dropBrokenPipe();
				return;	 // There is nowhere to tell it
			}
		}
	}

	/// Wait until there is room for a line. @return False if there was none until the end.
	bool waitForReader() const noexcept {
		constexpr int Interval = 100;  // To notice in time that the daemon stops, in milliseconds
		auto		  target   = pollfd{STDERR_FILENO, POLLOUT, 0};
		while (true) {
			// Once it is over no line may wait, not even for one interval: there can be a thousand of them
			auto const isOver = Clock::now().time_since_epoch().count() >= _end;
			if (::poll(&target, 1, isOver ? 0 : Interval) != 0) {
				return true;  // Or it is broken, which write() will tell
			}
			if (isOver) {
				return false;
			}
		}
	}

	spdlog::details::thread_pool& _queue;
	bool						  _isJournal;
	size_t						  _reported{0};
	std::atomic<Clock::rep>		  _end{Clock::time_point::max().time_since_epoch().count()};
};


Log::Log(apsio::LogLevel level)
	: _thread{std::make_shared<spdlog::details::thread_pool>(QueueSize, 1, &blockSignals)}
	, _output{std::make_shared<Output>(*_thread)}
	, _logger{std::make_shared<spdlog::async_logger>("apsiod", _output, _thread,
													 spdlog::async_overflow_policy::discard_new)} {
	// By default it writes to stderr, and waits for the reader
	_logger->set_error_handler([](std::string const&) noexcept {});
	setLevel(level);
}


Log::~Log() {
	_output->giveUpAfter(ClosingTime);
	_thread.reset();  // It writes what is in the queue first. The logger goes after it, so that it is not freed there
}


void
Log::setLevel(apsio::LogLevel level) noexcept {
	_logger->set_level(toSpdlog(level));
}


std::size_t
Log::lostLines() const noexcept {
	return _thread->discard_counter();
}


void
Log::write(apsio::LogLevel level, Solace::StringView text) noexcept {
	try {
		_logger->log(toSpdlog(level), spdlog::string_view_t{text.data(), text.size()});
	} catch (...) {	 // No memory for a long line
	}
}
