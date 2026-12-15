// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

// AGS: a Wine window presented offscreen (_WINE_ALLOW_FLIP=0 or under Wine's 1x1 dummy) shows
// its swapchain on the game's own toplevel instead of going through Xwayland, SDR or HDR.
namespace ags_offscreen {

// X property the WSI layer sets on a toplevel it shows offscreen content on. Wine keeps
// blitting the (now empty, black) offscreen window onto that toplevel; the compositor must
// take only WSI frames there, as it already does for an HDR swapchain.
inline constexpr const char *k_redirectProp = "AGS_WSI_CONTENT_REDIRECT";

// The window the layer's content replaces: the game's own toplevel, or 0 to keep upstream
// behaviour (Xwayland for SDR, the hidden window for an HDR colorspace).
inline uint32_t content_toplevel(bool enabled, bool offscreen, uint32_t ownToplevel, uint32_t window)
{
	return enabled && offscreen && ownToplevel && ownToplevel != window ? ownToplevel : 0;
}

// A commit to a window with a WSI override that is not for the WSI surface is dropped.
inline bool only_wsi_frames(bool hadNonSRGBColorSpace, bool redirected)
{
	return hadNonSRGBColorSpace || redirected;
}

} // namespace ags_offscreen
