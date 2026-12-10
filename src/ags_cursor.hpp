#pragma once

#include <cmath>
#include <cstdint>
#include <optional>

// AGS: the cursor apart from the picture.
// The host passes AGS_CURSOR_FD, a SOCK_SEQPACKET socket, and sets the root property
// AGS_CURSOR_APART to 1 while its receiver draws the cursor. Streamscope then leaves the
// cursor out of the PipeWire picture and writes one record per change on the socket:
// the image when it changes and the position when it moves. Writes never block; a full
// socket drops the record and the next vblank sends the current state again.
namespace ags_cursor
{
	// Larger images stay in the picture; a record must fit one socket buffer.
	constexpr int k_nMaxSide = 128;

	struct ImageGeometry
	{
		int width, height, hotX, hotY;
		bool operator==( const ImageGeometry & ) const = default;
	};

	inline std::optional<ImageGeometry> ScaleImage( const ImageGeometry &image, float scale )
	{
		const int width = std::lround( image.width * scale );
		const int height = std::lround( image.height * scale );
		if ( width < 1 || height < 1 || width > k_nMaxSide || height > k_nMaxSide )
			return {};
		return ImageGeometry{ width, height,
			(int)std::lround( image.hotX * scale ), (int)std::lround( image.hotY * scale ) };
	}

	struct Size
	{
		int32_t width, height;
		bool operator==( const Size & ) const = default;
	};

	// The size the cursor maps the focus window's pointer from. paint_window centres a
	// committed buffer smaller than the window (a bypassed child in a root-sized toplevel)
	// at its own size, so the cursor follows it. A larger buffer (Halo Infinite's 4K
	// swapchain on a 720p window) is scaled into the window, and the pointer stays in
	// window coordinates, so the window geometry stays.
	inline Size CursorSourceSize( Size geometry, std::optional<Size> committed )
	{
		if ( committed && committed->width <= geometry.width && committed->height <= geometry.height )
			return *committed;
		return geometry;
	}

	struct State
	{
		uint64_t ulSerial = 0;
		bool bVisible = false;
		// Hotspot position in picture pixels.
		int32_t nX = 0, nY = 0;
		uint32_t uOutputWidth = 0, uOutputHeight = 0;
		// Image, premultiplied ARGB32, only read when visible and its serial was not sent.
		int nWidth = 0, nHeight = 0, nHotX = 0, nHotY = 0;
		const uint32_t *pPixels = nullptr;
	};

	// Takes AGS_CURSOR_FD out of the environment before any child starts.
	void Init();
	bool Available();
	void SetRequested( bool bRequested );
	bool Requested();
	void Publish( const State &state, uint64_t ulNowNs );
}
