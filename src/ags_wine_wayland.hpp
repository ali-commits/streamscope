// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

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

	// Which subsurface of a toplevel is its content: one with a live gamescope swapchain (the
	// game's Vulkan frames) before one without (Wine's GDI and dmabuf overlays); of two with one,
	// the newer swapchain (Wine makes a client surface per swapchain and may keep the old one
	// attached); else the largest. An equal one does not take over and an older swapchain never
	// takes it back, so two surfaces cannot flip the content every frame.
	struct Candidate
	{
		int32_t nWidth = 0;
		int32_t nHeight = 0;
		// Creation serial of the surface's live swapchain, 0 for none; a newer one is larger.
		uint64_t ulSwapchain = 0;
	};
	inline bool takes_content( Candidate surface, bool bHasContent, Candidate content )
	{
		if ( surface.nWidth <= 0 || surface.nHeight <= 0 )
			return false;
		if ( !bHasContent )
			return true;
		if ( !surface.ulSwapchain != !content.ulSwapchain )
			return surface.ulSwapchain != 0;
		if ( surface.ulSwapchain )
			return surface.ulSwapchain > content.ulSwapchain;
		return int64_t( surface.nWidth ) * surface.nHeight > int64_t( content.nWidth ) * content.nHeight;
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

	// The buffer pixels a wp_viewport source box (buffer coordinates) covers, clamped to the
	// buffer. No source box (or a bad one) is the whole buffer.
	struct Box
	{
		int32_t nX = 0;
		int32_t nY = 0;
		int32_t nWidth = 0;
		int32_t nHeight = 0;
		bool operator==( const Box & ) const = default;
		bool covers( const Box &o ) const
		{
			return nX <= o.nX && nY <= o.nY && int64_t( nX ) + nWidth >= int64_t( o.nX ) + o.nWidth && int64_t( nY ) + nHeight >= int64_t( o.nY ) + o.nHeight;
		}
	};
	inline Box source_pixels( double flX, double flY, double flWidth, double flHeight, int32_t nBufferWidth, int32_t nBufferHeight )
	{
		const Box whole{ 0, 0, nBufferWidth, nBufferHeight };
		if ( !( flWidth > 0.0 && flHeight > 0.0 ) )
			return whole;
		const double flX1 = std::clamp( std::floor( flX ), 0.0, double( nBufferWidth ) );
		const double flY1 = std::clamp( std::floor( flY ), 0.0, double( nBufferHeight ) );
		const double flX2 = std::clamp( std::ceil( flX + flWidth ), flX1, double( nBufferWidth ) );
		const double flY2 = std::clamp( std::ceil( flY + flHeight ), flY1, double( nBufferHeight ) );
		if ( flX2 <= flX1 || flY2 <= flY1 )
			return whole;
		return { int32_t( flX1 ), int32_t( flY1 ), int32_t( flX2 - flX1 ), int32_t( flY2 - flY1 ) };
	}

	// A mapped surface of a native window with a buffer, in stacking order (bottom first), at
	// its place in the toplevel (surface coordinates, the viewport's destination size).
	struct TreeSurface
	{
		Box rect;
		bool bOpaque = false;
	};

	// The surfaces that show, bottom first: one under an opaque surface that covers it is hidden.
	inline std::vector<size_t> visible_surfaces( const std::vector<TreeSurface> &surfaces )
	{
		std::vector<size_t> visible;
		for ( size_t i = 0; i < surfaces.size(); i++ )
		{
			bool bHidden = surfaces[ i ].rect.nWidth <= 0 || surfaces[ i ].rect.nHeight <= 0;
			for ( size_t j = i + 1; j < surfaces.size() && !bHidden; j++ )
				bHidden = surfaces[ j ].bOpaque && surfaces[ j ].rect.covers( surfaces[ i ].rect );
			if ( !bHidden )
				visible.push_back( i );
		}
		return visible;
	}

	// The content alone is drawn from its whole buffer, fitted by the buffer's size. That fills its
	// rectangle only when the viewport crops nothing (Wine keeps a GDI buffer larger than a shrunk
	// window and crops it) and, in a 1:1 follow window where nothing rescales, the buffer is the
	// rectangle's own size. A fitted fullscreen game scaled by a viewport stays the content alone.
	inline bool content_fills( Box source, int32_t nBufferWidth, int32_t nBufferHeight, Box rect, bool bOneToOne )
	{
		if ( !( source == Box{ 0, 0, nBufferWidth, nBufferHeight } ) )
			return false;
		return !bOneToOne || ( rect.nWidth == nBufferWidth && rect.nHeight == nBufferHeight );
	}

	// Paint the content alone, exactly like a single-surface window (scanout, copies and pacing
	// unchanged): nothing shows, or only the content shows, it covers the toplevel (a fullscreen
	// game) and its buffer fills it (content_fills). Otherwise every visible surface is a layer
	// of the window, placed by its viewport.
	inline bool content_only( const std::vector<TreeSurface> &surfaces, const std::vector<size_t> &visible, size_t nContent, Box toplevel, bool bContentFills = true )
	{
		if ( visible.empty() )
			return true;
		return visible.size() == 1 && visible[ 0 ] == nContent && surfaces[ nContent ].rect.covers( toplevel ) && bContentFills;
	}

	// At most nMax layers: the content and then the largest others, kept in stacking order.
	inline std::vector<size_t> fit_layers( const std::vector<TreeSurface> &surfaces, const std::vector<size_t> &visible, size_t nContent, size_t nMax )
	{
		if ( visible.size() <= nMax )
			return visible;
		std::vector<size_t> keep = visible;
		auto area = [&]( size_t i ) { return int64_t( surfaces[ i ].rect.nWidth ) * surfaces[ i ].rect.nHeight; };
		std::stable_sort( keep.begin(), keep.end(), [&]( size_t a, size_t b )
		{
			if ( ( a == nContent ) != ( b == nContent ) )
				return a == nContent;
			return area( a ) > area( b );
		} );
		keep.resize( nMax );
		std::sort( keep.begin(), keep.end() );
		return keep;
	}

	// A layer samples texel (output + offset) * scale. Given the window's mapping from output to
	// toplevel coordinates, the mapping that draws a surface's source box (texels) into its
	// rectangle in the toplevel.
	inline PointerMapping place_surface( PointerMapping window, Box rect, double flSrcX, double flSrcY, double flSrcWidth, double flSrcHeight )
	{
		if ( rect.nWidth <= 0 || rect.nHeight <= 0 || window.flScaleX == 0.0f || window.flScaleY == 0.0f )
			return window;
		PointerMapping m;
		m.flScaleX = float( window.flScaleX * flSrcWidth / rect.nWidth );
		m.flScaleY = float( window.flScaleY * flSrcHeight / rect.nHeight );
		m.flOffsetX = float( window.flOffsetX - rect.nX / window.flScaleX + ( m.flScaleX != 0.0f ? flSrcX / m.flScaleX : 0.0 ) );
		m.flOffsetY = float( window.flOffsetY - rect.nY / window.flScaleY + ( m.flScaleY != 0.0f ? flSrcY / m.flScaleY : 0.0 ) );
		return m;
	}

	// A native window's surfaces other than its content, keyed by a surface serial that is never
	// reused: a surface destroyed and another made at its address never share an entry.
	template <typename Surface>
	struct TreeSurfaces
	{
		std::unordered_map<uint64_t, Surface> map;
		// Destroyed in the batch of commits being handled. A destroyed surface commits nothing
		// after its gone entry, so this needs no longer memory.
		std::vector<uint64_t> gone_serials;

		// The entry a commit of this surface goes to, nullptr for a destroyed surface.
		// bNew: the surface's first commit.
		Surface *commit( uint64_t ulSerial, bool &bNew )
		{
			bNew = false;
			if ( !ulSerial || std::find( gone_serials.begin(), gone_serials.end(), ulSerial ) != gone_serials.end() )
				return nullptr;
			auto [ it, bInserted ] = map.try_emplace( ulSerial );
			bNew = bInserted;
			return &it->second;
		}

		// The surface was destroyed: its entry (and the commit it holds) goes. Returns how many.
		size_t gone( uint64_t ulSerial )
		{
			gone_serials.push_back( ulSerial );
			return map.erase( ulSerial );
		}

		// The surface lives on (it became the content, or its swapchain went): forget its buffer.
		size_t drop( uint64_t ulSerial ) { return map.erase( ulSerial ); }

		void end_batch() { gone_serials.clear(); }

		// Forgets surfaces that left the window's tree.
		void keep_only( const std::vector<uint64_t> &live )
		{
			std::erase_if( map, [&]( const auto &entry ) { return std::find( live.begin(), live.end(), entry.first ) == live.end(); } );
		}

		Surface *find( uint64_t ulSerial )
		{
			auto it = map.find( ulSerial );
			return it == map.end() ? nullptr : &it->second;
		}
		bool contains( uint64_t ulSerial ) const { return map.contains( ulSerial ); }
		size_t size() const { return map.size(); }
	};
}
