#include "ags_highlight.hpp"

#include <algorithm>
#include <cmath>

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

	// Only a whole-pixel move of an unclipped box preserves the raster.
	std::optional<Shift> translation( Rect before, Rect after, int width, int height )
	{
		const double pad = 7 * std::max( 0.75, height / 1080.0 );
		auto fits = [&]( Rect r ) {
			return r.x >= pad && r.y >= pad && r.x + r.width + pad <= width && r.y + r.height + pad <= height;
		};
		if ( before.width != after.width || before.height != after.height || !fits( before ) || !fits( after ) )
			return std::nullopt;
		const double dx = after.x - before.x, dy = after.y - before.y;
		if ( std::abs( dx - std::round( dx ) ) > 1e-6 || std::abs( dy - std::round( dy ) ) > 1e-6 )
			return std::nullopt;
		return Shift{ int( std::round( dx ) ), int( std::round( dy ) ) };
	}

	// Signed distance to the rounded edge in texture pixels. Skip the hollow
	// centre of each scanline, so work grows with the outline's perimeter.
	static void outline( Bitmap &image, Rect box, double unit )
	{
		const double scale = image.scale;
		const double halfW = box.width * scale / 2, halfH = box.height * scale / 2;
		const double cx = ( box.x - image.x ) * scale + halfW;
		const double cy = ( box.y - image.y ) * scale + halfH;
		const double radius = std::min( { halfW, halfH, 8 * unit * scale } );
		const double stroke = std::max( 0.65, unit * scale );
		const double pad = 6 * stroke + 1;
		const int left = std::max( 0, int( std::floor( cx - halfW - pad ) ) );
		const int right = std::min( image.width, int( std::ceil( cx + halfW + pad ) ) );
		const int top = std::max( 0, int( std::floor( cy - halfH - pad ) ) );
		const int bottom = std::min( image.height, int( std::ceil( cy + halfH + pad ) ) );
		for ( int y = top; y < bottom; ++y )
		{
			const double dy = std::abs( y + 0.5 - cy ) - halfH + radius;
			for ( int x = left; x < right; ++x )
			{
				const double dx = std::abs( x + 0.5 - cx ) - halfW + radius;
				if ( dy < -pad && dx < -pad )
				{
					x = std::max( x, int( cx + halfW - radius - pad ) - 1 );
					continue;
				}
				const double d = std::abs( ( dx > 0 && dy > 0 ? std::sqrt( dx*dx + dy*dy ) : std::max( dx, dy ) ) - radius );
				if ( d >= 6 * stroke )
					continue;
				const double light = std::clamp( 1.25 * stroke + 0.5 - d, 0.0, 1.0 );
				const double dark = ( 1 - light ) * 0.9 * std::clamp( 2.5 * stroke + 0.5 - d, 0.0, 1.0 );
				const double glow = ( 1 - light - dark ) * 0.5 * ( 1 - d / (6 * stroke) );
				const auto channel = [&]( int a, int b, int c ) { return uint32_t( a*light + b*dark + c*glow + 0.5 ); };
				const uint32_t pixel = channel(255,255,255) << 24 | channel(140,4,50) << 16 |
					channel(240,23,204) << 8 | channel(255,41,255);
				auto &dst = image.pixels[y * image.width + x];
				dst = std::max( dst, pixel );
			}
		}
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
			// Limit offscreen extents before converting to integer pixel bounds.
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

		// Crop to the outlines and bound memory even for widely separated boxes.
		Bitmap image = {};
		image.x = std::max( 0, int( std::floor( left ) ) );
		image.y = std::max( 0, int( std::floor( top ) ) );
		int w = std::min( width, int( std::ceil( right ) ) ) - image.x;
		int h = std::min( height, int( std::ceil( bottom ) ) ) - image.y;
		image.scale = std::min( { 1.0, 1920.0 / w, 1080.0 / h } );
		image.width = std::min( 1920, int( std::ceil( w * image.scale ) ) );
		image.height = std::min( 1080, int( std::ceil( h * image.scale ) ) );
		image.pixels.resize( image.width * image.height );
		for ( Rect box : visible )
			outline( image, box, unit );
		return image;
	}
}
