// SPDX-License-Identifier: MIT
#include "../src/ags_dmabuf_feedback.hpp"

#include <cassert>
#include <cstring>
#include <string_view>
#include <sys/sysmacros.h>

using namespace ags_dmabuf;

static void put( uint8_t *pTable, size_t uIndex, uint32_t uFormat, uint64_t ulModifier )
{
	memcpy( pTable + uIndex * 16, &uFormat, 4 );
	memset( pTable + uIndex * 16 + 4, 0xAB, 4 ); // padding is ignored
	memcpy( pTable + uIndex * 16 + 8, &ulModifier, 8 );
}

int main()
{
	constexpr uint32_t XR24 = 0x34325258, AR24 = 0x34325241;
	constexpr uint64_t LINEAR = 0, INTEL_X = 0x0100000000000001ull, NV = 0x0300000000606014ull;

	uint8_t table[ 16 * 4 + 7 ]; // a trailing partial entry is dropped
	put( table, 0, XR24, LINEAR );
	put( table, 1, XR24, INTEL_X );
	put( table, 2, AR24, LINEAR );
	put( table, 3, XR24, NV );
	assert( parse_table( table, sizeof( table ) ).size() == 4 );
	assert( parse_table( table, sizeof( table ) )[ 1 ].modifier == INTEL_X );
	assert( parse_table( table, sizeof( table ) )[ 2 ].format == AR24 );
	assert( parse_table( nullptr, 64 ).empty() );

	const dev_t igpuCard = makedev( 226, 0 ), igpuRender = makedev( 226, 128 );
	const dev_t dgpuCard = makedev( 226, 1 ), dgpuRender = makedev( 226, 129 );
	assert( read_dev( &igpuRender, sizeof( dev_t ) ) == igpuRender );
	assert( !read_dev( &igpuRender, sizeof( dev_t ) - 1 ) );
	assert( !read_dev( nullptr, sizeof( dev_t ) ) );

	// Main device the iGPU; a second tranche targets the dGPU (scanout or import from it).
	Feedback feedback;
	feedback.table = parse_table( table, sizeof( table ) );
	feedback.mainDevice = igpuRender;
	feedback.trancheDevice = igpuRender;
	feedback.trancheIndices = { 0, 1, 2, 0, 99 }; // repeats merge, out-of-range is ignored
	feedback.tranche_done();
	feedback.trancheDevice = dgpuRender;
	feedback.trancheIndices = { 0, 3 };
	feedback.tranche_done();
	assert( !feedback.bDone );
	feedback.done();
	assert( feedback.bDone );
	assert( ( feedback.main[ XR24 ] == std::vector<uint64_t>{ LINEAR, INTEL_X } ) );
	assert( ( feedback.all[ XR24 ] == std::vector<uint64_t>{ LINEAR, INTEL_X, NV } ) );
	assert( ( feedback.all[ AR24 ] == std::vector<uint64_t>{ LINEAR } ) );

	// A later batch replaces the results; the table carries over.
	feedback.trancheDevice = igpuRender;
	feedback.trancheIndices = { 2 };
	feedback.tranche_done();
	feedback.done();
	assert( feedback.main.count( XR24 ) == 0 && feedback.main[ AR24 ].size() == 1 );

	const dev_t dgpu[] = { dgpuCard, dgpuRender };
	const dev_t igpu[] = { igpuCard, igpuRender };
	// Single GPU, whichever node the compositor names.
	assert( !decide( nullptr, igpuRender, igpu ).bCrossGpu );
	assert( !decide( nullptr, igpuCard, igpu ).bCrossGpu );
	// Screens on one GPU, Streamscope on another.
	assert( decide( nullptr, igpuRender, dgpu ).bCrossGpu );
	assert( std::string_view( decide( nullptr, igpuRender, dgpu ).pszReason ) == "the host compositor's main device is another GPU" );
	// Unknown stays on today's path.
	assert( !decide( nullptr, std::nullopt, dgpu ).bCrossGpu );
	assert( !decide( nullptr, igpuRender, {} ).bCrossGpu );
	assert( !decide( "", igpuRender, igpu ).bCrossGpu );
	assert( !decide( "yes", igpuRender, igpu ).bCrossGpu );
	// The override wins both ways.
	assert( decide( "1", igpuRender, igpu ).bCrossGpu );
	assert( decide( "1", std::nullopt, {} ).bCrossGpu );
	assert( !decide( "0", igpuRender, dgpu ).bCrossGpu );
	assert( std::string_view( decide( "0", igpuRender, dgpu ).pszReason ) == "AGS_STREAMSCOPE_CROSS_GPU=0" );
}
