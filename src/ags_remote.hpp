// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>

// AGS_REMOTE: hand the picture of a game that is playing in Streamscope's window to a remote
// device, and take it back, without restarting the game. A root window property of Xwayland
// display 0, 8-bit STRING or UTF8_STRING, one line of space separated key=value tokens:
//
//   seq=<u32> pipewire=<socket> events=<socket> mode=<W>x<H>@<Hz> [game=<W>x<H>]
//
// Any order, each key once, nothing else. Sockets are absolute paths of at most 107 bytes with no
// whitespace. W and H are 2 to 8192 (odd values rounded down), Hz 1 to 240; game defaults to the
// mode's size. While set, Streamscope hides its window, owns its output size (W x H at Hz, the game
// screen game W x H), draws the cursor into the picture, and serves a capture node on the PipeWire
// socket. Deleting the property (or setting it empty) shows the window again and restores the
// window's output size; the capture node goes back to the session graph, or to none under
// AGS_CAPTURE_ON_DEMAND=1. Streamscope deletes the property itself after a refusal or when the
// PipeWire connection is lost. Events are lines on the events socket (see STREAMSCOPE.md).
namespace ags_remote
{
	inline uint64_t wake_offset( bool remote, uint64_t adaptive, uint64_t fixed, uint64_t interval )
	{
		return remote ? std::min( fixed, interval ) : adaptive;
	}

	// A deferred capture belongs to its fixed-refresh timer tick even if dispatch
	// or the frame callbacks run late. Immediate and VRR captures have no such tick.
	inline uint64_t capture_clock( uint64_t now, uint64_t scheduledWake )
	{
		return scheduledWake ? scheduledWake : now;
	}

	// The Wayland window's xdg_toplevel while hidden. An unmapped toplevel still has a taskbar entry
	// on KDE, so a remote destroys it (the surface stays) and makes it again, with the same app id,
	// title and icon, when the window is wanted. Hidden without a remote keeps the toplevel.
	enum class Toplevel { Keep, Drop, Create };

	inline Toplevel toplevel_step( bool visible, bool remote, bool exists )
	{
		if ( exists )
			return !visible && remote ? Toplevel::Drop : Toplevel::Keep;
		return visible || !remote ? Toplevel::Create : Toplevel::Keep;
	}

	// One per connection. Both X11 and XDG queue the content buffer before scaling.
	struct RenderSize
	{
		int width = 0, height = 0;

		bool Update( int w, int h )
		{
			if ( w <= 0 || h <= 0 || ( w == 1 && h == 1 ) || ( w == width && h == height ) )
				return false;
			width = w;
			height = h;
			return true;
		}
	};

	struct Request
	{
		uint32_t seq = 0;
		std::string pipewire, events;
		uint32_t width = 0, height = 0;
		int refresh_mhz = 0;
		uint32_t game_width = 0, game_height = 0;

		bool operator==( const Request & ) const = default;
	};

	// clear: no remote. reason: refused; seq and events are filled when they parsed, for the reply.
	struct Parsed
	{
		bool clear = false;
		Request request;
		const char *reason = nullptr;
	};

	inline bool parse_u32( std::string_view text, uint32_t &value )
	{
		if ( text.empty() )
			return false;
		auto [end, error] = std::from_chars( text.data(), text.data() + text.size(), value );
		return error == std::errc() && end == text.data() + text.size();
	}

	// "<W>x<H>", each 2..8192, rounded down to even.
	inline bool parse_size( std::string_view text, uint32_t &width, uint32_t &height )
	{
		const size_t x = text.find( 'x' );
		if ( x == std::string_view::npos || !parse_u32( text.substr( 0, x ), width ) || !parse_u32( text.substr( x + 1 ), height ) )
			return false;
		if ( width < 2 || height < 2 || width > 8192 || height > 8192 )
			return false;
		width &= ~1u;
		height &= ~1u;
		return true;
	}

	// sockaddr_un.sun_path holds 108 bytes with the terminator.
	inline bool valid_socket( std::string_view path )
	{
		return path.size() >= 2 && path.size() <= 107 && path[0] == '/' && path.find( '\0' ) == std::string_view::npos;
	}

	inline Parsed parse( std::string_view text )
	{
		Parsed result;
		Request &r = result.request;
		bool bSeq = false, bPipewire = false, bEvents = false, bMode = false, bGame = false;
		bool bEmpty = true;
		const char *reason = nullptr;

		size_t pos = 0;
		while ( pos < text.size() )
		{
			if ( text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\n' )
			{
				pos++;
				continue;
			}
			size_t end = text.find_first_of( " \t\n", pos );
			if ( end == std::string_view::npos )
				end = text.size();
			const std::string_view token = text.substr( pos, end - pos );
			pos = end;
			bEmpty = false;

			const size_t eq = token.find( '=' );
			const std::string_view key = token.substr( 0, eq );
			const std::string_view value = eq == std::string_view::npos ? std::string_view{} : token.substr( eq + 1 );
			bool bOk = false;
			if ( eq == std::string_view::npos )
				bOk = false;
			else if ( key == "seq" && !bSeq )
				bOk = bSeq = parse_u32( value, r.seq );
			else if ( key == "pipewire" && !bPipewire && valid_socket( value ) )
			{
				r.pipewire = value;
				bOk = bPipewire = true;
			}
			else if ( key == "events" && !bEvents && valid_socket( value ) )
			{
				r.events = value;
				bOk = bEvents = true;
			}
			else if ( key == "mode" && !bMode )
			{
				const size_t at = value.find( '@' );
				uint32_t hz = 0;
				bOk = bMode = at != std::string_view::npos && parse_size( value.substr( 0, at ), r.width, r.height ) &&
				              parse_u32( value.substr( at + 1 ), hz ) && hz >= 1 && hz <= 240;
				r.refresh_mhz = int( hz ) * 1000;
			}
			else if ( key == "game" && !bGame )
				bOk = bGame = parse_size( value, r.game_width, r.game_height );
			if ( !bOk )
				reason = "format";
		}

		if ( bEmpty )
		{
			result.clear = true;
			return result;
		}
		if ( !reason && !( bSeq && bPipewire && bEvents && bMode ) )
			reason = "format";
		if ( !reason && !bGame )
		{
			r.game_width = r.width;
			r.game_height = r.height;
		}
		result.reason = reason;
		return result;
	}

	// The output and game screen sizes Streamscope uses.
	struct Mode
	{
		uint32_t width = 0, height = 0;
		int refresh_mhz = 0, nested_refresh_mhz = 0;
		int game_width = 0, game_height = 0;

		bool operator==( const Mode & ) const = default;
	};

	inline Mode mode_of( const Request &r )
	{
		return { r.width, r.height, r.refresh_mhz, r.refresh_mhz, int( r.game_width ), int( r.game_height ) };
	}

	// Who owns the output size. The window owns it until a remote begins; from then on the
	// window's own size changes (configures, refresh) are only remembered, and end() hands back
	// the window's latest mode to apply again.
	class Output
	{
	public:
		bool Remote() const { return m_bRemote; }

		// The first begin remembers the window's mode; a later one (a new remote) keeps it.
		Mode Begin( const Mode &current, const Request &r )
		{
			if ( !m_bRemote )
				m_Window = current;
			m_bRemote = true;
			return mode_of( r );
		}

		// Returns true when the window may apply the size now.
		bool WindowSize( uint32_t width, uint32_t height )
		{
			if ( !m_bRemote )
				return true;
			m_Window.width = width;
			m_Window.height = height;
			return false;
		}

		// The window's fractional scale went from den to num: a remote keeps the remembered size in step.
		bool WindowScale( uint32_t num, uint32_t den )
		{
			if ( !m_bRemote )
				return true;
			m_Window.width = m_Window.width * num / den;
			m_Window.height = m_Window.height * num / den;
			return false;
		}

		bool WindowRefresh( int refresh_mhz )
		{
			if ( !m_bRemote )
				return true;
			m_Window.refresh_mhz = refresh_mhz;
			return false;
		}

		// The window's mode to apply again, or false when no remote was active.
		bool End( Mode &window )
		{
			if ( !m_bRemote )
				return false;
			m_bRemote = false;
			window = m_Window;
			return true;
		}

	private:
		// The vblank timer only needs ownership, never the saved window mode.
		std::atomic<bool> m_bRemote{ false };
		Mode m_Window;
	};

	// Shared by the compositor thread (AGS_REMOTE) and the Wayland backend thread (configures).
	inline std::mutex g_OutputMutex;
	inline Output g_Output;

	// The Wayland backend's window size write: applied unless a remote owns the output.
	template <typename T>
	inline bool SetWindowSize( T &width, T &height, T newWidth, T newHeight )
	{
		std::lock_guard lock( g_OutputMutex );
		if ( !g_Output.WindowSize( uint32_t( newWidth ), uint32_t( newHeight ) ) )
			return false;
		width = newWidth;
		height = newHeight;
		return true;
	}

	inline bool SetWindowRefresh( int &refresh, int newRefresh )
	{
		std::lock_guard lock( g_OutputMutex );
		if ( !g_Output.WindowRefresh( newRefresh ) )
			return false;
		refresh = newRefresh;
		return true;
	}

	template <typename T>
	inline void ScaleWindowSize( T &width, T &height, uint32_t num, uint32_t den )
	{
		std::lock_guard lock( g_OutputMutex );
		if ( !g_Output.WindowScale( num, den ) )
			return;
		width = width * num / den;
		height = height * num / den;
	}

	// AGS_CAPTURE_ON_DEMAND=1: no capture node until AGS_REMOTE asks for one.
	inline bool capture_on_demand()
	{
		static const bool s_bOnDemand = []
		{
			const char *env = getenv( "AGS_CAPTURE_ON_DEMAND" );
			return env && strcmp( env, "1" ) == 0;
		}();
		return s_bOnDemand;
	}

	// The refusal reason, or null. A remote only runs under AGS_CAPTURE_ON_DEMAND=1: otherwise the
	// session node a stream is reading would be torn down by any X client.
	inline const char *refusal( const Parsed &parsed, bool bOnDemand )
	{
		if ( parsed.clear || parsed.reason )
			return parsed.reason;
		return bOnDemand ? nullptr : "on-demand";
	}
}
