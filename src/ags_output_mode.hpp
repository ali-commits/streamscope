// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <span>

namespace ags_output
{
	// A confirmation belongs to exactly one request on a live node.
	// The settled counter only grows on a node, so a later ticket confirms an earlier one.
	constexpr bool confirmed(bool live, uint64_t settled, uint64_t requested)
	{
		return live && requested != 0 && settled >= requested;
	}

	// An expired or superseded request must never release capture onto
	// a node that has not confirmed its format yet. An expired one also puts
	// the output back (Revert), so the host's restore finds the mode it records;
	// a superseded one leaves the output to the newer request.
	enum class Ack { Wait, Reply, Refuse, Revert };
	constexpr Ack acknowledgement(bool settled, bool expired, bool superseded)
	{
		if (settled)
			return Ack::Reply;
		if (superseded)
			return Ack::Refuse;
		return expired ? Ack::Revert : Ack::Wait;
	}

	struct Mode
	{
		uint32_t width, height;
		int refresh_mhz, game_width, game_height;
		unsigned hdr;

		bool operator==(const Mode &) const = default;
	};

	struct Change
	{
		Mode mode;
		const char *reason = nullptr;
	};

	inline Change parse(std::span<const uint32_t> values, Mode current)
	{
		if (values.size() < 5 || values.size() > 7 ||
		    values[0] > 8192 || values[1] > 8192 || values[2] > 240 ||
		    values[3] > 8192 || values[4] > 8192)
			return {current, "mode"};

		const unsigned hdr = values.size() >= 6 ? values[5] : 0;
		if (hdr > 2)
			return {current, "mode"};
		// The PipeWire node advertises a launch-time format set. Changing its bit
		// depth would also require retiring buffers shared with the compositor
		// and coordinating new import caps with the capture worker.
		if (hdr != 0 && hdr != current.hdr)
			return {current, "hdr"};

		if (values[0] >= 2 && values[1] >= 2)
		{
			current.width = values[0] & ~1u;
			current.height = values[1] & ~1u;
		}
		if (values[2] != 0)
			current.refresh_mhz = int(values[2]) * 1000;
		if (values[3] >= 2 && values[4] >= 2)
		{
			current.game_width = int(values[3] & ~1u);
			current.game_height = int(values[4] & ~1u);
		}
		return {current};
	}
}
