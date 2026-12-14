// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <cstdlib>

// AGS: whether Streamscope's own vblank clock (-r, the nested refresh) overrides the host's.
// A nested rate within 1 Hz of the host's real refresh follows the host's vblank instead: two
// free-running clocks a few mHz apart drift through each other, and while the phase is bad a
// FIFO game locks to every other refresh for tens of seconds (seen with Rayman on GNOME at
// 60.001 Hz against -r 60). A really different rate (a 30 Hz cap on a 60 Hz screen) keeps its own clock.
namespace ags_rate
{
	inline bool override_host( bool bIndependentRefresh, int32_t nNestedmHz, int32_t nHostmHz )
	{
		if ( !bIndependentRefresh || nNestedmHz == 0 )
			return false;
		if ( nHostmHz <= 0 )
			return true; // the host's rate is not known yet
		return std::abs( nNestedmHz - nHostmHz ) > 1000;
	}
}
