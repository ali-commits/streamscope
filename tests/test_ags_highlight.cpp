#undef NDEBUG
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include "../src/ags_highlight.hpp"

using namespace ags_highlight;

static const std::string box = R"({"kind":"future","x":10,"y":20,"width":60,"height":30})";
static const std::string prefix = R"({"version":1,"extra":true,"window":{"width":100,"height":80},"boxes":[)";
static const std::string valid = prefix + box + "]}";
static const std::string clearLine = R"({"version":1,"boxes":[]})";

static void parser()
{
	State state;
	assert( parse( valid, state ) );
	State saved = state;
	assert( parse( valid + std::string(65536 - valid.size(), ' '), state ) );
	for ( auto bad : { std::string("{}"), valid + "!", valid.substr( 1 ),
		prefix + "null]}", prefix + box + ",{}]}",
		std::string(valid).replace(valid.find("60"), 2, "-1"), prefix + R"({"x":"1","y":1,"width":1,"height":1}]})",
		prefix + R"({"x":1e99,"y":1,"width":1,"height":1}]})",
		std::string(65536, ' ') + valid, std::string(valid).replace(11, 1, "2"),
		std::string(valid).replace(valid.find("100"), 3, "0") } )
	{
		assert( !parse( bad, state ) );
		assert( state == saved );
	}
	std::string many = box;
	for ( int i = 1; i < 32; ++i )
		many += "," + box;
	assert( parse( prefix + many + "]}", state ) );
	assert( !parse( prefix + many + "," + box + "]}", state ) );
	assert( parse( clearLine, state ) && state.boxes.empty() );
}

static void sockets()
{
	char dir[] = "./highlight-XXXXXX";
	assert( mkdtemp( dir ) );
	std::string path = std::string(dir) + "/socket";
	const char *name = path.c_str();
	assert( !Server().start( nullptr, name ) );
	assert( !Server().start( "0", name ) );
	assert( !Server().start( "1", nullptr ) );
	assert( !chmod( dir, 0755 ) );
	assert( !Server().start( "1", name ) );
	assert( !chmod( dir, 0700 ) );
	const auto link = std::string(dir) + "/link";
	assert( !symlink( ".", link.c_str() ) );
	assert( !Server().start( "1", (link + "/socket").c_str() ) );
	assert( !unlink( link.c_str() ) );
	assert( symlink( "missing", name ) == 0 );
	assert( !Server().start( "1", name ) );
	struct stat st;
	assert( !lstat( name, &st ) && S_ISLNK( st.st_mode ) );
	assert( !unlink( name ) );
	assert( !close( open( name, O_CREAT | O_WRONLY, 0600 ) ) );
	assert( !Server().start( "1", name ) && !unlink( name ) );

	sockaddr_un address = {};
	address.sun_family = AF_UNIX;
	strcpy( address.sun_path, name );
	auto addr = reinterpret_cast<sockaddr *>( &address );
	int stale = socket( AF_UNIX, SOCK_STREAM, 0 );
	assert( !bind( stale, addr, sizeof(address) ) );
	close( stale );
	{
		Server server;
		assert( server.start( "1", name ) );
		assert( !lstat( name, &st ) && S_ISSOCK( st.st_mode ) && (st.st_mode & 07777) == 0600 );
		auto connectClient = [&] {
			int fd = socket( AF_UNIX, SOCK_STREAM, 0 );
			assert( !connect( fd, addr, sizeof(address) ) );
			server.dispatch();
			return fd;
		};
		auto sendLine = [&]( int fd, std::string data ) {
			assert( write( fd, data.data(), data.size() ) == ssize_t(data.size()) );
			return server.dispatch();
		};
		int a = connectClient();
		assert( !sendLine( a, valid ) );
		assert( sendLine( a, "\ninvalid\n" ) && server.state().boxes.size() == 1 );
		assert( sendLine( a, clearLine + "\n" ) && server.state().boxes.empty() );
		for ( int i = 0; i < 9; ++i )
			assert( !sendLine( a, std::string(8192, ' ') ) );
		assert( !sendLine( a, valid + "\n" ) );
		assert( sendLine( a, valid + "\npartial" ) );
		int b = connectClient();
		assert( server.state().boxes.empty() );
		close( a );
		assert( sendLine( b, valid + "\n" ) );
		assert( !sendLine( b, valid + "\n" ) );
		close( b );
		assert( server.dispatch() && server.state().boxes.empty() );
	}
	assert( lstat( name, &st ) != 0 );
	{
		Server server;
		assert( server.start( "1", name ) );
		assert( !unlink( name ) && !symlink( "replacement", name ) );
	}
	assert( !lstat( name, &st ) && S_ISLNK( st.st_mode ) );
	assert( !unlink( name ) && !rmdir( dir ) );
}

static void rendering()
{
	State state;
	assert( parse( valid, state ) );
	Rect window{ 80, 40, 400, 240 };
	assert( ( state.map( window, state.boxes[0] ) == Rect{ 120, 100, 240, 90 } ) );
	assert( !state.mismatch( window ) );
	assert( state.mismatch( { 0, 0, 100, 800 } ) );
	auto image = render( state, window, 1920, 1080 );
	assert( image.scale == 1 );
	auto pixel = [&]( int x, int y ) {
		return image.pixels.at( (y - image.y) * image.width + x - image.x );
	};
	assert( pixel( 240, 145 ) == 0 ); // text stays visible
	assert( ( pixel( 240, 100 ) & 255 ) == 255 );
	assert( ( pixel( 240, 96 ) >> 24 ) > 0 ); // glow
	assert( ( pixel( 120, 100 ) >> 24 ) < 255 ); // rounded corner
	assert( render( state, { -500, 0, 100, 80 }, 800, 600 ).pixels.empty() );
	state.boxes.push_back( { -5, 0, 110, 80 } );
	auto large = render( state, { 0, 0, 7680, 4320 }, 7680, 4320 );
	assert( large.scale == 0.25 && large.pixels.size() == 1920 * 1080 );
}

int main()
{
	parser();
	rendering();
	sockets();
}
