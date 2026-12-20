// SPDX-License-Identifier: MIT
#include "../src/ags_output_mode.hpp"

#include <cassert>
#include <string_view>

int main()
{
	using ags_output::confirmed;
	static_assert(confirmed(true, 5, 5));
	static_assert(!confirmed(false, 5, 5));
	static_assert(confirmed(true, 6, 5));
	static_assert(!confirmed(true, 4, 5));
	static_assert(!confirmed(true, 0, 0));
	static_assert(!confirmed(true, 0, 5)); // a fresh node starts at zero
	using ags_output::Ack;
	using ags_output::acknowledgement;
	static_assert(acknowledgement(false, false, false) == Ack::Wait);
	static_assert(acknowledgement(false, true, false) == Ack::Revert);
	static_assert(acknowledgement(false, false, true) == Ack::Refuse);
	static_assert(acknowledgement(false, true, true) == Ack::Refuse);
	static_assert(acknowledgement(true, true, false) == Ack::Reply);
	using ags_output::Mode;
	using ags_output::parse;
	const Mode sdr{1280, 720, 60000, 1280, 720, 1};
	const Mode hdr{1280, 720, 60000, 1280, 720, 2};
	const uint32_t noop[]{0, 0, 0, 0, 0, 0, 1};
	assert(parse(noop, sdr).mode == sdr);
	assert(parse(noop, sdr).reason == nullptr);
	const uint32_t up[]{1921, 1081, 0, 1920, 1080, 0, 2};
	assert((parse(up, sdr).mode == Mode{1920, 1080, 60000, 1920, 1080, 1}));
	const uint32_t down[]{640, 480, 0, 640, 480, 1, 3};
	assert((parse(down, sdr).mode == Mode{640, 480, 60000, 640, 480, 1}));
	const uint32_t refresh[]{0, 0, 120, 0, 0, 2, 4};
	assert((parse(refresh, hdr).mode == Mode{1280, 720, 120000, 1280, 720, 2}));
	assert(parse(refresh, hdr).reason == nullptr);
	assert(parse(refresh, sdr).mode == sdr);
	assert(std::string_view(parse(refresh, sdr).reason) == "hdr");
	assert(parse(down, hdr).mode == hdr);
	assert(std::string_view(parse(down, hdr).reason) == "hdr");
	const uint32_t invalid[]{3840, 2160, 241, 3840, 2160, 0, 5};
	assert(parse(invalid, sdr).mode == sdr);
	assert(std::string_view(parse(invalid, sdr).reason) == "mode");
	const uint32_t legacy[]{640, 480, 30, 0, 0};
	assert((parse(legacy, hdr).mode == Mode{640, 480, 30000, 1280, 720, 2}));
}
