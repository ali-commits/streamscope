#include "ags_cursor.hpp"
#include <cstdlib>

int main()
{
	using ags_cursor::ImageGeometry;
	const ImageGeometry image{ 48, 64, 8, 12 };
	if ( ags_cursor::ScaleImage( image, 1.0f ) != image )
		return EXIT_FAILURE;
	if ( ags_cursor::ScaleImage( image, 1.5f ) != ImageGeometry{ 72, 96, 12, 18 } )
		return EXIT_FAILURE;
	if ( ags_cursor::ScaleImage( image, 2.1f ) )
		return EXIT_FAILURE;

	using ags_cursor::Size;
	// A 1920 child centred in a 2412 toplevel: the cursor uses the buffer, offset 246 at scale 1.
	const Size child = ags_cursor::CursorSourceSize( { 2412, 1080 }, Size{ 1920, 1080 } );
	if ( child != Size{ 1920, 1080 } || ( 2412 - child.width ) / 2 != 246 )
		return EXIT_FAILURE;
	// A 4K swapchain on a 1280x800 window keeps the window geometry.
	if ( ags_cursor::CursorSourceSize( { 1280, 800 }, Size{ 3840, 2160 } ) != Size{ 1280, 800 } )
		return EXIT_FAILURE;
	// Larger in one dimension only also keeps the geometry.
	if ( ags_cursor::CursorSourceSize( { 1280, 800 }, Size{ 1280, 802 } ) != Size{ 1280, 800 } )
		return EXIT_FAILURE;
	if ( ags_cursor::CursorSourceSize( { 1280, 800 }, Size{ 1280, 800 } ) != Size{ 1280, 800 } )
		return EXIT_FAILURE;
	if ( ags_cursor::CursorSourceSize( { 1280, 800 }, std::nullopt ) != Size{ 1280, 800 } )
		return EXIT_FAILURE;
	return EXIT_SUCCESS;
}
