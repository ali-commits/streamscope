// SPDX-License-Identifier: MIT
#include "../src/ags_offscreen_redirect.hpp"
#include <cassert>
#include <cstring>
int main()
{
	using namespace ags_offscreen;
	assert(content_toplevel(true, true, 0x200, 0x100) == 0x200);   // offscreen child: shown on the toplevel
	assert(content_toplevel(false, true, 0x200, 0x100) == 0);      // AGS_WSI_OFFSCREEN_TOPLEVEL=0
	assert(content_toplevel(true, false, 0x200, 0x100) == 0);      // not offscreen
	assert(content_toplevel(true, true, 0, 0x100) == 0);           // own toplevel not found
	assert(content_toplevel(true, true, 0x100, 0x100) == 0);       // already the toplevel
	assert(!only_wsi_frames(false, false));                        // plain SDR window keeps Xwayland commits
	assert(only_wsi_frames(true, false));                          // HDR swapchain, as upstream
	assert(only_wsi_frames(false, true));                          // redirected toplevel drops Wine's blits
	assert(std::strcmp(k_redirectProp, "AGS_WSI_CONTENT_REDIRECT") == 0);
}
