// SPDX-License-Identifier: MIT
#include "../src/ags_ready.hpp"

#include <cassert>

int main()
{
	using namespace ags_ready;
	SizeReporter r;

	// No focus window (Tomb Raider's hidden surface at start, a stream's end): nothing, no state.
	assert(!r.due(std::nullopt));
	assert(!r.last);

	// Empty sizes say nothing.
	assert(!r.due(WindowSize{1, 0, 1080}));
	assert(!r.due(WindowSize{1, 2560, -1}));

	// One event per new size of a window, again for a new window of the same size.
	assert(r.due(WindowSize{1, 2560, 1080}));
	assert(!r.due(WindowSize{1, 2560, 1080}));
	assert(!r.due(std::nullopt));
	assert(!r.due(WindowSize{1, 2560, 1080}));
	assert(r.due(WindowSize{1, 1920, 1080}));
	assert(r.due(WindowSize{2, 1920, 1080}));
	return 0;
}
