#undef NDEBUG
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include "../src/ags_highlight.hpp"
#include "../src/ags_frame.hpp"

using namespace ags_highlight;

static const std::string box = R"({"kind":"future","x":10,"y":20,"width":60,"height":30})";
static const std::string prefix = R"({"version":1,"extra":true,"window":{"width":100,"height":80},"boxes":[)";
static const std::string valid = prefix + box + "]}";
static const std::string clearLine = R"({"version":1,"boxes":[]})";

static void parser()
{
	State state;
	assert( parse( valid, state ) );
	State decorated;
	assert( parse( R"({"version":1,"window":{"title":"Fixture","width":790,"height":445,"client":{"x":3,"y":30,"width":784,"height":412}},"boxes":[{"kind":"target","x":-2,"y":3,"width":4,"height":5}]})", decorated ) );
	auto client = decorated.surface( 784, 412 );
	assert( client && !decorated.surface( 784, 445 ) );
	auto outer = decorated.outer( { 10, 20, 392, 206 }, *client );
	assert( ( decorated.map( outer, decorated.boxes.front() ) == Rect{ 7.5, 6.5, 2, 2.5 } ) );
	auto exact = decorated.surface( 790, 445 );
	assert( exact.has_value() && exact->y == 0 );
	auto scaled = decorated.surface( 1581, 890 );
	assert( scaled.has_value() && scaled->y == 0 );
	assert( decorated.surface( 1568, 825 ) == client );
	auto menu = decorated.surface( 784, 430 );
	assert( menu.has_value() && menu->y == 12 );
	assert( !decorated.surface( 1920, 1200 ) );
	assert( !decorated.surface( 0, 0 ) );
	State saved = state;
	assert( parse( valid + std::string(65536 - valid.size(), ' '), state ) );
	for ( auto bad : { std::string("{}"), valid + "!", valid.substr( 1 ),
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
	assert( parse( prefix + many + "," + box + "]}", state ) && state.boxes.size() == 32 );
	assert( parse( prefix + "null,{}," + box + "]}", state ) && state == saved );
	assert( parse( std::string(valid).replace(valid.find("60"), 2, "0"), state ) && state.boxes.empty() );
	assert( parse( clearLine, state ) && state.boxes.empty() );
}

static void sockets()
{
	char dir[] = "./highlight-XXXXXX";
	assert( mkdtemp( dir ) );
	std::string path = std::string(dir) + "/socket";
	const char *name = path.c_str();
	assert( !Server().start( nullptr ) );
	assert( !chmod( dir, 0755 ) );
	assert( !Server().start( name ) );
	assert( !chmod( dir, 0700 ) );
	const auto link = std::string(dir) + "/link";
	assert( !symlink( ".", link.c_str() ) );
	assert( !Server().start( (link + "/socket").c_str() ) );
	assert( !unlink( link.c_str() ) );
	assert( symlink( "missing", name ) == 0 );
	assert( !Server().start( name ) );
	struct stat st;
	assert( !lstat( name, &st ) && S_ISLNK( st.st_mode ) );
	assert( !unlink( name ) );
	assert( !close( open( name, O_CREAT | O_WRONLY, 0600 ) ) );
	assert( !Server().start( name ) && !unlink( name ) );

	sockaddr_un address = {};
	address.sun_family = AF_UNIX;
	strcpy( address.sun_path, name );
	auto addr = reinterpret_cast<sockaddr *>( &address );
	int stale = socket( AF_UNIX, SOCK_STREAM, 0 );
	assert( !bind( stale, addr, sizeof(address) ) );
	close( stale );
	{
		Server server;
		assert( server.start( name ) );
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
		assert( sendLine( a, valid + "\n" ) && server.matches( 100, 80 ) );
		ags_frame::Reporter reporter;
		auto focus = [&]( uint64_t seq ) {
			std::optional<ags_frame::Focus> snapshot;
			if ( seq )
				snapshot.emplace().seq = seq;
			const auto e = reporter.step( snapshot, {}, {} );
			return e.focus && server.focus( *e.focus );
		};
		assert( focus( 41 ) && server.matches( 100, 80 ) );
		assert( !focus( 41 ) && server.matches( 200, 160 ) );
		assert( !sendLine( a, valid ) );
		assert( focus( 42 ) && !server.matches( 100, 81 ) );
		assert( !sendLine( a, "\n" ) && server.matches( 100, 80 ) );
		assert( focus( 0 ) && focus( 41 ) && server.matches( 100, 80 ) );
		assert( sendLine( a, "bad\n" ) && server.state().boxes.empty() );
		assert( sendLine( a, valid + "\n" ) );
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
		assert( server.start( name ) );
		assert( !unlink( name ) && !symlink( "replacement", name ) );
	}
	assert( !lstat( name, &st ) && S_ISLNK( st.st_mode ) );
	assert( !unlink( name ) && !rmdir( dir ) );
}

static void mapping()
{
	Capture held{ 1, 42, 1280, 720 };
	assert( held.matches( 1, 42 ) && !held.matches( 1, 0 ) && !held.matches( 2, 42 ) );
	float sx = 1.5, sy = 1.5, x = -20, y = 10;
	held.refit( 640, 360, sx, sy, x, y );
	assert( sx == 3 && sy == 3 && x == -10 && y == 5 );
	// 0225. Wine keeps a wide surface but draws a narrower buffer.
	ags_frame::Reporter reporter;
	ags_frame::Focus focus;
	focus.seq = 17;
	focus.windowW = 2560;
	focus.windowH = 1080;
	focus.drawnW = 1920;
	focus.drawnH = 1080;
	ags_frame::Inputs in{ false, true, 2560, 1080, 0 };
	assert( !reporter.step( focus, {}, in ).followContent );
	in.now = ags_follow::k_ulHoldNs;
	auto picture = reporter.step( focus, {}, in ).followContent;
	assert( picture && picture->width == 1920 && picture->height == 1080 );
	State state{ 960, 540, { { 50, 80, 200, 60 } } };
	const Rect box = state.boxes[0];
	auto local = paintedRect( picture->width, picture->height, 0, 0, 1, 1 );
	assert( (state.map( local, box ) == Rect{ 100, 160, 400, 120 }) );
	// 1280x720 capture, then a centred 1:1 window and a cropped window.
	auto capture = paintedRect( 1920, 1080, 0, 0, 1.5, 1.5 );
	assert( std::abs( state.map( capture, box ).x - 200.0 / 3 ) < 0.001 );
	assert( (state.map( paintedRect( 960, 540, -160, -90, 1, 1 ), box ) == Rect{ 210, 170, 200, 60 }) );
	assert( (state.map( paintedRect( 960, 540, 120, 80, 0.5, 1 ), box ) == Rect{ -20, 0, 400, 60 }) );
}

static void rendering()
{
	State state;
	assert( parse( valid, state ) );
	Rect window{ 80, 40, 400, 240 };
	assert( ( state.map( window, state.boxes[0] ) == Rect{ 120, 100, 240, 90 } ) );
	assert( !state.mismatch( window ) );
	assert( state.mismatch( { 0, 0, 100, 800 } ) );
	Rect before = state.map( window, state.boxes.front() );
	Rect next{ 100, 140, 240, 90 };
	auto shift = translation( before, next, 1920, 1080 );
	assert( shift && shift->x == -20 && shift->y == 40 );
	assert( !translation( before, { 100.5, 140, 240, 90 }, 1920, 1080 ) );
	assert( !translation( before, { 100, 140, 242, 90 }, 1920, 1080 ) );
	assert( !translation( before, { 2, 140, 240, 90 }, 1920, 1080 ) );
	auto image = render( state, window, 1920, 1080 );
	auto moved = render( state, { 60, 80, 400, 240 }, 1920, 1080 );
	assert( moved.pixels == image.pixels && moved.x == image.x + shift->x && moved.y == image.y + shift->y );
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
	mapping();
	rendering();
	sockets();
}
