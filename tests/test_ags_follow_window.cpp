// SPDX-License-Identifier: MIT
#include "../src/ags_follow_window.hpp"

#include <cassert>

int main()
{
	using namespace ags_follow;
	constexpr uint32_t W = 3840, H = 2160;
	constexpr uint64_t ms = 1'000'000;

	// Size rule: covering (within 1/32), fullscreen flag, small, larger than the screen.
	assert(!classify({W, H, false}, W, H));
	assert(!classify({W - W / 32, H - H / 32, false}, W, H));
	assert((classify({W - W / 32 - 1, H, false}, W, H) == Size{W - W / 32 - 1, H}));
	assert(!classify({800, 600, true}, W, H));
	assert((classify({800, 600, false}, W, H) == Size{800, 600}));
	assert((classify({5000, 600, false}, W, H) == Size{W, 600}));

	// 150 % (180/120): logical sizes are whole numbers on multiples of 3.
	assert(exact_physical(800, 180) == 801);
	assert(exact_physical(801, 180) == 801);
	assert(exact_physical(799, 120) == 799);
	assert(exact_physical(1000, 150) == 1000);
	assert(exact_physical(1001, 150) == 1005);
	assert(exact_physical(7, 0) == 7);

	// A small window: windowed only after it held 300 ms.
	Follower f;
	assert(!f.update(Window{800, 600, false}, W, H, 0));
	assert(!f.decided);
	assert(!f.update(Window{800, 600, false}, W, H, 299 * ms));
	assert(f.update(Window{800, 600, false}, W, H, 300 * ms));
	assert((f.current == Size{800, 600}));
	assert(!f.update(Window{800, 600, false}, W, H, 400 * ms));

	// The launcher closes (no focus), the game opens full screen a moment later: fullscreen at once.
	assert(!f.update(std::nullopt, W, H, 500 * ms));
	assert(f.update(Window{W, H, false}, W, H, 550 * ms));
	assert(!f.current);

	// A small window for less than 300 ms between full-screen ones never switches.
	assert(!f.update(Window{640, 480, false}, W, H, 600 * ms));
	assert(!f.update(Window{W, H, false}, W, H, 700 * ms));
	assert(!f.update(Window{640, 480, false}, W, H, 800 * ms));
	assert(!f.update(Window{640, 480, false}, W, H, 1099 * ms));
	assert(f.update(Window{640, 480, false}, W, H, 1100 * ms));

	// A new small size restarts the hold; a tiny helper window keeps the state.
	assert(!f.update(Window{1024, 768, false}, W, H, 1200 * ms));
	assert(!f.update(Window{1024, 700, false}, W, H, 1400 * ms));
	assert(!f.update(Window{1024, 700, false}, W, H, 1600 * ms));
	assert(!f.update(Window{1, 1, false}, W, H, 1700 * ms));
	assert(!f.update(Window{1024, 700, false}, W, H, 1800 * ms));
	assert(f.update(Window{1024, 700, false}, W, H, 2100 * ms));
	assert((f.current == Size{1024, 700}));

	// The game asks for fullscreen on a small window: fullscreen at once.
	assert(f.update(Window{1024, 700, true}, W, H, 2200 * ms));
	assert(!f.current);
}
