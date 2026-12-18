// SPDX-License-Identifier: MIT
#include "../src/ags_frame.hpp"

#include <cassert>

using namespace ags_frame;

static Focus window(uint64_t seq, int32_t w, int32_t h)
{
	Focus f;
	f.seq = seq;
	f.windowW = f.sizeW = f.drawnW = w;
	f.windowH = f.sizeH = f.drawnH = h;
	return f;
}

static bool quiet(const Events &e)
{
	return !e.focus && !e.firstFrame && !e.size && !e.followChanged && !e.followWindow && !e.followContent;
}

int main()
{
	constexpr Painted drawn{true, true, 1};
	constexpr Painted shown{true, false, 1};
	constexpr Painted none{};
	const Inputs off{};

	// Start with no focus window (Wine hides its surface at start): nothing at all.
	{
		Reporter r;
		assert(quiet(r.step(std::nullopt, drawn, off)));
		assert(quiet(r.step(std::nullopt, none, off)));
		assert(r.framed.empty() && !r.size.last);
	}

	// One focus event per change, then one first frame per window, with its size.
	{
		Reporter r;
		Events e = r.step(window(1, 2560, 1080), none, off);
		assert(e.focus == 1u && !e.firstFrame && !e.size);
		e = r.step(window(1, 2560, 1080), shown, off); // presented, but not the game's layer
		assert(!e.focus && !e.firstFrame && !e.size);
		e = r.step(window(1, 2560, 1080), drawn, off);
		assert(e.firstFrame == 1u && (e.size == ags_ready::WindowSize{1, 2560, 1080}));
		assert(quiet(r.step(window(1, 2560, 1080), drawn, off)));

		// A size change once; a pass without a present reports nothing.
		assert(quiet(r.step(window(1, 1920, 1080), none, off)));
		e = r.step(window(1, 1920, 1080), shown, off);
		assert(!e.firstFrame && (e.size == ags_ready::WindowSize{1, 1920, 1080}));
		assert(quiet(r.step(window(1, 1920, 1080), drawn, off)));

		// Zero sizes are ignored.
		assert(quiet(r.step(window(1, 0, 1080), drawn, off)));
		assert(quiet(r.step(window(1, 1920, 0), drawn, off)));

		// Focus leaves between windows: the focus event only.
		e = r.step(std::nullopt, drawn, off);
		assert(e.focus == 0u && !e.firstFrame && !e.size);
		assert(quiet(r.step(std::nullopt, drawn, off)));

		// A new window of the same size: its own first frame and size.
		e = r.step(window(2, 1920, 1080), drawn, off);
		assert(e.focus == 2u && e.firstFrame == 2u && (e.size == ags_ready::WindowSize{2, 1920, 1080}));

		// Back to the first window: no second first frame; a remap gives one.
		e = r.step(window(1, 1920, 1080), drawn, off);
		assert(e.focus == 1u && !e.firstFrame && (e.size == ags_ready::WindowSize{1, 1920, 1080}));
		r.mapped(1);
		assert(!r.step(window(1, 1920, 1080), shown, off).size); // no size until its first frame
		assert(r.step(window(1, 1920, 1080), drawn, off).firstFrame == 1u);

		// The end of the stream: focus 0, then nothing.
		assert(r.step(std::nullopt, none, off).focus == 0u);
		assert(quiet(r.step(std::nullopt, drawn, off)));
	}

	// No first frame or size for an overlay or an X window that is not viewable.
	{
		Reporter r;
		Focus overlay = window(3, 800, 600);
		overlay.overlay = true;
		Events e = r.step(overlay, drawn, off);
		assert(e.focus == 3u && !e.firstFrame && !e.size);
		Focus hidden = window(4, 800, 600);
		hidden.viewable = false;
		e = r.step(hidden, drawn, off);
		assert(!e.firstFrame && !e.size);
		hidden.viewable = true;
		assert(r.step(hidden, drawn, off).firstFrame == 4u);
	}

	// Follow: no focus keeps the decision; the window's size and the drawn content are followed.
	{
		constexpr uint64_t ms = 1'000'000;
		Reporter r;
		Inputs in{true, true, 2560, 1080, 0};
		assert(!r.step(std::nullopt, none, in).followWindow);

		in.now = 0;
		Events e = r.step(window(1, 800, 600), none, in);
		assert(!e.followChanged && !e.followWindow && !e.followContent);
		in.now = 300 * ms;
		e = r.step(window(1, 800, 600), none, in);
		assert(e.followChanged && (e.followWindow == ags_follow::Target{ags_follow::Size{800, 600}}));
		assert((e.followContent == ags_follow::Size{800, 600}) && (e.drawn == ags_follow::Size{800, 600}));

		// Focus leaves: the decision holds and is still applied every pass.
		in.now = 400 * ms;
		e = r.step(std::nullopt, none, in);
		assert(!e.followChanged && (e.followWindow == ags_follow::Target{ags_follow::Size{800, 600}}) && !e.followContent);

		// A full-screen window: fullscreen at once; the content back to the screen after the hold.
		in.now = 500 * ms;
		Focus game = window(2, 2560, 1080);
		e = r.step(game, none, in);
		assert(e.followChanged && e.followWindow && !*e.followWindow && !e.followContent);
		in.now = 800 * ms;
		e = r.step(game, none, in);
		assert((e.followContent == ags_follow::Size{2560, 1080}));

		// The content buffer counts, not the window: a 1920x1080 buffer on a 2560x1080 surface.
		game.drawnW = 1920;
		in.now = 900 * ms;
		assert(!r.step(game, none, in).followContent);
		in.now = 1200 * ms;
		e = r.step(game, none, in);
		assert((e.followContent == ags_follow::Size{1920, 1080}) && (e.drawn == ags_follow::Size{1920, 1080}));
	}
	return 0;
}
