#include "ags_highlight.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <cairo.h>

namespace ags_highlight
{
	Rect State::map( Rect window, Rect box ) const
	{
		double sx = window.width / width, sy = window.height / height;
		return { window.x + box.x * sx, window.y + box.y * sy, box.width * sx, box.height * sy };
	}

	bool State::mismatch( Rect window ) const
	{
		double ratio = window.width * height / ( window.height * width );
		return ratio > 2 || ratio < 0.5;
	}

	Bitmap render( const State &state, Rect window, int width, int height )
	{
		const double unit = std::max( 0.75, height / 1080.0 );
		const double pad = 7 * unit;
		double left = width, top = height, right = 0, bottom = 0;
		std::vector<Rect> visible;
		for ( Rect box : state.boxes )
		{
			Rect r = state.map( window, box );
			if ( r.x - pad >= width || r.y - pad >= height ||
			     r.x + r.width + pad <= 0 || r.y + r.height + pad <= 0 )
				continue;
			// Keep extreme offscreen edges outside Cairo's visible clip.
			double x = std::max( -2.0 * width, r.x ), y = std::max( -2.0 * height, r.y );
			double x2 = std::min( 3.0 * width, r.x + r.width ), y2 = std::min( 3.0 * height, r.y + r.height );
			visible.push_back( { x, y, x2 - x, y2 - y } );
			left = std::min( left, x - pad );
			top = std::min( top, y - pad );
			right = std::max( right, x2 + pad );
			bottom = std::max( bottom, y2 + pad );
		}
		if ( visible.empty() )
			return {};

		// Crop to the outlines. Even widely separated boxes must fit the Vulkan upload buffer.
		Bitmap image = {};
		image.x = std::max( 0, int( std::floor( left ) ) );
		image.y = std::max( 0, int( std::floor( top ) ) );
		int w = std::min( width, int( std::ceil( right ) ) ) - image.x;
		int h = std::min( height, int( std::ceil( bottom ) ) ) - image.y;
		image.scale = std::min( { 1.0, 1920.0 / w, 1080.0 / h } );
		image.width = std::min( 1920, int( std::ceil( w * image.scale ) ) );
		image.height = std::min( 1080, int( std::ceil( h * image.scale ) ) );
		image.pixels.resize( image.width * image.height );
		auto surface = cairo_image_surface_create_for_data( reinterpret_cast<unsigned char *>( image.pixels.data() ),
			CAIRO_FORMAT_ARGB32, image.width, image.height, image.width * 4 );
		auto cr = cairo_create( surface );
		cairo_scale( cr, image.scale, image.scale );
		cairo_translate( cr, -image.x, -image.y );
		for ( auto [x, y, w, h] : visible )
		{
			double r = std::min( { 8 * unit, w / 2, h / 2 } );
			constexpr double q = std::numbers::pi / 2;
			cairo_arc( cr, x + w - r, y + r, r, -q, 0 );
			cairo_arc( cr, x + w - r, y + h - r, r, 0, q );
			cairo_arc( cr, x + r, y + h - r, r, q, 2*q );
			cairo_arc( cr, x + r, y + r, r, 2*q, 3*q );
			cairo_close_path( cr );
			for ( int i = 6; i >= 3; --i )
			{
				cairo_set_source_rgba( cr, 0.2, 0.8, 1, 0.035 * (7 - i) );
				cairo_set_line_width( cr, 2 * i * unit );
				cairo_stroke_preserve( cr );
			}
			cairo_set_source_rgba( cr, 0.015, 0.09, 0.16, 0.85 );
			cairo_set_line_width( cr, 5 * unit );
			cairo_stroke_preserve( cr );
			cairo_set_source_rgb( cr, 0.55, 0.94, 1 );
			cairo_set_line_width( cr, 2.5 * unit );
			cairo_stroke( cr );
		}
		cairo_destroy( cr );
		cairo_surface_destroy( surface );
		return image;
	}
}
