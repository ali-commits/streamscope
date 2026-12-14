// SPDX-License-Identifier: MIT
#include "../src/ags_identity.hpp"

#include <cassert>
#include <vector>
#include <string>

int main()
{
	using namespace ags_identity;
	assert(valid_app_id("io.ags.game.aa6ffc70469ee3dd"));
	assert(valid_app_id("A-Z_0.9"));
	assert(!valid_app_id(""));
	assert(!valid_app_id("has space"));
	assert(!valid_app_id("slash/no"));
	assert(!valid_app_id("caf\xc3\xa9"));
	assert(valid_app_id(std::string(255, 'a')));
	assert(!valid_app_id(std::string(256, 'a')));

	assert(app_id_from(nullptr) == "streamscope");
	assert(app_id_from("bad id") == "streamscope");
	assert(app_id_from("io.ags.game.x") == "io.ags.game.x");

	assert(text_from(nullptr, 15, "streamscope") == "streamscope");
	assert(text_from("", 15, "streamscope") == "streamscope");
	assert(text_from("Hades", 15, "streamscope") == "Hades");
	assert(text_from("Elden Ring Nightreign", 15, "x") == "Elden Ring Nigh");
	// 14 ASCII bytes then a 2-byte character: the character does not fit in 15.
	assert(text_from("abcdefghijklmn\xc3\xa9", 15, "x") == "abcdefghijklmn");
	// Three 3-byte characters (9 bytes) and a 4-byte one: 15 keeps the first three.
	assert(truncate_utf8("\xe3\x81\x82\xe3\x81\x84\xe3\x81\x86\xf0\x9f\x8e\xae\xe3\x81\x88", 15) ==
	       "\xe3\x81\x82\xe3\x81\x84\xe3\x81\x86\xf0\x9f\x8e\xae");
	assert(truncate_utf8("\xe3\x81\x82\xe3\x81\x84\xe3\x81\x86\xf0\x9f\x8e\xae\xe3\x81\x88", 12) ==
	       "\xe3\x81\x82\xe3\x81\x84\xe3\x81\x86");
	assert(truncate_utf8(std::string(300, 'a'), 256).size() == 256);

	// Two images, 1x1 then 2x1: the larger wins, ARGB becomes RGBA.
	Icon icon = largest_icon({1, 1, 0xff000000u, 2, 1, 0x80112233u, 0xff445566u});
	assert(icon.width == 2 && icon.height == 1);
	assert((icon.rgba == std::vector<uint8_t>{0x11, 0x22, 0x33, 0x80, 0x44, 0x55, 0x66, 0xff}));
	assert(largest_icon({}).rgba.empty());
	assert(largest_icon({4, 4, 1, 2}).rgba.empty()); // truncated
	assert(largest_icon({0, 0}).rgba.empty());
	assert(largest_icon({1, 1, 7, 9, 9}).width == 1); // trailing junk ignored

	assert(entry_with_icon("[Desktop Entry]\nName=A\nIcon=/old.png\nNoDisplay=true\n", "/new.png") ==
	       "[Desktop Entry]\nIcon=/new.png\nName=A\nNoDisplay=true\n");
	assert(entry_with_icon("[Desktop Entry]\nName=A", "/n.png") == "[Desktop Entry]\nIcon=/n.png\nName=A\n");
}
