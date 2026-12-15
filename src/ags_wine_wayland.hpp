// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <cstring>

// AGS: native Wayland clients, chiefly Wine's Wayland driver (winewayland.drv).
// Wine needs wl_subcompositor and wp_viewporter, and draws a game's GL or Vulkan frames into a
// client-area subsurface of its xdg_toplevel, which only carries a GDI shm buffer.
namespace ags_wine_wayland
{
	// Xwayland turns on its resolution-change emulation when it sees wp_viewporter, which would
	// change how X11 games behave, so Xwayland clients never see it.
	inline bool expose_global( const char *pInterface, bool bXwaylandClient )
	{
		return !( bXwaylandClient && std::strcmp( pInterface, "wp_viewporter" ) == 0 );
	}

	// Which subsurface of a toplevel is its content: the largest committed one. An equal one does
	// not take over, so two surfaces of the same size cannot flip the content every frame.
	inline bool takes_content( int32_t nWidth, int32_t nHeight, bool bHasContent, int32_t nContentWidth, int32_t nContentHeight )
	{
		if ( nWidth <= 0 || nHeight <= 0 )
			return false;
		if ( !bHasContent )
			return true;
		return int64_t( nWidth ) * nHeight > int64_t( nContentWidth ) * nContentHeight;
	}

	// The toplevel's own commits only show while it has no content surface: Wine's GDI picture
	// under a game is black, and would alternate with the game's frames.
	inline bool drop_toplevel_commit( bool bHasContent, bool bForContent )
	{
		return bHasContent && !bForContent;
	}

	// The size a toplevel is asked for: the nested size when it wants to fill the output
	// (fullscreen or maximized, the first configure included), otherwise its own choice (0x0).
	struct Size
	{
		int32_t nWidth = 0;
		int32_t nHeight = 0;
		bool operator==( const Size & ) const = default;
	};
	inline Size toplevel_size( bool bFill, int32_t nNestedWidth, int32_t nNestedHeight )
	{
		if ( !bFill || nNestedWidth <= 0 || nNestedHeight <= 0 )
			return {};
		return { nNestedWidth, nNestedHeight };
	}
}
