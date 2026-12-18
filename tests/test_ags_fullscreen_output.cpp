// SPDX-License-Identifier: MIT
#include "../src/ags_fullscreen_output.hpp"

#include <cassert>

int main()
{
	using ags_fullscreen_output::pick;
	const std::vector<std::string> names{"DP-5", "DP-4"};
	const std::vector<std::string> order{"DP-4", "DP-5"};
	// The desktop's primary wins over the order outputs were announced in.
	assert(pick("", order, names) == 1);
	// -O wins, in its own order, skipping names that are not connected.
	assert(pick("DP-5", order, names) == 0);
	assert(pick("HDMI-A-1,DP-5,DP-4", order, names) == 0);
	assert(pick("HDMI-A-1", order, names) == 1);
	assert(pick(",,DP-5,", order, names) == 0);
	// An order naming a gone output falls through to the next one.
	assert(pick("", {"HDMI-A-1", "DP-5"}, names) == 0);
	// No -O match and no order: the compositor chooses.
	assert(pick("", {}, names) == -1);
	assert(pick("HDMI-A-1", {}, names) == -1);
	assert(pick("", order, {}) == -1);
	// Outputs whose name has not arrived yet never match.
	assert(pick("", {""}, {"", "DP-4"}) == -1);
}
