// SPDX-License-Identifier: MIT
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace ags_fullscreen_output
{
	// The output a nested full screen window asks for: the first of the -O names
	// ("DP-1,HDMI-A-1") that exists, else the desktop's first output in its order
	// (KDE's primary), else -1 so the compositor chooses as before.
	inline int pick( std::string_view preferred, const std::vector<std::string> &order, const std::vector<std::string> &names )
	{
		auto find = [&]( std::string_view name ) -> int
		{
			for ( size_t i = 0; i < names.size(); i++ )
				if ( !name.empty() && names[i] == name )
					return int( i );
			return -1;
		};
		while ( !preferred.empty() )
		{
			size_t comma = preferred.find( ',' );
			int found = find( preferred.substr( 0, comma ) );
			if ( found >= 0 )
				return found;
			preferred = comma == std::string_view::npos ? std::string_view{} : preferred.substr( comma + 1 );
		}
		for ( const std::string &name : order )
		{
			int found = find( name );
			if ( found >= 0 )
				return found;
		}
		return -1;
	}
}
