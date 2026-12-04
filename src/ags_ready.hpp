// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ags_ready
{
	// Installed once by main, before the window manager or Wayland starts.
	inline int fd = -1;
	inline std::atomic<unsigned long> dropped{0};

	inline void init()
	{
		const char *value = getenv("AGS_EVENT_FD");
		if (!value)
			return;
		char *end;
		long number = strtol(value, &end, 10);
		const bool valid = number > STDERR_FILENO && number <= INT_MAX && !*end;
		unsetenv("AGS_EVENT_FD");
		if (!valid)
			return;

		const int candidate = int(number);
		struct stat info{};
		int flags = fcntl(candidate, F_GETFL);
		if (flags < 0 || (flags & O_ACCMODE) != O_WRONLY ||
		    fstat(candidate, &info) || !S_ISFIFO(info.st_mode) ||
		    fcntl(candidate, F_SETFD, FD_CLOEXEC) ||
		    fcntl(candidate, F_SETFL, flags | O_NONBLOCK))
			return;

		fd = candidate;
		atexit([] {
			close(fd);
			if (auto count = dropped.load(std::memory_order_relaxed))
				fprintf(stderr, "AGS compositor events dropped: %lu\n", count);
		});
	}

	template <typename... Args>
	inline void emit(const char *format, Args... args)
	{
		if (fd < 0)
			return;
		// One atomic write, below PIPE_BUF even with the longest numeric fields.
		char line[128];
		int size = snprintf(line, sizeof(line), format, args...);
		if (size <= 0 || size >= int(sizeof(line)))
			return;

		// A cancelled launch may have closed the reader. Suppress SIGPIPE for
		// this write without changing the signal disposition of game children.
		sigset_t blocked, previous, pending;
		sigemptyset(&blocked);
		sigaddset(&blocked, SIGPIPE);
		if (pthread_sigmask(SIG_BLOCK, &blocked, &previous))
			return;
		sigpending(&pending);
		if (write(fd, line, size) != size)
		{
			dropped.fetch_add(1, std::memory_order_relaxed);
			if (errno == EPIPE && !sigismember(&pending, SIGPIPE))
			{
				timespec now{};
				sigtimedwait(&blocked, nullptr, &now);
			}
		}
		pthread_sigmask(SIG_SETMASK, &previous, nullptr);
	}

	inline void mapped(uint64_t window, pid_t pid, uint32_t appid)
	{
		emit("mapped window=%llu pid=%d appid=%u\n",
		     static_cast<unsigned long long>(window), int(pid), appid);
	}

	inline void focus(uint64_t window)
	{
		emit("focus window=%llu\n", static_cast<unsigned long long>(window));
	}

	inline void first_frame(uint64_t window, uint64_t time)
	{
		emit("first-frame window=%llu t=%llu\n",
		     static_cast<unsigned long long>(window), static_cast<unsigned long long>(time));
	}
}
