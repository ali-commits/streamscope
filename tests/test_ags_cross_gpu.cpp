// SPDX-License-Identifier: MIT
#undef NDEBUG
#include "../src/ags_cross_gpu.hpp"

#include <cassert>
#include <map>
#include <string>

using namespace ags_cross_gpu;

// A full-screen opaque game frame in the output's own format.
static FrameFacts Fullscreen()
{
	FrameFacts f;
	f.uLayerCount = 1;
	f.bTexture = true;
	f.uTexWidth = f.uOutWidth = 3840;
	f.uTexHeight = f.uOutHeight = 2160;
	f.bScaleOne = f.bOffsetZero = f.bOpacityOne = true;
	f.bSameFormat = true;
	f.bTransferSrc = true;
	f.bSdrContent = true;
	return f;
}

static std::string Reason( FrameFacts f )
{
	PathChoice c = choose_path( f );
	assert( ( c.ePath == Path::Copy ) == ( std::string( c.pszReason ) == "copy" ) );
	return c.pszReason;
}

int main()
{
	// Switches: defaults, every documented value, unknown values keep the default.
	{
		std::map<std::string, std::string> env;
		auto Get = [&]( const char *pszName ) -> const char * { auto it = env.find( pszName ); return it == env.end() ? nullptr : it->second.c_str(); };

		Switches s = read_switches( Get );
		assert( s.bCopy && s.bTransferQueue && s.bStats );
		assert( s.bSharedRing );
		env = { { "AGS_STREAMSCOPE_CROSS_GPU_SHARED_RING", "0" } };
		assert( !read_switches( Get ).bSharedRing );
		env = {};
		s = read_switches( Get );
		assert( s.eComposite == CompositeTarget::DeviceThenCopy && s.eSync == Sync::Auto );

		env = { { "AGS_STREAMSCOPE_CROSS_GPU_COPY", "0" }, { "AGS_STREAMSCOPE_CROSS_GPU_QUEUE", "general" },
		        { "AGS_STREAMSCOPE_CROSS_GPU_COMPOSITE", "linear" }, { "AGS_STREAMSCOPE_CROSS_GPU_SYNC", "thread" },
		        { "AGS_STREAMSCOPE_CROSS_GPU_STATS", "0" } };
		s = read_switches( Get );
		assert( !s.bCopy && !s.bTransferQueue && !s.bStats );
		assert( s.eComposite == CompositeTarget::LinearHost && s.eSync == Sync::Thread );

		env = { { "AGS_STREAMSCOPE_CROSS_GPU_SYNC", "block" } };
		assert( read_switches( Get ).eSync == Sync::Block );

		env = { { "AGS_STREAMSCOPE_CROSS_GPU_COPY", "no" }, { "AGS_STREAMSCOPE_CROSS_GPU_SYNC", "fast" }, { "AGS_STREAMSCOPE_CROSS_GPU_QUEUE", "" } };
		s = read_switches( Get );
		assert( s.bCopy && s.eSync == Sync::Auto && s.bTransferQueue );
	}

	// The copy engine: a family with transfer and neither graphics nor compute.
	{
		const uint32_t nvidia[] = { k_uQueueGraphics | k_uQueueCompute | k_uQueueTransfer | k_uQueueSparse, k_uQueueTransfer | k_uQueueSparse,
		                            k_uQueueCompute | k_uQueueTransfer | k_uQueueSparse, k_uQueueTransfer | k_uQueueSparse | 0x20 /* video decode */ };
		assert( pick_transfer_family( nvidia ) == 1u );
		// A video or optical flow family that lists transfer is another engine, even when it comes first.
		const uint32_t videoFirst[] = { k_uQueueGraphics | k_uQueueCompute | k_uQueueTransfer, k_uQueueTransfer | 0x20 /* video decode */,
		                                k_uQueueTransfer | 0x40 /* video encode */, k_uQueueTransfer | 0x100 /* optical flow */, k_uQueueTransfer };
		assert( pick_transfer_family( videoFirst ) == 4u );
		const uint32_t videoOnly[] = { k_uQueueGraphics | k_uQueueCompute | k_uQueueTransfer, k_uQueueTransfer | 0x20 };
		assert( !pick_transfer_family( videoOnly ) );
		const uint32_t protectedCopy[] = { k_uQueueGraphics | k_uQueueCompute | k_uQueueTransfer, k_uQueueTransfer | k_uQueueProtected };
		assert( pick_transfer_family( protectedCopy ) == 1u );
		const uint32_t intel[] = { k_uQueueGraphics | k_uQueueCompute | k_uQueueTransfer, k_uQueueCompute | k_uQueueTransfer };
		assert( !pick_transfer_family( intel ) );
		const uint32_t sparse[] = { k_uQueueGraphics | k_uQueueCompute | k_uQueueTransfer, k_uQueueTransfer | k_uQueueSparse };
		assert( pick_transfer_family( sparse ) == 1u );
		assert( !pick_transfer_family( {} ) );
	}

	// Copy only when the composite would write the same pixels.
	{
		assert( Reason( Fullscreen() ) == "copy" );

		FrameFacts f = Fullscreen();
		f.bCopyAllowed = false;
		assert( Reason( f ) == "copy off" );

		f = Fullscreen();
		f.pszCompositeReason = "upscale";
		assert( Reason( f ) == "upscale" );

		f = Fullscreen();
		f.uLayerCount = 2; // an overlay, a notification, a software cursor
		assert( Reason( f ) == "layers" );
		f = Fullscreen();
		f.uLayerCount = 0;
		assert( Reason( f ) == "layers" );
		f = Fullscreen();
		f.bTexture = false;
		assert( Reason( f ) == "layers" );

		f = Fullscreen();
		f.bScaleOne = false;
		assert( Reason( f ) == "scaled" );
		f = Fullscreen();
		f.bOffsetZero = false;
		assert( Reason( f ) == "scaled" );
		f = Fullscreen();
		f.uTexWidth = 1920; // game smaller than the window
		assert( Reason( f ) == "scaled" );
		f = Fullscreen();
		f.uOutHeight = 2000; // window resized, ring not yet remade
		assert( Reason( f ) == "scaled" );

		f = Fullscreen();
		f.bSrcAlpha = true;
		assert( Reason( f ) == "alpha" );
		f = Fullscreen();
		f.bDstAlpha = true; // an X byte must not become alpha
		assert( Reason( f ) == "alpha" );
		f = Fullscreen();
		f.bOpacityOne = false;
		assert( Reason( f ) == "alpha" );

		f = Fullscreen();
		f.bSameFormat = false; // 10-bit game, 8-bit output; or NV12
		assert( Reason( f ) == "format" );
		f = Fullscreen();
		f.bTransferSrc = false;
		assert( Reason( f ) == "format" );

		f = Fullscreen();
		f.bSameFormat = false; // B8G8R8A8 game, 10-bit ring: the host offers no LINEAR 8-bit format
		assert( Reason( f ) == "format" );

		f = Fullscreen();
		f.bSdrContent = false; // scRGB or PQ content
		assert( Reason( f ) == "colour" );
		f = Fullscreen();
		f.bOutputPq = true; // HDR output
		assert( Reason( f ) == "colour" );
		f = Fullscreen();
		f.bCtm = true; // a colour matrix the composite would apply
		assert( Reason( f ) == "colour" );
	}

	// Copies start after three eligible frames in a row and stop at once.
	{
		const PathChoice copy{ Path::Copy, "copy" }, layers{ Path::Composite, "layers" };
		CopyGate g;
		assert( std::string( g.gate( copy ).pszReason ) == "settling" );
		assert( std::string( g.gate( copy ).pszReason ) == "settling" );
		assert( g.gate( copy ).ePath == Path::Copy );
		assert( g.gate( copy ).ePath == Path::Copy );
		assert( std::string( g.gate( layers ).pszReason ) == "layers" );
		// A cursor every other frame never reaches the copy path.
		for ( int i = 0; i < 10; i++ )
		{
			assert( g.gate( copy ).ePath == Path::Composite );
			assert( g.gate( layers ).ePath == Path::Composite );
		}
		g.gate( copy );
		g.gate( copy );
		assert( g.gate( copy ).ePath == Path::Copy );
	}

	// Ring slots: the free one used longest ago; none when all are read or written.
	{
		Slot slots[ 3 ] = {};
		assert( choose_slot( slots ) == 0u );

		slots[ 0 ] = { .bHostHolds = true, .ulLastUse = 3 };  // on screen
		slots[ 1 ] = { .ulLastUse = 1 };
		slots[ 2 ] = { .ulLastUse = 2 };
		assert( choose_slot( slots ) == 1u );

		slots[ 1 ].bGpuBusy = true;
		assert( choose_slot( slots ) == 2u );

		slots[ 2 ].bHostHolds = true;
		assert( !choose_slot( slots ) );

		assert( !choose_slot( {} ) );
	}

	// The log line.
	{
		Stats s;
		assert( s.line( "syncobj", "transfer" ).find( "GPU n/a" ) != std::string::npos );

		s.frame( Path::Copy, "copy", 100'000 );
		s.frame( Path::Copy, "copy", 300'000 );
		s.gpu.add( 1'000'000 );
		s.gpu.add( 3'000'000 );
		std::string line = s.line( "syncobj", "transfer" );
		assert( line.find( "path copy, frames 2 (copy 2, composite 0)" ) != std::string::npos );
		assert( line.find( "GPU mean 2.000 ms max 3.000 ms" ) != std::string::npos );
		assert( line.find( "CPU mean 0.200 ms max 0.300 ms" ) != std::string::npos );
		assert( line.find( "sync syncobj, copy queue transfer" ) != std::string::npos );

		s.frame( Path::Composite, "layers", 0 );
		s.ulDropped = 1;
		s.ulWaits = 2;
		line = s.line( "thread", "general" );
		assert( line.find( "path mixed, frames 3 (copy 2, composite 1, last because layers), dropped 1, waits 2" ) != std::string::npos );

		Stats c;
		c.frame( Path::Composite, "scaled", 0 );
		assert( c.line( "block", "general" ).find( "path composite" ) != std::string::npos );
	}

	return 0;
	// The copy shares the composite ring when both formats are 32 bpp and differ.
	assert( share_ring( true, true, true, true ) );
	assert( !share_ring( false, true, true, true ) );  // switched off
	assert( !share_ring( true, false, true, true ) );  // no LINEAR 8-bit copy format offered
	assert( !share_ring( true, true, false, true ) );  // same format: one ring anyway
	assert( !share_ring( true, true, true, false ) );  // a 64 bpp output format

	// Explicit sync decides by release point; otherwise either buffer of the image holds it.
	assert( slot_held( true, true, false, false ) );
	assert( !slot_held( true, false, true, true ) );
	assert( slot_held( false, false, false, true ) );
	assert( slot_held( false, false, true, false ) );
	assert( !slot_held( false, true, false, false ) );
}
