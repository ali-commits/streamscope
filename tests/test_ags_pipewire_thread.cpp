// SPDX-License-Identifier: MIT
// Only the PipeWire thread dequeues from the stream: the compositor thread dequeuing raced the
// PipeWire thread freeing buffers (a consumer leaving, a format change) and painted into a
// destroyed capture image. Checks the source, since the race needs a live PipeWire graph.
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

static std::string body( const std::string &source, const std::string &signature )
{
	const size_t start = source.find( signature );
	if ( start == std::string::npos )
		return {};
	const size_t end = source.find( "\n}\n", start );
	return source.substr( start, end == std::string::npos ? std::string::npos : end - start );
}

int main( int argc, char **argv )
{
	if ( argc < 2 )
		return 2;
	std::ifstream file( argv[ 1 ] );
	std::stringstream text;
	text << file.rdbuf();
	const std::string dequeue = body( text.str(), "struct pipewire_buffer *dequeue_pipewire_buffer(void)\n{" );
	if ( dequeue.empty() )
	{
		fprintf( stderr, "dequeue_pipewire_buffer not found\n" );
		return 1;
	}
	if ( dequeue.find( "request_buffer(" ) != std::string::npos || dequeue.find( "pw_stream_" ) != std::string::npos )
	{
		fprintf( stderr, "dequeue_pipewire_buffer touches the stream from the compositor thread\n" );
		return 1;
	}
	const std::string nudge = body( text.str(), "static void dispatch_nudge(" );
	// An output change signalled during the drain may be the last write
	// on an idle desktop. Sample its ticket after consuming the wakeups.
	const auto drain = nudge.find( "read(fd," );
	const auto ticket = nudge.find( "s_outputRequested.load()" );
	if ( drain == std::string::npos || ticket == std::string::npos || ticket <= drain )
	{
		fprintf( stderr, "an output ticket can lose its only wakeup\n" );
		return 1;
	}
	if ( nudge.find( "request_buffer(state);" ) == std::string::npos )
	{
		fprintf( stderr, "the PipeWire thread no longer hands out the next buffer\n" );
		return 1;
	}
	return 0;
}
