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
	return EXIT_SUCCESS;
}
