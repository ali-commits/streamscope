// SPDX-License-Identifier: MIT
#pragma once

#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

// How AGS names the window and process of the game it runs here: AGS_STREAMSCOPE_APP_ID,
// AGS_STREAMSCOPE_TITLE and AGS_STREAMSCOPE_NAME. Unset means the Streamscope defaults.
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
}
