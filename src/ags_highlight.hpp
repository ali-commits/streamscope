#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <sys/stat.h>

namespace ags_highlight
{
	struct Rect
	{
		double x, y, width, height;
		bool operator==( const Rect & ) const = default;
	};

	// The base transform maps output pixels to source pixels. Invert it
	// before any overlay can overwrite it or a native tree can split it.
	inline Rect paintedRect( double width, double height, double offsetX, double offsetY, double scaleX, double scaleY )
	{
		return { -offsetX, -offsetY, width / scaleX, height / scaleY };
	}

	struct State
	{
		double width = 0, height = 0;
		std::vector<Rect> boxes;
		std::optional<Rect> client;
		std::optional<Rect> surface( int w, int h ) const;
		Rect outer( Rect painted, Rect source ) const;
		bool operator==( const State & ) const = default;
		Rect map( Rect window, Rect box ) const;
		bool mismatch( Rect window ) const;
	};

	bool parse( std::string_view line, State &out );

	// One level-triggered descriptor for the compositor's waiter.
	class Server
	{
	public:
		Server() = default;
		Server( const Server & ) = delete;
		~Server();
		bool start( const char *path );
		int fd() const { return poller; }
		bool dispatch();
		bool focus( uint64_t seq );
		bool matches( int w, int h ) const { return current.surface( w, h ).has_value(); }
		const State &state() const { return current; }

	private:
		bool watch( int fd );
		void replace( int fd );
		int directory = -1, poller = -1, listener = -1, client = -1;
		std::string path, line;
		struct stat bound = {};
		bool overflow = false;
		uint64_t focusSeq = 0;
		State current;
	};

	// A held base belongs to one PipeWire subscription and app filter.
	struct Capture
	{
		uint64_t generation, app;
		int width, height;
		bool matches( uint64_t stream, uint64_t filter ) const { return generation == stream && app == filter; }
		void refit( int w, int h, float &sx, float &sy, float &x, float &y ) const
		{
			sx *= float( width ) / w;
			sy *= float( height ) / h;
			x *= float( w ) / width;
			y *= float( h ) / height;
		}
	};

	struct Shift { int x, y; };
	std::optional<Shift> translation( Rect before, Rect after, int width, int height );

	struct Bitmap
	{
		int x, y, width, height;
		double scale;
		std::vector<uint32_t> pixels;
	};
	Bitmap render( const State &state, Rect window, int width, int height );
}
