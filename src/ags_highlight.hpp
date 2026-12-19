#pragma once

#include <cstdint>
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

	struct State
	{
		double width = 0, height = 0;
		std::vector<Rect> boxes;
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
		bool start( const char *managed, const char *path );
		int fd() const { return poller; }
		bool dispatch();
		const State &state() const { return current; }

	private:
		bool watch( int fd );
		void replace( int fd );
		int directory = -1, poller = -1, listener = -1, client = -1;
		std::string path, line;
		struct stat bound = {};
		bool overflow = false;
		State current;
	};

	struct Bitmap
	{
		int x, y, width, height;
		double scale;
		std::vector<uint32_t> pixels;
	};
	Bitmap render( const State &state, Rect window, int width, int height );
}
