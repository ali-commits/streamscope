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
	// Nested local play (AGS_STREAMSCOPE=1): the picture and the host window take the shape the
	// focused game draws, so a game that picks 1920x1080 on a 2560x1080 screen shows no bars. The
	// game's screen is never changed, so it has nothing to react to and cannot loop.
	inline bool content_enabled()
	{
		static const bool s_bEnabled = []
		{
			const char *env = getenv("AGS_STREAMSCOPE");
			return env && strcmp(env, "1") == 0;
		}();
		return s_bEnabled;
	}

	// Same shape within 1 %: a size a few pixels off the screen's aspect is the screen.
	inline bool same_shape(Size a, Size b)
	{
		const uint64_t l = uint64_t(a.width) * b.height, r = uint64_t(b.width) * a.height;
		return (l > r ? l - r : r - l) * 100 <= std::max(l, r);
	}

	// The host window for a picture of this shape: the window's height kept, the width from the
	// shape, then shrunk (keeping the shape) to fit the desktop output when one is known.
	inline Size window_for(Size picture, uint32_t height, uint32_t max_w, uint32_t max_h)
	{
		if (!picture.width || !picture.height || !height)
			return {0, 0};
		uint64_t w = uint64_t(height) * picture.width / picture.height, h = height;
		if (max_w && w > max_w)
		{
			h = h * max_w / w;
			w = max_w;
		}
		if (max_h && h > max_h)
		{
			w = w * max_h / h;
			h = max_h;
		}
		return {uint32_t(std::max<uint64_t>(w, 1)), uint32_t(std::max<uint64_t>(h, 1))};
	}

	// The size the picture is composed at: the screen, or the game's drawn size once a different
	// shape held k_ulHoldNs. Tiny helper windows and no focus keep the state.
	struct ContentFollower
	{
		Size current{0, 0}; // 0x0: not decided yet
		bool pending = false;
		Size next{0, 0};
		uint64_t since = 0;

		// Returns true when current changed.
		bool update(std::optional<Size> content, Size screen, uint64_t now_ns)
		{
			if (!current.width)
				current = screen;
			if (!content || content->width < k_uMinSide || content->height < k_uMinSide)
			{
				pending = false;
				return false;
			}
			const Size want = same_shape(*content, screen) ? screen : *content;
			if (want == current)
			{
				pending = false;
				return false;
			}
			if (!(pending && next == want))
			{
				pending = true;
				next = want;
				since = now_ns;
			}
			if (now_ns - since < k_ulHoldNs)
				return false;
			current = want;
			pending = false;
			return true;
		}
	};
}
