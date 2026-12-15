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
	// change how X11 games behave, so Xwayland clients see neither of the globals added for Wine.
	inline bool expose_global( const char *pInterface, bool bXwaylandClient )
	{
		return !( bXwaylandClient && ( std::strcmp( pInterface, "wp_viewporter" ) == 0 || std::strcmp( pInterface, "wl_subcompositor" ) == 0 ) );
	}

	// Which subsurface of a toplevel is its content: one with a gamescope swapchain (the game's
	// Vulkan frames) before one without (Wine's GDI and dmabuf overlays), then the largest. An
	// equal one does not take over, so two such surfaces cannot flip the content every frame.
	struct Candidate
	{
		int32_t nWidth = 0;
		int32_t nHeight = 0;
		bool bSwapchain = false;
	};
	inline bool takes_content( Candidate surface, bool bHasContent, Candidate content )
	{
		if ( surface.nWidth <= 0 || surface.nHeight <= 0 )
			return false;
		if ( !bHasContent )
			return true;
		if ( surface.bSwapchain != content.bSwapchain )
			return surface.bSwapchain;
		return int64_t( surface.nWidth ) * surface.nHeight > int64_t( content.nWidth ) * content.nHeight;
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

	// The pointer maps output coordinates to the painted buffer as (output + offset) * scale.
	// A native window paints its content subsurface's buffer, which sits at (nX, nY) in the
	// toplevel at nSurfaceWidth x nSurfaceHeight (a viewport can scale it); pointer events go to
	// the toplevel, so extend the mapping from buffer to toplevel coordinates.
	struct PointerMapping
	{
		float flScaleX = 1.0f;
		float flScaleY = 1.0f;
		float flOffsetX = 0.0f;
		float flOffsetY = 0.0f;
	};
	struct ContentRect
	{
		int32_t nX = 0;
		int32_t nY = 0;
		int32_t nSurfaceWidth = 0;
		int32_t nSurfaceHeight = 0;
		int32_t nBufferWidth = 0;
		int32_t nBufferHeight = 0;
		bool valid() const { return nSurfaceWidth > 0 && nSurfaceHeight > 0 && nBufferWidth > 0 && nBufferHeight > 0; }
	};
	inline PointerMapping buffer_to_toplevel( PointerMapping m, const ContentRect &c )
	{
		if ( !c.valid() || m.flScaleX == 0.0f || m.flScaleY == 0.0f )
			return m;
		m.flScaleX *= float( c.nSurfaceWidth ) / c.nBufferWidth;
		m.flScaleY *= float( c.nSurfaceHeight ) / c.nBufferHeight;
		m.flOffsetX += c.nX / m.flScaleX;
		m.flOffsetY += c.nY / m.flScaleY;
		return m;
	}

	// The cursor's toplevel position in the content buffer, where it is drawn.
	inline int32_t toplevel_to_buffer( int32_t nValue, int32_t nPos, int32_t nSurfaceSize, int32_t nBufferSize )
	{
		if ( nSurfaceSize <= 0 || nBufferSize <= 0 )
			return nValue;
		return int32_t( int64_t( nValue - nPos ) * nBufferSize / nSurfaceSize );
	}
}
