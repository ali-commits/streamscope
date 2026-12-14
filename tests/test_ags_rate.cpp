// SPDX-License-Identifier: MIT
#include "../src/ags_rate.hpp"
#include <cassert>
int main()
{
	using ags_rate::override_host;
	assert(!override_host(true, 0, 60001));          // no -r: the host decides
	assert(!override_host(false, 60000, 30000));     // backend without its own clock
	assert(!override_host(true, 60000, 60001));      // -r 60 on a 60.001 Hz host: follow the host
	assert(!override_host(true, 60000, 59940));      // 59.94 Hz host: within 1 Hz, follow
	assert(override_host(true, 30000, 60000));       // a 30 Hz cap keeps its own clock
	assert(override_host(true, 60000, 144000));      // 60 on a 144 Hz screen keeps its own clock
	assert(override_host(true, 60000, 0));           // host rate not known yet
}
