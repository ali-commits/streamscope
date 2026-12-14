// SPDX-License-Identifier: MIT
// linux-dmabuf v4 default feedback, and the choice between presenting on the same GPU
// as the host compositor or on another one. Plain data in, plain data out, for tests.
#pragma once

#include <sys/types.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace ags_dmabuf
{
	using FormatModifiers = std::unordered_map<uint32_t, std::vector<uint64_t>>;

	struct Entry
	{
		uint32_t format;
		uint64_t modifier;
	};

	// One table entry is 16 bytes: format (u32), padding (u32), modifier (u64).
	inline std::vector<Entry> parse_table( const void *pData, size_t uSize )
	{
		std::vector<Entry> table;
		const auto *pBytes = static_cast<const uint8_t *>( pData );
		for ( size_t uOffset = 0; pBytes && uOffset + 16 <= uSize; uOffset += 16 )
		{
			Entry entry;
			memcpy( &entry.format, pBytes + uOffset, sizeof( entry.format ) );
			memcpy( &entry.modifier, pBytes + uOffset + 8, sizeof( entry.modifier ) );
			table.push_back( entry );
		}
		return table;
	}

	// The protocol sends a dev_t as a wl_array of exactly sizeof(dev_t) bytes.
	inline std::optional<dev_t> read_dev( const void *pData, size_t uSize )
	{
		if ( !pData || uSize != sizeof( dev_t ) )
			return std::nullopt;
		dev_t dev;
		memcpy( &dev, pData, sizeof( dev ) );
		return dev;
	}

	inline void add( FormatModifiers &map, const Entry &entry )
	{
		std::vector<uint64_t> &modifiers = map[ entry.format ];
		if ( std::find( modifiers.begin(), modifiers.end(), entry.modifier ) == modifiers.end() )
			modifiers.push_back( entry.modifier );
	}

	// Collects one batch of default feedback events, ended by done().
	struct Feedback
	{
		std::vector<Entry> table;
		std::optional<dev_t> mainDevice;
		std::optional<dev_t> trancheDevice;
		std::vector<uint16_t> trancheIndices;
		FormatModifiers batchAll, batchMain;

		// Results of the last finished batch.
		bool bDone = false;
		FormatModifiers all;          // every tranche: what the compositor can import at all
		FormatModifiers main;         // tranches whose target is the main device

		void tranche_done()
		{
			for ( uint16_t uIndex : trancheIndices )
			{
				if ( uIndex >= table.size() )
					continue;
				add( batchAll, table[ uIndex ] );
				if ( trancheDevice && mainDevice && *trancheDevice == *mainDevice )
					add( batchMain, table[ uIndex ] );
			}
			trancheIndices.clear();
			trancheDevice.reset();
		}

		void done()
		{
			all = std::move( batchAll );
			main = std::move( batchMain );
			batchAll.clear();
			batchMain.clear();
			bDone = true;
		}
	};

	struct Decision
	{
		bool bCrossGpu;
		const char *pszReason;
	};

	// pszOverride is AGS_STREAMSCOPE_CROSS_GPU. vulkanDevices are the primary and render
	// node ids of Streamscope's Vulkan device; the compositor may name either node.
	inline Decision decide( const char *pszOverride, std::optional<dev_t> hostMainDevice, std::span<const dev_t> vulkanDevices )
	{
		if ( pszOverride && !strcmp( pszOverride, "1" ) )
			return { true, "AGS_STREAMSCOPE_CROSS_GPU=1" };
		if ( pszOverride && !strcmp( pszOverride, "0" ) )
			return { false, "AGS_STREAMSCOPE_CROSS_GPU=0" };
		if ( !hostMainDevice )
			return { false, "the host compositor names no main device (no linux-dmabuf v4 feedback)" };
		if ( vulkanDevices.empty() )
			return { false, "the Vulkan device has no DRM node id" };
		if ( std::find( vulkanDevices.begin(), vulkanDevices.end(), *hostMainDevice ) != vulkanDevices.end() )
			return { false, "the host compositor's main device is Streamscope's Vulkan device" };
		return { true, "the host compositor's main device is another GPU" };
	}
}
