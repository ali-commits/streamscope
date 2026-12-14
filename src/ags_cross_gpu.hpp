// SPDX-License-Identifier: MIT
// Cross-GPU present (Wayland backend, host compositor on another GPU): the runtime
// switches, the per-frame choices and the once-a-second log line. Plain data in and
// out, so the tests need no GPU and no compositor.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <span>
#include <string>

namespace ags_cross_gpu
{
	// How the frame reaches the linear image the host compositor reads.
	enum class Path
	{
		Copy,      // the game's own buffer, copied as is
		Composite, // Streamscope's composite
	};

	// Where a composite is written.
	enum class CompositeTarget
	{
		DeviceThenCopy, // device memory, then one copy into the linear image
		LinearHost,     // the shaders write the linear host-memory image directly
	};

	// How the host compositor learns the image is complete.
	enum class Sync
	{
		Auto,   // linux-drm-syncobj when the host offers it, else Thread
		Thread, // a worker waits for the GPU, then the commit goes out from the main loop
		Block,  // the present call waits for the GPU (the prototype)
	};

	struct Switches
	{
		bool bCopy = true;
		bool bTransferQueue = true;
		CompositeTarget eComposite = CompositeTarget::DeviceThenCopy;
		Sync eSync = Sync::Auto;
		bool bStats = true;
		bool bSharedRing = true; // one ring, a second wl_buffer per image for copies
	};

	inline bool is( const char *pszValue, const char *pszWant )
	{
		return pszValue && !strcmp( pszValue, pszWant );
	}

	// Unknown values keep the default.
	template <typename GetEnv>
	Switches read_switches( GetEnv getEnv )
	{
		Switches s;
		if ( is( getEnv( "AGS_STREAMSCOPE_CROSS_GPU_COPY" ), "0" ) )
			s.bCopy = false;
		if ( is( getEnv( "AGS_STREAMSCOPE_CROSS_GPU_QUEUE" ), "general" ) )
			s.bTransferQueue = false;
		if ( is( getEnv( "AGS_STREAMSCOPE_CROSS_GPU_COMPOSITE" ), "linear" ) )
			s.eComposite = CompositeTarget::LinearHost;
		const char *pszSync = getEnv( "AGS_STREAMSCOPE_CROSS_GPU_SYNC" );
		if ( is( pszSync, "thread" ) )
			s.eSync = Sync::Thread;
		else if ( is( pszSync, "block" ) )
			s.eSync = Sync::Block;
		if ( is( getEnv( "AGS_STREAMSCOPE_CROSS_GPU_STATS" ), "0" ) )
			s.bStats = false;
		if ( is( getEnv( "AGS_STREAMSCOPE_CROSS_GPU_SHARED_RING" ), "0" ) )
			s.bSharedRing = false;
		return s;
	}

	inline const Switches &switches()
	{
		static const Switches s = read_switches( []( const char *pszName ) { return (const char *)getenv( pszName ); } );
		return s;
	}

	// VkQueueFlagBits values, so this header needs no Vulkan headers.
	constexpr uint32_t k_uQueueGraphics = 0x1, k_uQueueCompute = 0x2, k_uQueueTransfer = 0x4, k_uQueueSparse = 0x8, k_uQueueProtected = 0x10;

	// A family that only copies: the copy engine on GPUs that expose one. Video decode and
	// encode or optical flow families may also list transfer, but they are other engines.
	inline std::optional<uint32_t> pick_transfer_family( std::span<const uint32_t> queueFlags )
	{
		for ( uint32_t i = 0; i < queueFlags.size(); i++ )
		{
			if ( ( queueFlags[ i ] & k_uQueueTransfer ) && !( queueFlags[ i ] & ~( k_uQueueTransfer | k_uQueueSparse | k_uQueueProtected ) ) )
				return i;
		}
		return std::nullopt;
	}

	// What the backend knows about one frame.
	struct FrameFacts
	{
		bool bCopyAllowed = true;        // AGS_STREAMSCOPE_CROSS_GPU_COPY
		const char *pszCompositeReason = nullptr; // set when Streamscope would composite on one GPU too
		uint32_t uLayerCount = 0;
		bool bTexture = false;
		uint32_t uTexWidth = 0, uTexHeight = 0;
		uint32_t uOutWidth = 0, uOutHeight = 0;   // the linear image
		bool bScaleOne = false;
		bool bOffsetZero = false;
		bool bOpacityOne = false;
		bool bSameFormat = false;        // same Vulkan format, so a copy keeps every bit
		bool bSrcAlpha = false;          // the game's format carries alpha
		bool bDstAlpha = false;          // the linear image's format carries alpha
		bool bTransferSrc = false;       // the imported buffer allows copies from it
		bool bOutputPq = false;          // HDR output
		bool bSdrContent = false;        // LINEAR (8888 sRGB through an sRGB view), SRGB or passthrough
		bool bCtm = false;               // a colour matrix on the layer
	};

	struct PathChoice
	{
		Path ePath;
		const char *pszReason; // why it composites; "copy" for the copy
	};

	// A copy only where the composite would write the same pixels: one opaque layer that
	// fills the output 1:1 in the output's own format. Everything else composites.
	inline PathChoice choose_path( const FrameFacts &f )
	{
		auto Composite = []( const char *pszReason ) { return PathChoice{ Path::Composite, pszReason }; };
		if ( !f.bCopyAllowed )
			return Composite( "copy off" );
		if ( f.pszCompositeReason )
			return Composite( f.pszCompositeReason );
		if ( f.uLayerCount != 1 || !f.bTexture )
			return Composite( "layers" );
		if ( !f.bScaleOne || !f.bOffsetZero || f.uTexWidth != f.uOutWidth || f.uTexHeight != f.uOutHeight )
			return Composite( "scaled" );
		if ( !f.bOpacityOne || f.bSrcAlpha || f.bDstAlpha )
			return Composite( "alpha" );
		if ( !f.bSameFormat || !f.bTransferSrc )
			return Composite( "format" );
		if ( f.bOutputPq || !f.bSdrContent || f.bCtm )
			return Composite( "colour" );
		return { Path::Copy, "copy" };
	}

	// Copies go to their own 8-bit ring, composites to the output-format ring, so a path change
	// changes the buffer format the host compositor gets. Copies start only after a few eligible
	// frames in a row, so a frame that alternates (a cursor shown every other frame) stays composited;
	// the composite needs no wait, so leaving the copy path is immediate.
	struct CopyGate
	{
		static constexpr uint32_t k_uSettleFrames = 3;
		uint32_t uStreak = 0;

		PathChoice gate( PathChoice choice )
		{
			if ( choice.ePath != Path::Copy )
			{
				uStreak = 0;
				return choice;
			}
			if ( uStreak < k_uSettleFrames )
				uStreak++;
			if ( uStreak < k_uSettleFrames )
				return { Path::Composite, "settling" };
			return choice;
		}
	};

	// Copies share the composite ring when the two formats differ but have the same size per pixel:
	// a copy is then a bit-exact vkCmdCopyImage into the ring image (same 32-bit compatibility class,
	// one row pitch), shown through a second wl_buffer in the copy format over the same dmabuf.
	inline bool share_ring( bool bSwitch, bool bCopyFormatValid, bool bFormatsDiffer, bool bBoth32bpp )
	{
		return bSwitch && bCopyFormatValid && bFormatsDiffer && bBoth32bpp;
	}

	// Without explicit sync an image is held while the host holds either of its buffers.
	inline bool slot_held( bool bSyncobj, bool bReleasePending, bool bFbHeld, bool bCopyFbHeld )
	{
		return bSyncobj ? bReleasePending : ( bFbHeld || bCopyFbHeld );
	}

	// One linear image of the ring.
	struct Slot
	{
		bool bHostHolds = false;  // the host compositor may still read it
		bool bGpuBusy = false;    // our copy into it has not finished
		uint64_t ulLastUse = 0;   // frame number of its last use, 0 never
	};

	// The free image used longest ago, or none: the caller drops the frame rather than
	// write an image the host compositor may still be reading.
	inline std::optional<uint32_t> choose_slot( std::span<const Slot> slots )
	{
		std::optional<uint32_t> oBest;
		for ( uint32_t i = 0; i < slots.size(); i++ )
		{
			if ( slots[ i ].bHostHolds || slots[ i ].bGpuBusy )
				continue;
			if ( !oBest || slots[ i ].ulLastUse < slots[ *oBest ].ulLastUse )
				oBest = i;
		}
		return oBest;
	}

	struct MeanMax
	{
		uint64_t ulTotal = 0, ulMax = 0, ulCount = 0;
		void add( uint64_t ul ) { ulTotal += ul; ulMax = std::max( ulMax, ul ); ulCount++; }
		double mean_ms() const { return ulCount ? double( ulTotal ) / double( ulCount ) / 1e6 : 0.0; }
		double max_ms() const { return double( ulMax ) / 1e6; }
	};

	// One second of presents.
	struct Stats
	{
		uint64_t ulCopies = 0, ulComposites = 0, ulDropped = 0, ulWaits = 0;
		const char *pszLastCompositeReason = nullptr;
		MeanMax gpu, cpu;

		void frame( Path ePath, const char *pszReason, uint64_t ulCpuNs )
		{
			if ( ePath == Path::Copy )
				ulCopies++;
			else
			{
				ulComposites++;
				pszLastCompositeReason = pszReason;
			}
			cpu.add( ulCpuNs );
		}

		std::string line( const char *pszSync, const char *pszQueue ) const
		{
			char szGpu[ 64 ];
			if ( gpu.ulCount )
				snprintf( szGpu, sizeof( szGpu ), "GPU mean %.3f ms max %.3f ms", gpu.mean_ms(), gpu.max_ms() );
			else
				snprintf( szGpu, sizeof( szGpu ), "GPU n/a" );
			char szLine[ 320 ];
			snprintf( szLine, sizeof( szLine ), "cross-GPU present: path %s, frames %llu (copy %llu, composite %llu%s%s), dropped %llu, waits %llu; %s; CPU mean %.3f ms max %.3f ms; sync %s, copy queue %s",
				ulComposites == 0 ? "copy" : ulCopies == 0 ? "composite" : "mixed",
				(unsigned long long)( ulCopies + ulComposites ), (unsigned long long)ulCopies, (unsigned long long)ulComposites,
				pszLastCompositeReason ? ", last because " : "", pszLastCompositeReason ? pszLastCompositeReason : "",
				(unsigned long long)ulDropped, (unsigned long long)ulWaits, szGpu, cpu.mean_ms(), cpu.max_ms(), pszSync, pszQueue );
			return szLine;
		}
	};
}
