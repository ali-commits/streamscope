// SPDX-License-Identifier: MIT
#pragma once

#include "ags_follow_window.hpp"
#include "ags_ready.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <unordered_set>
#include <utility>

// MyGS reporting for one compositor pass: the focus window as plain values (read once by
// ags_snapshot_focus, the only reader of window and surface fields), and the rules that turn it
// into host events and follow decisions. No window or surface pointer survives a pass.
namespace ags_frame
{
	struct Focus
	{
		uint64_t seq = 0;
		bool overlay = false;
		bool viewable = true; // an X window's map state; a native window always
		bool fullscreen = false;
		int32_t windowW = 0, windowH = 0; // its geometry
		int32_t sizeW = 0, sizeH = 0;     // window-size: a native window's content surface, an X window's geometry
		int32_t drawnW = 0, drawnH = 0;   // what paint draws: a native window's content buffer alone, else the window
		int32_t renderW = 0, renderH = 0; // the last done commit's buffer, 0x0 without one
		bool software = false;            // a native window whose painted buffer is wl_shm (CPU drawn)
	};

	// paint_all's result for the focus: presented, and whether a non-transparent layer of the
	// focus window was in it.
	struct Painted
	{
		bool presented = false;
		bool gameFrame = false;
		uint64_t time = 0;
	};

	struct Inputs
	{
		bool followWindow = false;  // AGS_STREAMSCOPE_FOLLOW_WINDOW on a nested host window
		bool followContent = false; // AGS_STREAMSCOPE local play on a nested host window
		uint32_t screenW = 0, screenH = 0;
		uint64_t now = 0;
	};

	struct Events
	{
		std::optional<uint64_t> focus; // 0: focus left every window
		std::optional<uint64_t> firstFrame;
		std::optional<ags_ready::WindowSize> size;
		bool followChanged = false;
		std::optional<ags_follow::Target> followWindow; // once decided, every pass
		std::optional<ags_follow::Size> followContent;  // when it changed
		ags_follow::Size drawn{0, 0};                    // what the game draws, with followContent
		std::optional<ags_ready::Launcher> launcher;
	};

	// A launcher is a native window drawn on the CPU (Wine's GDI), not by the GPU. Proton turns
	// Xalia off under Wine's Wayland driver, so the host drives it with navigation keys. A game
	// can show a software frame or two before its first GPU frame: on only after 1 s of them.
	struct LauncherReporter
	{
		static constexpr uint64_t k_holdNanos = 1'000'000'000;
		uint64_t candidate = 0, since = 0; // the software focus window and when it became one
		uint64_t on = 0;                   // the window that has on=1

		std::optional<ags_ready::Launcher> step(uint64_t seq, bool software, uint64_t now)
		{
			if (!software)
				seq = 0;
			if (seq != candidate)
			{
				candidate = seq;
				since = now;
			}
			if (on && on != seq)
				return ags_ready::Launcher{std::exchange(on, 0), false};
			if (seq && !on && now - since >= k_holdNanos)
				return ags_ready::Launcher{on = seq, true};
			return std::nullopt;
		}
	};

	struct Reporter
	{
		uint64_t lastFocus = 0;
		std::unordered_set<uint64_t> framed; // showed a first frame since they mapped
		ags_ready::SizeReporter size;
		ags_follow::Follower follower;
		ags_follow::ContentFollower content;
		LauncherReporter launcher;

		// An X window mapped (again): its next frame is a first frame.
		void mapped(uint64_t seq) { framed.erase(seq); }

		Events step(const std::optional<Focus> &focus, Painted painted, const Inputs &in)
		{
			Events e;
			const uint64_t seq = focus ? focus->seq : 0;
			if (seq != lastFocus)
			{
				lastFocus = seq;
				e.focus = seq;
			}

			if (focus && painted.presented && !focus->overlay)
			{
				if (painted.gameFrame && focus->viewable && framed.insert(seq).second)
					e.firstFrame = seq;
				if (framed.contains(seq) && size.due(ags_ready::WindowSize{seq, focus->sizeW, focus->sizeH}))
					e.size = size.last;
			}

			e.launcher = launcher.step(seq, focus && focus->software, in.now);

			if (in.followWindow)
			{
				std::optional<ags_follow::Window> window;
				if (focus)
					window = ags_follow::Window{uint32_t(focus->windowW), uint32_t(focus->windowH), focus->fullscreen};
				e.followChanged = follower.update(window, in.screenW, in.screenH, in.now);
				if (follower.decided)
					e.followWindow = follower.current;
			}

			if (in.followContent)
			{
				std::optional<ags_follow::Size> drawn;
				if (focus)
					drawn = ags_follow::Size{uint32_t(std::max(focus->drawnW, 0)), uint32_t(std::max(focus->drawnH, 0))};
				if (content.update(drawn, ags_follow::Size{in.screenW, in.screenH}, in.now))
				{
					e.followContent = content.current;
					e.drawn = *drawn;
				}
			}
			return e;
		}
	};
}
