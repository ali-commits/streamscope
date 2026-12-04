#include "ags_cursor.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <vector>

namespace ags_cursor
{
	static int s_nFd = -1;
	static std::atomic<bool> s_bRequested{ false };

	// Record layout, little-endian: u32 magic "AGSC", u8 kind, u8 version 1, u16 zero.
	// Image (kind 1): u64 serial, u16 width, u16 height, u16 hot x, u16 hot y, then
	// width * height premultiplied ARGB32 pixels.
	// State (kind 2): u64 serial, u8 visible, 3 zero, i32 x, i32 y, u32 picture width,
	// u32 picture height, u64 CLOCK_MONOTONIC ns.
	static constexpr uint32_t k_uMagic = 0x43534741;
	enum : uint8_t { k_eImage = 1, k_eState = 2 };

	void Init()
	{
		const char *pszFd = getenv( "AGS_CURSOR_FD" );
		if ( !pszFd )
			return;
		char *pEnd = nullptr;
		long nFd = strtol( pszFd, &pEnd, 10 );
		unsetenv( "AGS_CURSOR_FD" );
		struct stat st;
		int nType = 0;
		socklen_t uLen = sizeof( nType );
		if ( !*pszFd || *pEnd || nFd < 3 || nFd > 65535 || fstat( (int)nFd, &st ) != 0 || !S_ISSOCK( st.st_mode )
			|| getsockopt( (int)nFd, SOL_SOCKET, SO_TYPE, &nType, &uLen ) != 0 || nType != SOCK_SEQPACKET )
			return;
		fcntl( (int)nFd, F_SETFD, FD_CLOEXEC );
		fcntl( (int)nFd, F_SETFL, fcntl( (int)nFd, F_GETFL ) | O_NONBLOCK );
		s_nFd = (int)nFd;
	}

	bool Available() { return s_nFd >= 0; }
	void SetRequested( bool bRequested ) { s_bRequested = bRequested; }
	bool Requested() { return s_bRequested; }

	template <typename T>
	static void Put( std::vector<uint8_t> &out, T value )
	{
		uint8_t bytes[sizeof( T )];
		memcpy( bytes, &value, sizeof( T ) );
		out.insert( out.end(), bytes, bytes + sizeof( T ) );
	}

	static std::vector<uint8_t> Header( uint8_t eKind )
	{
		std::vector<uint8_t> out;
		Put<uint32_t>( out, k_uMagic );
		Put<uint8_t>( out, eKind );
		Put<uint8_t>( out, 1 );
		Put<uint16_t>( out, 0 );
		return out;
	}

	static bool Send( const std::vector<uint8_t> &record )
	{
		ssize_t n = send( s_nFd, record.data(), record.size(), MSG_DONTWAIT | MSG_NOSIGNAL );
		if ( n == (ssize_t)record.size() )
			return true;
		if ( n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR )
			s_nFd = -1; // The host closed its end: keep the cursor in the picture from now on.
		return false;
	}

	void Publish( const State &state, uint64_t ulNowNs )
	{
		static uint64_t s_ulSentImage = 0;
		static State s_lastState{};
		static bool s_bStateSent = false;
		if ( s_nFd < 0 )
			return;

		if ( state.bVisible && state.ulSerial != s_ulSentImage )
		{
			if ( !state.pPixels || state.nWidth <= 0 || state.nHeight <= 0 || state.nWidth > k_nMaxSide || state.nHeight > k_nMaxSide )
				return;
			std::vector<uint8_t> record = Header( k_eImage );
			Put<uint64_t>( record, state.ulSerial );
			Put<uint16_t>( record, (uint16_t)state.nWidth );
			Put<uint16_t>( record, (uint16_t)state.nHeight );
			Put<uint16_t>( record, (uint16_t)std::clamp( state.nHotX, 0, state.nWidth - 1 ) );
			Put<uint16_t>( record, (uint16_t)std::clamp( state.nHotY, 0, state.nHeight - 1 ) );
			const uint8_t *pBytes = reinterpret_cast<const uint8_t *>( state.pPixels );
			record.insert( record.end(), pBytes, pBytes + (size_t)state.nWidth * state.nHeight * 4 );
			if ( !Send( record ) )
				return;
			s_ulSentImage = state.ulSerial;
		}

		const bool bSame = s_bStateSent && s_lastState.bVisible == state.bVisible
			&& ( !state.bVisible || ( s_lastState.ulSerial == state.ulSerial && s_lastState.nX == state.nX && s_lastState.nY == state.nY ) )
			&& s_lastState.uOutputWidth == state.uOutputWidth && s_lastState.uOutputHeight == state.uOutputHeight;
		if ( bSame )
			return;
		std::vector<uint8_t> record = Header( k_eState );
		Put<uint64_t>( record, state.bVisible ? state.ulSerial : 0 );
		Put<uint8_t>( record, state.bVisible ? 1 : 0 );
		Put<uint8_t>( record, 0 );
		Put<uint16_t>( record, 0 );
		Put<int32_t>( record, state.nX );
		Put<int32_t>( record, state.nY );
		Put<uint32_t>( record, state.uOutputWidth );
		Put<uint32_t>( record, state.uOutputHeight );
		Put<uint64_t>( record, ulNowNs );
		if ( !Send( record ) )
			return;
		s_lastState = state;
		s_lastState.pPixels = nullptr;
		s_bStateSent = true;
	}
}
