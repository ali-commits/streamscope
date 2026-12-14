// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

// How AGS names the window and process of the game it runs here: AGS_STREAMSCOPE_APP_ID,
// AGS_STREAMSCOPE_TITLE and AGS_STREAMSCOPE_NAME. Unset means the Streamscope defaults.
// AGS_STREAMSCOPE_DESKTOP_ENTRY and AGS_STREAMSCOPE_ICON_STEM: the game window's own icon is
// saved as <stem>-<n>.png and the entry's Icon= line points at it, for shells that take the
// icon from the desktop entry and ignore xdg_toplevel_icon (GNOME).
namespace ags_identity
{
	inline bool valid_app_id(std::string_view id)
	{
		if (id.empty() || id.size() > 255)
			return false;
		for (char c : id)
			if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
			      c == '.' || c == '_' || c == '-'))
				return false;
		return true;
	}

	// Cut to at most max bytes without splitting a UTF-8 character.
	inline std::string truncate_utf8(std::string_view s, size_t max)
	{
		if (s.size() <= max)
			return std::string(s);
		size_t n = max;
		while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80)
			n--;
		return std::string(s.substr(0, n));
	}

	inline std::string app_id_from(const char *env)
	{
		if (env && valid_app_id(env))
			return env;
		if (env)
			fprintf(stderr, "[streamscope] AGS_STREAMSCOPE_APP_ID ignored: not 1-255 bytes of [A-Za-z0-9._-]\n");
		return "streamscope";
	}

	inline std::string text_from(const char *env, size_t max, const char *fallback)
	{
		return env && *env ? truncate_utf8(env, max) : fallback;
	}

	inline const std::string &app_id()
	{
		static const std::string s = app_id_from(getenv("AGS_STREAMSCOPE_APP_ID"));
		return s;
	}
	// The window title when the focused game has none.
	inline const std::string &title()
	{
		static const std::string s = text_from(getenv("AGS_STREAMSCOPE_TITLE"), 256, "Streamscope");
		return s;
	}
	// The main thread's comm, which ps and system monitors show (Linux allows 15 bytes).
	inline const std::string &process_name()
	{
		static const std::string s = text_from(getenv("AGS_STREAMSCOPE_NAME"), 15, "streamscope");
		return s;
	}

	inline const std::string &desktop_entry()
	{
		static const std::string s = text_from(getenv("AGS_STREAMSCOPE_DESKTOP_ENTRY"), 4096, "");
		return s;
	}
	inline const std::string &icon_stem()
	{
		static const std::string s = text_from(getenv("AGS_STREAMSCOPE_ICON_STEM"), 4096, "");
		return s;
	}

	struct Icon
	{
		uint32_t width = 0, height = 0;
		std::vector<uint8_t> rgba;
	};

	// The largest image in a _NET_WM_ICON value ([w, h, w*h ARGB pixels]...), as RGBA bytes.
	// Empty when the value holds no whole image.
	inline Icon largest_icon(const std::vector<uint32_t> &value)
	{
		size_t best = 0, bestArea = 0;
		for (size_t i = 0; i + 2 <= value.size();)
		{
			uint64_t w = value[i], h = value[i + 1], area = w * h;
			if (w == 0 || h == 0 || w > 1024 || h > 1024 || area > value.size() - i - 2)
				break;
			if (area > bestArea)
				best = i, bestArea = area;
			i += 2 + area;
		}
		Icon icon;
		if (!bestArea)
			return icon;
		icon.width = value[best];
		icon.height = value[best + 1];
		icon.rgba.reserve(bestArea * 4);
		for (size_t p = 0; p < bestArea; p++)
		{
			uint32_t argb = value[best + 2 + p];
			icon.rgba.insert(icon.rgba.end(), {uint8_t(argb >> 16), uint8_t(argb >> 8), uint8_t(argb), uint8_t(argb >> 24)});
		}
		return icon;
	}

	// The desktop entry text with one Icon= line, set to icon, right under [Desktop Entry].
	inline std::string entry_with_icon(std::string_view entry, std::string_view icon)
	{
		std::string out;
		size_t pos = 0;
		while (pos < entry.size())
		{
			size_t end = entry.find('\n', pos);
			if (end == std::string_view::npos)
				end = entry.size();
			std::string_view l = entry.substr(pos, end - pos);
			pos = end + 1;
			if (l.substr(0, 5) == "Icon=")
				continue;
			out.append(l).append("\n");
			if (l == "[Desktop Entry]")
				out.append("Icon=").append(icon).append("\n");
		}
		return out;
	}
}
