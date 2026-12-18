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
	for ( auto bad : { std::string("{}"), valid + "!", valid.substr( 1 ),
		prefix + "null]}", prefix + R"({"x":"1","y":1,"width":1,"height":1}]})",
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
		close( b );
		assert( server.dispatch() && server.state().boxes.empty() );
	}
	assert( !rmdir( dir ) );
}

int main()
{
	parser();
	sockets();
}
