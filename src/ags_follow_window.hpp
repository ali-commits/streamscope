// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>

// AGS_STREAMSCOPE_FOLLOW_WINDOW=1: the nested Wayland window follows the game's focused X window.
// A window smaller than the X screen (beyond a margin) gets a normal host window of its own size,
// shown 1:1; a window that covers the screen or asks for fullscreen gets a fullscreen host window.
namespace ags_follow
{
	inline bool enabled()
	{
		static const bool s_bEnabled = []
		{
			const char *env = getenv("AGS_STREAMSCOPE_FOLLOW_WINDOW");
			return env && strcmp(env, "1") == 0;
		}();
		return s_bEnabled;
	}

	struct Size
	{
		uint32_t width, height;
		bool operator==(const Size &) const = default;
	};

	// nullopt: fullscreen.
	using Target = std::optional<Size>;

	struct Window
	{
		uint32_t width, height;
		bool fullscreen; // _NET_WM_STATE_FULLSCREEN
	};

	// Windows below this on either side (Wine's hidden helpers) say nothing about the game.
	constexpr uint32_t k_uMinSide = 64;
	constexpr uint64_t k_ulHoldNs = 300'000'000;

	// A window within 1/32 of the screen on both axes covers it.
	inline Target classify(Window w, uint32_t screen_w, uint32_t screen_h)
	{
		if (w.fullscreen)
			return std::nullopt;
		if (w.width + screen_w / 32 >= screen_w && w.height + screen_h / 32 >= screen_h)
			return std::nullopt;
		return Size{std::min(w.width, screen_w), std::min(w.height, screen_h)};
	}

	// The smallest size >= value whose logical size at this fractional scale (1/120ths) is a whole
	// number, so the host maps the buffer 1:1 with no resampling.
	inline uint32_t exact_physical(uint32_t value, uint32_t scale)
	{
		if (scale == 0)
			return value;
		while ((uint64_t(value) * 120) % scale != 0)
			value++;
		return value;
	}

	// Windowed and resized states wait k_ulHoldNs, so a launcher that closes just before the game
	// opens does not flash; fullscreen is taken at once.
	struct Follower
	{
		bool decided = false;
		Target current;
		bool pending = false;
		Target next;
		uint64_t since = 0;

		// No focus window (or a tiny one) keeps the state. Returns true when current changed.
		bool update(std::optional<Window> focus, uint32_t screen_w, uint32_t screen_h, uint64_t now_ns)
		{
			if (!focus || focus->width < k_uMinSide || focus->height < k_uMinSide)
			{
				pending = false;
				return false;
			}

			const Target want = classify(*focus, screen_w, screen_h);
			if (decided && want == current)
			{
				pending = false;
				return false;
			}
			if (want && !(pending && next == want))
			{
				pending = true;
				next = want;
				since = now_ns;
			}
			if (want && now_ns - since < k_ulHoldNs)
				return false;

			decided = true;
			current = want;
			pending = false;
			return true;
		}
	};
}
