// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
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

	// AGS_REMOTE's events socket. Only the compositor thread opens, writes and closes it.
	inline int remote_fd = -1;

	template <typename... Args>
	inline void write_line(int target, const char *format, Args... args)
	{
		if (target < 0)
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
		if (write(target, line, size) != size)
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

	template <typename... Args>
	inline void emit(const char *format, Args... args)
	{
		write_line(fd, format, args...);
	}

	template <typename... Args>
	inline void emit_remote(const char *format, Args... args)
	{
		write_line(remote_fd, format, args...);
	}

	// Connects to a listening SOCK_STREAM Unix socket; neither the connect (a full backlog fails
	// with EAGAIN) nor the writes block.
	inline bool connect_remote(const char *path)
	{
		sockaddr_un address{};
		address.sun_family = AF_UNIX;
		if (strlen(path) >= sizeof(address.sun_path))
			return false;
		strcpy(address.sun_path, path);
		int socket_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
		if (socket_fd < 0)
			return false;
		if (connect(socket_fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)))
		{
			close(socket_fd);
			return false;
		}
		remote_fd = socket_fd;
		return true;
	}

	// The host closed its end (it exited or dropped the remote).
	inline bool remote_hung_up()
	{
		if (remote_fd < 0)
			return false;
		pollfd entry{remote_fd, POLLRDHUP, 0};
		return poll(&entry, 1, 0) > 0 && (entry.revents & (POLLRDHUP | POLLHUP | POLLERR | POLLNVAL));
	}

	inline void close_remote()
	{
		if (remote_fd >= 0)
			close(remote_fd);
		remote_fd = -1;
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

	// The size the game's window draws at, in its own coordinates: a native window's content
	// surface, an X window's geometry. The host compares it with the game screen it set.
	// The focused game window's size, for window_size().
	struct WindowSize
	{
		uint64_t window;
		int32_t width, height;
		bool operator==(const WindowSize &) const = default;
	};

	// One window-size event per new size. No window (focus left, as when Wine hides a surface
	// at start or a stream ends) or an empty size sends nothing.
	struct SizeReporter
	{
		std::optional<WindowSize> last;

		bool due(std::optional<WindowSize> size)
		{
			if (!size || size->width <= 0 || size->height <= 0 || last == size)
				return false;
			last = size;
			return true;
		}
	};

	inline void window_size(uint64_t window, int32_t width, int32_t height)
	{
		emit("window-size window=%llu width=%d height=%d\n",
		     static_cast<unsigned long long>(window), int(width), int(height));
	}

	struct Launcher
	{
		uint64_t window;
		bool on;
		bool operator==(const Launcher &) const = default;
	};

	// The focused game window is (on=1) or stopped being (on=0) a launcher the host drives with keys.
	inline void launcher(uint64_t window, bool on)
	{
		emit("launcher window=%llu on=%d\n", static_cast<unsigned long long>(window), on ? 1 : 0);
	}

	inline void first_frame(uint64_t window, uint64_t time)
	{
		emit("first-frame window=%llu t=%llu\n",
		     static_cast<unsigned long long>(window), static_cast<unsigned long long>(time));
	}
}
