#include "ags_highlight.hpp"

#include <cerrno>
#include <cmath>
#include <cstring>
#include <memory>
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
		     !yyjson_is_arr( boxes ) || yyjson_arr_size( boxes ) > maxBoxes )
			return false;

		State next;
		if ( yyjson_arr_size( boxes ) && !size( yyjson_obj_get( root, "window" ), next.width, next.height ) )
			return false;
		size_t i, count;
		yyjson_val *item;
		yyjson_arr_foreach( boxes, i, count, item )
		{
			Rect box;
			if ( !number( item, "x", box.x ) || !number( item, "y", box.y ) ||
			     !size( item, box.width, box.height ) )
				return false;
			next.boxes.push_back( box );
		}
		out = std::move( next );
		return true;
	}

	static bool sameSocket( const char *path, const struct stat &original )
	{
		struct stat now;
		return lstat( path, &now ) == 0 && S_ISSOCK( now.st_mode ) &&
		       now.st_dev == original.st_dev && now.st_ino == original.st_ino;
	}

	Server::~Server()
	{
		if ( !path.empty() && sameSocket( path.c_str(), bound ) )
			unlink( path.c_str() );
		for ( int fd : { client, listener, poller } )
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
		if ( !*name || strlen( name ) >= sizeof( address.sun_path ) )
		{
			errno = EINVAL;
			return false;
		}
		strcpy( address.sun_path, name );
		poller = epoll_create1( EPOLL_CLOEXEC );
		listener = socket( AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0 );
		if ( poller < 0 || listener < 0 )
			return false;

		auto addr = reinterpret_cast<sockaddr *>( &address );
		if ( bind( listener, addr, sizeof( address ) ) < 0 )
		{
			struct stat old;
			if ( errno != EADDRINUSE || lstat( name, &old ) || !S_ISSOCK( old.st_mode ) || old.st_uid != geteuid() )
				return false;
			int probe = socket( AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0 );
			if ( probe < 0 )
				return false;
			bool stale = connect( probe, addr, sizeof( address ) ) < 0 && errno == ECONNREFUSED;
			close( probe );
			if ( !stale || !sameSocket( name, old ) || unlink( name ) || bind( listener, addr, sizeof( address ) ) )
				return false;
		}
		if ( lstat( name, &bound ) || !S_ISSOCK( bound.st_mode ) )
			return false;
		path = name;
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
					if ( !overflow )
						parse( line, current );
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
