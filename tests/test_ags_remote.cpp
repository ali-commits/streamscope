// SPDX-License-Identifier: MIT
#include "../src/ags_remote.hpp"

#include "../src/Utils/VBlankSchedule.h"

#include <cassert>
#include <string>
#include <string_view>

using namespace ags_remote;

static bool refused( std::string_view text )
{
	const Parsed p = parse( text );
	return !p.clear && p.reason && std::string_view( p.reason ) == "format";
}

static bool remote_owns_output()
{
	std::lock_guard lock( g_OutputMutex );
	return g_Output.Remote();
}

int main()
{
	{
		// Only a remote drops the toplevel, only while hidden; wanted or no remote brings it back.
		assert( toplevel_step( false, true, true ) == Toplevel::Drop );
		assert( toplevel_step( true, true, true ) == Toplevel::Keep );
		assert( toplevel_step( false, false, true ) == Toplevel::Keep );
		assert( toplevel_step( true, false, true ) == Toplevel::Keep );
		assert( toplevel_step( false, true, false ) == Toplevel::Keep );
		assert( toplevel_step( true, true, false ) == Toplevel::Create );
		assert( toplevel_step( false, false, false ) == Toplevel::Create );
		assert( toplevel_step( true, false, false ) == Toplevel::Create );
	}
	{
		RenderSize size;
		assert( !size.Update( 0, 0 ) );
		assert( !size.Update( 1, 1 ) );
		assert( size.Update( 1920, 1080 ) );
		assert( !size.Update( 1920, 1080 ) );
		assert( !size.Update( 0, 1080 ) );
		assert( !size.Update( 1920, 0 ) );
		assert( !size.Update( 1, 1 ) );
		assert( !size.Update( 1920, 1080 ) );
		assert( size.Update( 1919, 1080 ) );
		assert( size.width == 1919 && size.height == 1080 );
		assert( size.Update( 1919, 1079 ) );
		assert( size.Update( 1920, 1080 ) );
		size = {}; // A replacement connection gets the current size again.
		assert( size.Update( 1920, 1080 ) );
	}

	// A 2 ms increase in draw lead used to pull a fresh FIFO frame
	// outside the 1 ms capture tolerance, despite consecutive targets.
	{
		constexpr uint64_t ms = 1'000'000, period = 1'000'000'000 / 60;
		constexpr uint64_t lead = 4'650'000;
		const gamescope::VBlankScheduleTime first{ 100 * ms, 100 * ms - lead, period };
		auto next = [&]( bool remote ) {
			return gamescope::VBlank::Next( {
				.ulLastVBlank = first.ulTargetVBlank, .ulInterval = period,
				.ulOffset = wake_offset( remote, lead + 2 * ms, lead, period ),
				.ulNow = first.ulTargetVBlank + 2 * ms }, first );
		};
		const auto adaptive = next( false ), fixed = next( true );
		assert( adaptive.ulTargetVBlank == fixed.ulTargetVBlank );
		const uint64_t deadline = first.ulScheduledWakeupPoint + period;
		assert( adaptive.ulScheduledWakeupPoint + ms < deadline );
		assert( fixed.ulScheduledWakeupPoint == deadline );
		assert( wake_offset( true, 0, lead, 4 * ms ) == 4 * ms );

		// Late dispatch on the first tick must not delay the second.
		// A half-rate cap still excludes the second tick.
		const uint64_t late = first.ulScheduledWakeupPoint + 2 * ms;
		assert( capture_clock( late, 0 ) == late );
		const uint64_t start = capture_clock( late, first.ulScheduledWakeupPoint );
		const uint64_t now = capture_clock( deadline, fixed.ulScheduledWakeupPoint );
		assert( now + ms < late + period );
		assert( now == start + period );
		assert( now + ms < start + 2 * period );
	}

	// Clear: unset, empty or blank.
	assert( parse( "" ).clear );
	assert( parse( "  \n" ).clear );
	assert( !parse( "" ).reason );

	// A full request, any order; game defaults to the mode's size.
	{
		const Parsed p = parse( "seq=7 pipewire=/run/user/1000/ags/pw-0 events=/run/user/1000/ags/ev mode=1920x1080@60" );
		assert( !p.clear && !p.reason );
		assert( p.request.seq == 7 );
		assert( p.request.pipewire == "/run/user/1000/ags/pw-0" );
		assert( p.request.events == "/run/user/1000/ags/ev" );
		assert( p.request.width == 1920 && p.request.height == 1080 && p.request.refresh_mhz == 60000 );
		assert( p.request.game_width == 1920 && p.request.game_height == 1080 );
	}
	{
		const Parsed p = parse( "mode=1081x2401@120 game=721x1601 events=/e pipewire=/p seq=4294967295\n" );
		assert( !p.reason );
		assert( p.request.width == 1080 && p.request.height == 2400 && p.request.refresh_mhz == 120000 );
		assert( p.request.game_width == 720 && p.request.game_height == 1600 );
		assert( p.request.seq == 4294967295u );
	}

	// Refusals; seq and events still parse for the reply.
	{
		const Parsed p = parse( "seq=3 events=/e pipewire=/p mode=1920x1080@0" );
		assert( p.reason && p.request.seq == 3 && p.request.events == "/e" );
	}
	assert( refused( "seq=1 events=/e pipewire=/p" ) );                          // no mode
	assert( refused( "seq=1 events=/e mode=1920x1080@60" ) );                    // no pipewire
	assert( refused( "seq=1 pipewire=/p mode=1920x1080@60" ) );                  // no events
	assert( refused( "events=/e pipewire=/p mode=1920x1080@60" ) );              // no seq
	assert( refused( "seq=1 seq=2 events=/e pipewire=/p mode=1920x1080@60" ) );  // twice
	assert( refused( "seq=1 events=/e pipewire=/p mode=1920x1080@60 extra=1" ) ); // unknown key
	assert( refused( "seq=1 events=/e pipewire=relative mode=1920x1080@60" ) );
	assert( refused( "seq=1 events=/e pipewire=/p mode=1920x1080@241" ) );
	assert( refused( "seq=1 events=/e pipewire=/p mode=8194x1080@60" ) );
	assert( refused( "seq=1 events=/e pipewire=/p mode=1x1080@60" ) );
	assert( refused( "seq=1 events=/e pipewire=/p mode=1920x1080" ) );
	assert( refused( "seq=1 events=/e pipewire=/p mode=1920x1080@60 game=0x0" ) );
	assert( refused( "seq=-1 events=/e pipewire=/p mode=1920x1080@60" ) );
	assert( refused( "seq=1 events=/e pipewire=/p mode=+1920x1080@60" ) );
	assert( refused( "seq=1 events pipewire=/p mode=1920x1080@60" ) );
	assert( refused( "seq=1 events=/e pipewire=/" + std::string( 107, 'a' ) + " mode=1920x1080@60" ) );
	assert( !parse( "seq=1 events=/e pipewire=/" + std::string( 106, 'a' ) + " mode=1920x1080@60" ).reason );

	// A remote runs only under AGS_CAPTURE_ON_DEMAND=1; clears and format refusals are unchanged.
	{
		const Parsed ok = parse( "seq=1 events=/e pipewire=/p mode=1920x1080@60" );
		assert( !refusal( ok, true ) );
		assert( std::string_view( refusal( ok, false ) ) == "on-demand" );
		assert( !refusal( parse( "" ), false ) );
		assert( std::string_view( refusal( parse( "seq=1" ), true ) ) == "format" );
	}

	// Output ownership: no remote applies window sizes at once.
	{
		Output o;
		assert( !o.Remote() );
		assert( o.WindowSize( 1280, 720 ) );
		assert( o.WindowRefresh( 144000 ) );
		Mode m;
		assert( !o.End( m ) );
	}
	// A remote takes the device mode, remembers the window's later configures and hands them back.
	{
		Output o;
		const Mode window{ 2560, 1440, 144000, 0, 2560, 1440 };
		const Request phone = parse( "seq=1 events=/e pipewire=/p mode=2400x1080@120" ).request;
		const Mode applied = o.Begin( window, phone );
		assert( ( applied == Mode{ 2400, 1080, 120000, 120000, 2400, 1080 } ) );
		assert( o.Remote() );
		assert( !o.WindowSize( 1920, 1080 ) );
		assert( !o.WindowRefresh( 60000 ) );
		// A fractional scale change keeps the remembered size in step (120 -> 180 is 1.5x).
		assert( !o.WindowScale( 180, 120 ) );
		assert( !o.WindowScale( 120, 180 ) );
		// A second remote (another device) keeps the window's mode.
		const Request tv = parse( "seq=2 events=/e pipewire=/p mode=3840x2160@60 game=1920x1080" ).request;
		assert( ( o.Begin( applied, tv ) == Mode{ 3840, 2160, 60000, 60000, 1920, 1080 } ) );
		Mode back;
		assert( o.End( back ) );
		assert( ( back == Mode{ 1920, 1080, 60000, 0, 2560, 1440 } ) );
		assert( !o.Remote() );
		assert( o.WindowSize( 800, 600 ) );
		assert( o.WindowRefresh( 144000 ) );
		assert( o.WindowScale( 180, 120 ) );
	}
	{
		Output o;
		o.Begin( Mode{ 1000, 600, 60000, 0, 1000, 600 }, parse( "seq=1 events=/e pipewire=/p mode=100x100@30" ).request );
		assert( !o.WindowScale( 180, 120 ) );
		Mode back;
		assert( o.End( back ) && back.width == 1500 && back.height == 900 );
	}
	// The shared writers. The hard rule: with no remote, every window write goes through unchanged.
	{
		uint32_t w = 10, h = 20;
		int hz = 60000;
		assert( SetWindowSize( w, h, 30u, 40u ) && w == 30 && h == 40 );
		assert( SetWindowRefresh( hz, 120000 ) && hz == 120000 );
		ScaleWindowSize( w, h, 180, 120 );
		assert( w == 45 && h == 60 );
		ScaleWindowSize( w, h, 120, 180 );
		assert( w == 30 && h == 40 );
		{
			std::lock_guard lock( g_OutputMutex );
			g_Output.Begin( Mode{ w, h, hz, 0, 30, 40 }, parse( "seq=1 events=/e pipewire=/p mode=100x100@30" ).request );
		}
		assert( remote_owns_output() );
		assert( !SetWindowSize( w, h, 50u, 60u ) && w == 30 && h == 40 );
		assert( !SetWindowRefresh( hz, 90000 ) && hz == 120000 );
		Mode back;
		{
			std::lock_guard lock( g_OutputMutex );
			assert( g_Output.End( back ) );
		}
		assert( back.width == 50 && back.height == 60 && back.refresh_mhz == 90000 );
		// After End the window owns the output again.
		assert( !remote_owns_output() );
		assert( SetWindowSize( w, h, 70u, 80u ) && w == 70 && h == 80 );
		assert( SetWindowRefresh( hz, 144000 ) && hz == 144000 );
	}
	return 0;
}
