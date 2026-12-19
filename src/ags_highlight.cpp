#include "ags_highlight.hpp"

#include <cerrno>
#include <cmath>
#include <cstring>
#include <memory>
#include <fcntl.h>
#include <linux/openat2.h>
#include <sys/syscall.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <yyjson.h>

namespace ags_highlight
{
	constexpr size_t maxLine = 65536, maxBoxes = 32;

	static bool number( yyjson_val *object, const char *key, double &value )
	{
		auto field = yyjson_obj_get( object, key );
		value = yyjson_get_num( field );
		return yyjson_is_num( field ) && std::abs( value ) <= 1000000;
	}

	static bool size( yyjson_val *object, double &width, double &height )
	{
		return number( object, "width", width ) && width >= 1 &&
		       number( object, "height", height ) && height >= 1;
	}

	std::optional<Rect> State::surface( int w, int h ) const
	{
		if ( !boxes.empty() )
		{
			if ( width == w && height == h )
				return Rect{ 0, 0, width, height };
			if ( client && client->width == w && client->height == h )
				return client;
			if ( w <= 0 || h <= 0 || width <= 0 || height <= 0 )
				return std::nullopt;

			// A decorated X11 surface can include the menu above the client.
			if ( client && w == client->width && h > client->height && h <= client->height + client->y )
				return Rect{ client->x, client->y + client->height - h, double(w), double(h) };

			// Allow half a percent for rounding at fractional scales. Use
			// the closest source aspect so a scaled client keeps its offset.
			auto error = [w, h]( double sw, double sh ) {
				return std::abs( ( w * sh ) / ( h * sw ) - 1.0 );
			};
			const double outerError = error( width, height );
			const double clientError = client ? error( client->width, client->height ) : 1.0;
			if ( clientError < outerError && clientError <= 0.005 )
				return client;
			if ( outerError <= 0.005 )
				return Rect{ 0, 0, width, height };
		}
		return std::nullopt;
	}

	Rect State::outer( Rect painted, Rect source ) const
	{
		const double sx = painted.width / source.width, sy = painted.height / source.height;
		return { painted.x - source.x * sx, painted.y - source.y * sy, width * sx, height * sy };
	}

	bool parse( std::string_view line, State &out )
	{
		if ( line.empty() || line.size() > maxLine )
			return false;
		std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> doc(
			yyjson_read( line.data(), line.size(), 0 ), yyjson_doc_free );
		if ( !doc )
			return false;
		auto root = yyjson_doc_get_root( doc.get() );
		auto version = yyjson_obj_get( root, "version" );
		auto boxes = yyjson_obj_get( root, "boxes" );
		if ( !yyjson_is_uint( version ) || yyjson_get_uint( version ) != 1 ||
		     !yyjson_is_arr( boxes ) )
			return false;

		State next;
		if ( yyjson_arr_size( boxes ) && !size( yyjson_obj_get( root, "window" ), next.width, next.height ) )
			return false;
		Rect area;
		auto client = yyjson_obj_get( yyjson_obj_get( root, "window" ), "client" );
		if ( number( client, "x", area.x ) && number( client, "y", area.y ) && size( client, area.width, area.height ) )
			next.client = area;
		size_t i, count;
		yyjson_val *item;
		yyjson_arr_foreach( boxes, i, count, item )
		{
			Rect box;
			if ( !number( item, "x", box.x ) || !number( item, "y", box.y ) ||
			     !size( item, box.width, box.height ) )
				continue;
			next.boxes.push_back( box );
			if ( next.boxes.size() == maxBoxes )
				break;
		}
		out = std::move( next );
		return true;
	}

	static bool sameSocket( int directory, const char *path, const struct stat &original )
	{
		struct stat now;
		return fstatat( directory, path, &now, AT_SYMLINK_NOFOLLOW ) == 0 && S_ISSOCK( now.st_mode ) &&
		       now.st_dev == original.st_dev && now.st_ino == original.st_ino;
	}

	Server::~Server()
	{
		if ( !path.empty() && sameSocket( directory, path.c_str(), bound ) )
			unlinkat( directory, path.c_str(), 0 );
		for ( int fd : { client, listener, poller, directory } )
			if ( fd >= 0 )
				close( fd );
	}

	bool Server::watch( int fd )
	{
		epoll_event event = { .events = EPOLLIN, .data = { .fd = fd } };
		return epoll_ctl( poller, EPOLL_CTL_ADD, fd, &event ) == 0;
	}

	bool Server::start( const char *name )
	{
		sockaddr_un address = {};
		address.sun_family = AF_UNIX;
		if ( !name || !*name || strlen( name ) >= sizeof( address.sun_path ) )
		{
			errno = EINVAL;
			return false;
		}
		// MyGS creates the session directory. Pin it for lookup, bind and cleanup.
		const std::string full( name );
		const auto slash = full.rfind( '/' );
		const auto parent = slash == std::string::npos ? "./" : full.substr( 0, slash + 1 );
		const auto leaf = full.substr( slash + 1 );
		const open_how how = { .flags = O_PATH | O_DIRECTORY | O_CLOEXEC, .mode = 0, .resolve = RESOLVE_NO_SYMLINKS };
		directory = syscall( SYS_openat2, AT_FDCWD, parent.c_str(), &how, sizeof( how ) );
		struct stat dir;
		if ( directory < 0 || fstat( directory, &dir ) )
			return false;
		if ( dir.st_uid != geteuid() || ( dir.st_mode & 07777 ) != 0700 || leaf.empty() || leaf == "." || leaf == ".." )
		{
			errno = EACCES;
			return false;
		}
		const std::string pinned = "/proc/self/fd/" + std::to_string( directory ) + "/" + leaf;
		if ( pinned.size() >= sizeof( address.sun_path ) )
		{
			errno = ENAMETOOLONG;
			return false;
		}
		strcpy( address.sun_path, pinned.c_str() );
		poller = epoll_create1( EPOLL_CLOEXEC );
		listener = socket( AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0 );
		if ( poller < 0 || listener < 0 || fchmod( listener, 0600 ) )
			return false;

		auto addr = reinterpret_cast<sockaddr *>( &address );
		if ( bind( listener, addr, sizeof( address ) ) < 0 )
		{
			struct stat old;
			if ( errno != EADDRINUSE || fstatat( directory, leaf.c_str(), &old, AT_SYMLINK_NOFOLLOW ) || !S_ISSOCK( old.st_mode ) || old.st_uid != geteuid() )
				return false;
			int probe = socket( AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0 );
			if ( probe < 0 )
				return false;
			bool stale = connect( probe, addr, sizeof( address ) ) < 0 && errno == ECONNREFUSED;
			close( probe );
			if ( !stale || !sameSocket( directory, leaf.c_str(), old ) || unlinkat( directory, leaf.c_str(), 0 ) || bind( listener, addr, sizeof( address ) ) )
				return false;
		}
		if ( fstatat( directory, leaf.c_str(), &bound, AT_SYMLINK_NOFOLLOW ) || !S_ISSOCK( bound.st_mode ) )
			return false;
		path = leaf;
		if ( bound.st_uid != geteuid() || ( bound.st_mode & 07777 ) != 0600 )
		{
			errno = EACCES;
			return false;
		}
		return listen( listener, 4 ) == 0 && watch( listener );
	}

	void Server::replace( int fd )
	{
		if ( client >= 0 )
			close( client );
		client = fd;
		line.clear();
		overflow = false;
		current = {};
	}

	// Focus and socket reads race. Repaint from the last complete message.
	bool Server::focus( uint64_t seq )
	{
		if ( focusSeq == seq )
			return false;
		focusSeq = seq;
		return !current.boxes.empty();
	}

	bool Server::dispatch()
	{
		State before = current;
		epoll_event events[2];
		int count = epoll_wait( poller, events, 2, 0 );
		for ( int i = 0; i < count; ++i )
		{
			int fd = events[i].data.fd;
			if ( fd == listener )
			{
				int next = accept4( listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC );
				if ( next >= 0 )
				{
					if ( watch( next ) )
						replace( next );
					else
						close( next );
				}
				continue;
			}
			if ( fd != client )
				continue;
			// Bound work per compositor pass, including for a writer that never stops.
			char buffer[8192];
			ssize_t n = read( fd, buffer, sizeof( buffer ) );
			if ( n == 0 || ( n < 0 && errno != EINTR && errno != EAGAIN ) )
				replace( -1 );
			for ( ssize_t j = 0; j < n; ++j )
			{
				if ( buffer[j] == '\n' )
				{
					if ( overflow || !parse( line, current ) )
						current = {};
					line.clear();
					overflow = false;
				}
				else if ( line.size() < maxLine )
					line += buffer[j];
				else
					overflow = true;
			}
		}
		return current != before;
	}
}
