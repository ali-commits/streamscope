#include "backend.h"
#include "rendervulkan.hpp"
#include "wlserver.hpp"
#include "vblankmanager.hpp"
#include "steamcompmgr.hpp"
#include "edid.h"
#include "Utils/Defer.h"
#include "Utils/Algorithm.h"
#include "convar.h"
#include "main.hpp"
#include "refresh_rate.h"
#include "waitable.h"
#include "Utils/TempFiles.h"
#include "ags_identity.hpp"
#include "ags_dmabuf_feedback.hpp"
#include "ags_cross_gpu.hpp"
#include "ags_follow_window.hpp"
#include "ags_remote.hpp"
#include "ags_fullscreen_output.hpp"

#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <csignal>
#include <sys/mman.h>
#include <sys/sysmacros.h>
#include <fcntl.h>
#include <poll.h>
#include <array>
#include <condition_variable>
#include <thread>
#include <xf86drm.h>
#include <linux/input-event-codes.h>
#include <xkbcommon/xkbcommon.h>
#include <libdecor.h>

#include "wlr_begin.hpp"
#include <wayland-client.h>
#include <xdg-shell-client-protocol.h>
#include <linux-dmabuf-v1-client-protocol.h>
#include <viewporter-client-protocol.h>
#include <single-pixel-buffer-v1-client-protocol.h>
#include <presentation-time-client-protocol.h>
#include <frog-color-management-v1-client-protocol.h>
#include <color-management-v1-client-protocol.h>
#include <pointer-constraints-unstable-v1-client-protocol.h>
#include <relative-pointer-unstable-v1-client-protocol.h>
#include <primary-selection-unstable-v1-client-protocol.h>
#include <kde-output-order-v1-client-protocol.h>
#include <fractional-scale-v1-client-protocol.h>
#include <xdg-toplevel-icon-v1-client-protocol.h>
#include <linux-drm-syncobj-v1-client-protocol.h>
#include "wlr_end.hpp"

#include "drm_include.h"

#define WL_FRACTIONAL_SCALE_DENOMINATOR 120

extern int g_nPreferredOutputWidth;
extern int g_nPreferredOutputHeight;
extern bool g_bForceHDR10OutputDebug;
extern bool g_bBorderlessOutputWindow;
extern gamescope::ConVar<bool> cv_adaptive_sync;

extern gamescope::ConVar<bool> cv_composite_force;
extern bool g_bColorSliderInUse;
extern bool fadingOut;
extern std::string g_reshade_effect;

using namespace std::literals;

static LogScope xdg_log( "xdg_backend" );

static const char *GAMESCOPE_proxy_tag = "gamescope-proxy";
static const char *GAMESCOPE_plane_tag = "gamescope-plane";
static const char *GAMESCOPE_toplevel_tag = "gamescope-toplevel";

template <typename Func, typename... Args>
auto CallWithAllButLast(Func pFunc, Args&&... args)
{
    auto Forwarder = [&] <typename Tuple, size_t... idx> (Tuple&& tuple, std::index_sequence<idx...>)
    {
        return pFunc(std::get<idx>(std::forward<Tuple>(tuple))...);
    };
    return Forwarder(std::forward_as_tuple(args...), std::make_index_sequence<sizeof...(Args) - 1>());
}

static inline uint32_t WaylandScaleToPhysical( uint32_t pValue, uint32_t pFactor ) {
    return pValue * pFactor / WL_FRACTIONAL_SCALE_DENOMINATOR;
}
static inline uint32_t WaylandScaleToLogical( uint32_t pValue, uint32_t pFactor ) {
    return div_roundup( pValue * WL_FRACTIONAL_SCALE_DENOMINATOR, pFactor );
}

[[maybe_unused]] static bool IsGamescopeProxy( void *pProxy ) {
	// HACK: this probably should never be called with a null pointer, but it
	// was happening after a window was closed.
	if ( !pProxy )
		return false;

	const char* const* pTag = wl_proxy_get_tag( (wl_proxy *)pProxy );

	return pTag == &GAMESCOPE_proxy_tag ||
		pTag == &GAMESCOPE_plane_tag ||
		pTag == &GAMESCOPE_toplevel_tag;
}

[[maybe_unused]] static bool IsGamescopePlane( wl_surface *pSurface ) {
	// HACK: this probably should never be called with a null pointer, but it
	// was happening after a window was closed.
	if ( !pSurface )
		return false;
	const char* const* pTag = wl_proxy_get_tag( (wl_proxy *)pSurface );

	return pTag == &GAMESCOPE_plane_tag ||
		pTag == &GAMESCOPE_toplevel_tag;
}

static bool IsGamescopeToplevel( wl_surface *pSurface ) {
	// HACK: this probably should never be called with a null pointer, but it
	// was happening after a window was closed.
	return pSurface && (wl_proxy_get_tag( (wl_proxy *)pSurface ) == &GAMESCOPE_toplevel_tag);
}

#define WAYLAND_NULL() []<typename... Args> ( void *pData, Args... args ) { }
#define WAYLAND_USERDATA_TO_THIS(type, name) []<typename... Args> ( void *pData, Args... args ) { type *pThing = (type *)pData; pThing->name( std::forward<Args>(args)... ); }

// Libdecor puts its userdata ptr at the end... how fun! I shouldn't have spent so long writing this total atrocity to mankind.
#define LIBDECOR_USERDATA_TO_THIS(type, name) []<typename... Args> ( Args... args ) { type *pThing = (type *)std::get<sizeof...(Args)-1>(std::forward_as_tuple(args...)); CallWithAllButLast([&]<typename... Args2>(Args2... args2){ pThing->name(std::forward<Args2>(args2)...); }, std::forward<Args>(args)...); }

extern gamescope::ConVar<bool> cv_hdr_enabled;

namespace gamescope
{
    extern std::shared_ptr<INestedHints::CursorInfo> GetX11HostCursor();

    gamescope::ConVar<bool> cv_wayland_mouse_warp_without_keyboard_focus( "wayland_mouse_warp_without_keyboard_focus", true, "Should we only forward mouse warps to the app when we have keyboard focus?" );
    gamescope::ConVar<bool> cv_wayland_mouse_relmotion_without_keyboard_focus( "wayland_mouse_relmotion_without_keyboard_focus", false, "Should we only forward mouse relative motion to the app when we have keyboard focus?" );
    gamescope::ConVar<bool> cv_wayland_use_modifiers( "wayland_use_modifiers", true, "Use DMA-BUF modifiers?" );

    gamescope::ConVar<float> cv_wayland_hdr10_saturation_scale( "wayland_hdr10_saturation_scale", 1.0, "Saturation scale for HDR10 content by gamut expansion. 1.0 - 1.2 is a good range to play with." );

    class CWaylandConnector;
    class CWaylandPlane;
    class CWaylandBackend;
    class CWaylandFb;

    struct WaylandPlaneState
    {
        wl_buffer *pBuffer;
        int32_t nDestX;
        int32_t nDestY;
        double flSrcX;
        double flSrcY;
        double flSrcWidth;
        double flSrcHeight;
        int32_t nDstWidth;
        int32_t nDstHeight;
        GamescopeAppTextureColorspace eColorspace;
        std::shared_ptr<gamescope::BackendBlob> pHDRMetadata;
        bool bOpaque;
        uint32_t uFractionalScale;
    };

    inline std::optional<WaylandPlaneState> ClipPlane( const WaylandPlaneState &state )
    {
        int32_t nClippedDstWidth  = std::min<int32_t>( g_nOutputWidth,  state.nDstWidth  + state.nDestX ) - state.nDestX;
        int32_t nClippedDstHeight = std::min<int32_t>( g_nOutputHeight, state.nDstHeight + state.nDestY ) - state.nDestY;

        // A plane that starts past the edge of the output clips away to nothing.
        // Viewport source and destination sizes must be positive, so present no buffer at all.
        if ( nClippedDstWidth <= 0 || nClippedDstHeight <= 0 )
            return std::nullopt;

        double flClippedSrcWidth  = state.flSrcWidth  * ( nClippedDstWidth  / double( state.nDstWidth ) );
        double flClippedSrcHeight = state.flSrcHeight * ( nClippedDstHeight / double( state.nDstHeight ) );

        WaylandPlaneState outState = state;
        outState.nDstWidth   = nClippedDstWidth;
        outState.nDstHeight  = nClippedDstHeight;
        outState.flSrcWidth  = flClippedSrcWidth;
        outState.flSrcHeight = flClippedSrcHeight;
        return outState;
    }

    static int CreateShmBuffer( uint32_t uSize, void *pData )
    {
        char szShmBufferPath[ PATH_MAX ];
        int nFd = MakeTempFile( szShmBufferPath, k_szGamescopeTempShmTemplate );
        if ( nFd < 0 )
            return -1;

        if ( ftruncate( nFd, uSize ) < 0 )
        {
            close( nFd );
            return -1;
        }

        if ( pData )
        {
            void *pMappedData = mmap( nullptr, uSize, PROT_READ | PROT_WRITE, MAP_SHARED, nFd, 0 );
            if ( pMappedData == MAP_FAILED )
            {
                close( nFd );
                return -1;
            }
            defer( munmap( pMappedData, uSize ) );

            memcpy( pMappedData, pData, uSize );
        }

        return nFd;
    }

    struct WaylandPlaneColorState
    {
        GamescopeAppTextureColorspace eColorspace;
        std::shared_ptr<gamescope::BackendBlob> pHDRMetadata;

        bool operator ==( const WaylandPlaneColorState &other ) const = default;
        bool operator !=( const WaylandPlaneColorState &other ) const = default;
    };

    class CWaylandPlane
    {
    public:
        CWaylandPlane( CWaylandConnector *pBackend );
        ~CWaylandPlane();

        bool Init( CWaylandPlane *pParent, CWaylandPlane *pSiblingBelow );

        uint32_t GetScale() const;

        void Present( std::optional<WaylandPlaneState> oState );
        void Present( const FrameInfo_t::Layer_t *pLayer );

        void CommitLibDecor( libdecor_configuration *pConfiguration );
        void RequestDecorCommit() { m_bNeedsDecorCommit = true; }
        // Not fullscreen, maximized or tiled: the host leaves the size to us.
        bool IsFloating() const
        {
            return !( m_eWindowState & ( LIBDECOR_WINDOW_STATE_FULLSCREEN | LIBDECOR_WINDOW_STATE_MAXIMIZED |
                LIBDECOR_WINDOW_STATE_TILED_LEFT | LIBDECOR_WINDOW_STATE_TILED_RIGHT | LIBDECOR_WINDOW_STATE_TILED_TOP | LIBDECOR_WINDOW_STATE_TILED_BOTTOM ) );
        }
        void Commit();
        // The taskbar entry is the toplevel: drop it while a remote has the window hidden.
        bool HasToplevel() const { return m_pFrame != nullptr; }
        void DropToplevel();
        void CreateToplevel();
        void SetTitle( const std::string &szTitle );

        wl_surface *GetSurface() const { return m_pSurface; }
        libdecor_frame *GetFrame() const { return m_pFrame; }
        xdg_toplevel *GetXdgToplevel() const;

        // The largest desktop output the window is on (physical pixels), 0x0 when unknown. Any thread.
        std::pair<uint32_t, uint32_t> OutputSize() const { uint64_t ul = m_ulOutputSize; return { uint32_t( ul >> 32 ), uint32_t( ul ) }; }

        std::optional<WaylandPlaneState> GetCurrentState() { std::unique_lock lock( m_PlaneStateLock ); return m_oCurrentPlaneState; }

        // Cross-GPU explicit sync: sent with the next buffer attach only (the protocol
        // refuses points without a buffer), then forgotten either way.
        struct SyncPoints
        {
            wp_linux_drm_syncobj_surface_v1 *pSurface;
            wp_linux_drm_syncobj_timeline_v1 *pAcquire;
            uint64_t ulAcquire;
            wp_linux_drm_syncobj_timeline_v1 *pRelease;
            uint64_t ulRelease;
        };
        void SetSyncPoints( const SyncPoints &points ) { m_oSyncPoints = points; }
        // Whether the last Present attached a buffer.
        bool LastPresentAttached() const { return m_bLastPresentAttached; }

        void UpdateVRRRefreshRate();

    private:

        void Wayland_Surface_Enter( wl_surface *pSurface, wl_output *pOutput );
        void Wayland_Surface_Leave( wl_surface *pSurface, wl_output *pOutput );
        static const wl_surface_listener s_SurfaceListener;

        void LibDecor_Frame_Configure( libdecor_frame *pFrame, libdecor_configuration *pConfiguration );
        void LibDecor_Frame_Close( libdecor_frame *pFrame );
        void LibDecor_Frame_Commit( libdecor_frame *pFrame );
        void LibDecor_Frame_DismissPopup( libdecor_frame *pFrame, const char *pSeatName );
        static libdecor_frame_interface s_LibDecorFrameInterface;

        void Wayland_PresentationFeedback_SyncOutput( struct wp_presentation_feedback *pFeedback, wl_output *pOutput );
        void Wayland_PresentationFeedback_Presented( struct wp_presentation_feedback *pFeedback, uint32_t uTVSecHi, uint32_t uTVSecLo, uint32_t uTVNSec, uint32_t uRefresh, uint32_t uSeqHi, uint32_t uSeqLo, uint32_t uFlags );
        void Wayland_PresentationFeedback_Discarded( struct wp_presentation_feedback *pFeedback );
        static const wp_presentation_feedback_listener s_PresentationFeedbackListener;

        void Wayland_FrogColorManagedSurface_PreferredMetadata(
            frog_color_managed_surface *pFrogSurface,
            uint32_t uTransferFunction,
            uint32_t uOutputDisplayPrimaryRedX,
            uint32_t uOutputDisplayPrimaryRedY,
            uint32_t uOutputDisplayPrimaryGreenX,
            uint32_t uOutputDisplayPrimaryGreenY,
            uint32_t uOutputDisplayPrimaryBlueX,
            uint32_t uOutputDisplayPrimaryBlueY,
            uint32_t uOutputWhitePointX,
            uint32_t uOutputWhitePointY,
            uint32_t uMaxLuminance,
            uint32_t uMinLuminance,
            uint32_t uMaxFullFrameLuminance );
        static const frog_color_managed_surface_listener s_FrogColorManagedSurfaceListener;

        void Wayland_WPColorManagementSurfaceFeedback_PreferredChanged( wp_color_management_surface_feedback_v1 *pColorManagementSurface, unsigned int data );
        static const wp_color_management_surface_feedback_v1_listener s_WPColorManagementSurfaceListener;
        void UpdateWPPreferredColorManagement();

        void Wayland_WPImageDescriptionInfo_Done( wp_image_description_info_v1 *pImageDescInfo );
        void Wayland_WPImageDescriptionInfo_ICCFile( wp_image_description_info_v1 *pImageDescInfo, int32_t nICCFd, uint32_t uICCSize );
        void Wayland_WPImageDescriptionInfo_Primaries( wp_image_description_info_v1 *pImageDescInfo, int32_t nRedX, int32_t nRedY, int32_t nGreenX, int32_t nGreenY, int32_t nBlueX, int32_t nBlueY, int32_t nWhiteX, int32_t nWhiteY );
        void Wayland_WPImageDescriptionInfo_PrimariesNamed( wp_image_description_info_v1 *pImageDescInfo, uint32_t uPrimaries );
        void Wayland_WPImageDescriptionInfo_TFPower( wp_image_description_info_v1 *pImageDescInfo, uint32_t uExp);
        void Wayland_WPImageDescriptionInfo_TFNamed( wp_image_description_info_v1 *pImageDescInfo, uint32_t uTF);
        void Wayland_WPImageDescriptionInfo_Luminances( wp_image_description_info_v1 *pImageDescInfo, uint32_t uMinLum, uint32_t uMaxLum, uint32_t uRefLum );
        void Wayland_WPImageDescriptionInfo_TargetPrimaries( wp_image_description_info_v1 *pImageDescInfo, int32_t nRedX, int32_t nRedY, int32_t nGreenX, int32_t nGreenY, int32_t nBlueX, int32_t nBlueY, int32_t nWhiteX, int32_t nWhiteY );
        void Wayland_WPImageDescriptionInfo_TargetLuminance( wp_image_description_info_v1 *pImageDescInfo, uint32_t uMinLum, uint32_t uMaxLum );
        void Wayland_WPImageDescriptionInfo_Target_MaxCLL( wp_image_description_info_v1 *pImageDescInfo, uint32_t uMaxCLL );
        void Wayland_WPImageDescriptionInfo_Target_MaxFALL( wp_image_description_info_v1 *pImageDescInfo, uint32_t uMaxFALL );
        static const wp_image_description_info_v1_listener s_ImageDescriptionInfoListener;

        void Wayland_FractionalScale_PreferredScale( wp_fractional_scale_v1 *pFractionalScale, uint32_t uScale );
        static const wp_fractional_scale_v1_listener s_FractionalScaleListener;

        CWaylandConnector *m_pConnector = nullptr;
        CWaylandBackend *m_pBackend = nullptr;

        CWaylandPlane *m_pParent = nullptr;
        wl_surface *m_pSurface = nullptr;
        wp_viewport *m_pViewport = nullptr;
        frog_color_managed_surface *m_pFrogColorManagedSurface = nullptr;
        wp_color_management_surface_v1 *m_pWPColorManagedSurface = nullptr;
        wp_color_management_surface_feedback_v1 *m_pWPColorManagedSurfaceFeedback = nullptr;
        wp_fractional_scale_v1 *m_pFractionalScale = nullptr;
        wl_subsurface *m_pSubsurface = nullptr;
        libdecor_frame *m_pFrame = nullptr;
        std::string m_szTitle = ags_identity::title();
        libdecor_window_state m_eWindowState = LIBDECOR_WINDOW_STATE_NONE;
        std::vector<wl_output *> m_pOutputs;
        std::atomic<uint64_t> m_ulOutputSize = { 0 };
        bool m_bNeedsDecorCommit = false;
        bool m_bUnmappedAwaitingConfigure = false;
        bool m_bToplevelStateReset = false;
        bool m_bHasAttachedBuffer = false;
        uint32_t m_uFractionalScale = 120;
        bool m_bHasRecievedScale = false;

        std::optional<WaylandPlaneColorState> m_ColorState{};
        float m_flPreviousSaturationScale = 1.0f;
        wp_image_description_v1 *m_pCurrentImageDescription = nullptr;

        std::mutex m_PlaneStateLock;
        std::optional<WaylandPlaneState> m_oCurrentPlaneState;

        std::optional<SyncPoints> m_oSyncPoints;
        bool m_bLastPresentAttached = false;
    };
    const wl_surface_listener CWaylandPlane::s_SurfaceListener =
    {
        .enter = WAYLAND_USERDATA_TO_THIS( CWaylandPlane, Wayland_Surface_Enter ),
        .leave = WAYLAND_USERDATA_TO_THIS( CWaylandPlane, Wayland_Surface_Leave ),
        .preferred_buffer_scale = WAYLAND_NULL(),
        .preferred_buffer_transform = WAYLAND_NULL(),
    };
    // Can't be const, libdecor api bad...
    libdecor_frame_interface CWaylandPlane::s_LibDecorFrameInterface =
    {
	    .configure     = LIBDECOR_USERDATA_TO_THIS( CWaylandPlane, LibDecor_Frame_Configure ),
        .close         = LIBDECOR_USERDATA_TO_THIS( CWaylandPlane, LibDecor_Frame_Close ),
        .commit        = LIBDECOR_USERDATA_TO_THIS( CWaylandPlane, LibDecor_Frame_Commit ),
        .dismiss_popup = LIBDECOR_USERDATA_TO_THIS( CWaylandPlane, LibDecor_Frame_DismissPopup ),
    };
    const wp_presentation_feedback_listener CWaylandPlane::s_PresentationFeedbackListener =
    {
        .sync_output = WAYLAND_USERDATA_TO_THIS( CWaylandPlane, Wayland_PresentationFeedback_SyncOutput ),
        .presented   = WAYLAND_USERDATA_TO_THIS( CWaylandPlane, Wayland_PresentationFeedback_Presented ),
        .discarded   = WAYLAND_USERDATA_TO_THIS( CWaylandPlane, Wayland_PresentationFeedback_Discarded ),
    };
    const frog_color_managed_surface_listener CWaylandPlane::s_FrogColorManagedSurfaceListener =
    {
        .preferred_metadata = WAYLAND_USERDATA_TO_THIS( CWaylandPlane, Wayland_FrogColorManagedSurface_PreferredMetadata ),
    };
    const wp_color_management_surface_feedback_v1_listener CWaylandPlane::s_WPColorManagementSurfaceListener =
    {
        .preferred_changed = WAYLAND_USERDATA_TO_THIS( CWaylandPlane, Wayland_WPColorManagementSurfaceFeedback_PreferredChanged ),
    };
    const wp_image_description_info_v1_listener CWaylandPlane::s_ImageDescriptionInfoListener =
    {
        .done = WAYLAND_USERDATA_TO_THIS( CWaylandPlane, Wayland_WPImageDescriptionInfo_Done ),
        .icc_file = WAYLAND_USERDATA_TO_THIS( CWaylandPlane, Wayland_WPImageDescriptionInfo_ICCFile ),
        .primaries = WAYLAND_USERDATA_TO_THIS( CWaylandPlane, Wayland_WPImageDescriptionInfo_Primaries ),
        .primaries_named = WAYLAND_USERDATA_TO_THIS( CWaylandPlane, Wayland_WPImageDescriptionInfo_PrimariesNamed ),
        .tf_power = WAYLAND_USERDATA_TO_THIS( CWaylandPlane, Wayland_WPImageDescriptionInfo_TFPower ),
        .tf_named = WAYLAND_USERDATA_TO_THIS( CWaylandPlane, Wayland_WPImageDescriptionInfo_TFNamed ),
        .luminances = WAYLAND_USERDATA_TO_THIS( CWaylandPlane, Wayland_WPImageDescriptionInfo_Luminances ),
        .target_primaries = WAYLAND_USERDATA_TO_THIS( CWaylandPlane, Wayland_WPImageDescriptionInfo_TargetPrimaries ),
        .target_luminance = WAYLAND_USERDATA_TO_THIS( CWaylandPlane, Wayland_WPImageDescriptionInfo_TargetLuminance ),
        .target_max_cll = WAYLAND_USERDATA_TO_THIS( CWaylandPlane, Wayland_WPImageDescriptionInfo_Target_MaxCLL ),
        .target_max_fall = WAYLAND_USERDATA_TO_THIS( CWaylandPlane, Wayland_WPImageDescriptionInfo_Target_MaxFALL ),
    };
    const wp_fractional_scale_v1_listener CWaylandPlane::s_FractionalScaleListener =
    {
        .preferred_scale = WAYLAND_USERDATA_TO_THIS( CWaylandPlane, Wayland_FractionalScale_PreferredScale ),
    };

    enum WaylandModifierIndex
    {
        GAMESCOPE_WAYLAND_MOD_CTRL,
        GAMESCOPE_WAYLAND_MOD_SHIFT,
        GAMESCOPE_WAYLAND_MOD_ALT,
        GAMESCOPE_WAYLAND_MOD_META, // Super
        GAMESCOPE_WAYLAND_MOD_NUM,
        GAMESCOPE_WAYLAND_MOD_CAPS,

        GAMESCOPE_WAYLAND_MOD_COUNT,
    };

    constexpr const char *WaylandModifierToXkbModifierName( WaylandModifierIndex eIndex )
    {
        switch ( eIndex )
        {
            case GAMESCOPE_WAYLAND_MOD_CTRL:
                return XKB_MOD_NAME_CTRL;
            case GAMESCOPE_WAYLAND_MOD_SHIFT:
                return XKB_MOD_NAME_SHIFT;
            case GAMESCOPE_WAYLAND_MOD_ALT:
                return XKB_MOD_NAME_ALT;
            case GAMESCOPE_WAYLAND_MOD_META:
                return XKB_MOD_NAME_LOGO;
            case GAMESCOPE_WAYLAND_MOD_NUM:
                return XKB_MOD_NAME_NUM;
            case GAMESCOPE_WAYLAND_MOD_CAPS:
                return XKB_MOD_NAME_CAPS;
            default:
                return "Unknown";
        }
    }

    struct WaylandOutputInfo
    {
        int32_t nRefresh = 60;
        int32_t nScale = 1;
        // The current mode, physical pixels.
        int32_t nWidth = 0;
        int32_t nHeight = 0;
        // wl_output.name, such as DP-4.
        std::string sName;
    };


    class CWaylandConnector final : public CBaseBackendConnector, public INestedHints
    {
    public:
        CWaylandConnector( CWaylandBackend *pBackend, uint64_t ulVirtualConnectorKey );
        virtual ~CWaylandConnector();

        bool UpdateEdid();
        bool Init();
        void SetFullscreen( bool bFullscreen ); // Thread safe, can be called from the input thread.
        void UpdateFullscreenState();


        bool HostCompositorIsCurrentlyVRR() const { return m_bHostCompositorIsCurrentlyVRR; }
        void SetHostCompositorIsCurrentlyVRR( bool bActive ) { m_bHostCompositorIsCurrentlyVRR = bActive; }
        bool CurrentDisplaySupportsVRR() const { return HostCompositorIsCurrentlyVRR(); }
        CWaylandBackend *GetBackend() const { return m_pBackend; }

        /////////////////////
        // IBackendConnector
        /////////////////////

        virtual int Present( const FrameInfo_t *pFrameInfo, bool bAsync ) override;

        virtual gamescope::GamescopeScreenType GetScreenType() const override;
        virtual GamescopePanelOrientation GetCurrentOrientation() const override;
        virtual bool SupportsHDR() const override;
        virtual bool IsHDRActive() const override;
        virtual const BackendConnectorHDRInfo &GetHDRInfo() const override;
        virtual bool IsVRRActive() const override;
        virtual std::span<const BackendMode> GetModes() const override;

        virtual bool SupportsVRR() const override;

        virtual std::span<const uint8_t> GetRawEDID() const override;
        virtual std::span<const uint32_t> GetValidDynamicRefreshRates() const override;

        virtual void GetNativeColorimetry(
            bool bHDR10,
            displaycolorimetry_t *displayColorimetry, EOTF *displayEOTF,
            displaycolorimetry_t *outputEncodingColorimetry, EOTF *outputEncodingEOTF ) const override;

        virtual const char *GetName() const override
        {
            return "Wayland";
        }
        virtual const char *GetMake() const override
        {
            return "Gamescope";
        }
        virtual const char *GetModel() const override
        {
            return "Virtual Display";
        }

        virtual INestedHints *GetNestedHints() override
        {
            return this;
        }

        ///////////////////
        // INestedHints
        ///////////////////

        virtual void SetCursorImage( std::shared_ptr<INestedHints::CursorInfo> info ) override;
        virtual void SetRelativeMouseMode( bool bRelative ) override;
        virtual void SetVisible( bool bVisible ) override;
        virtual void SetTitle( std::shared_ptr<std::string> szTitle ) override;
        virtual void SetIcon( std::shared_ptr<std::vector<uint32_t>> uIconPixels ) override;
        virtual void SetSelection( std::shared_ptr<std::string> szContents, GamescopeSelection eSelection ) override;
        virtual bool SetFollowWindow( uint32_t uWidth, uint32_t uHeight ) override;
        virtual bool SetFollowContent( uint32_t uWidth, uint32_t uHeight ) override;

        // AGS_STREAMSCOPE=1: the floating window size of the followed picture's shape for a host
        // window of this size, if one is followed. Any thread.
        std::optional<std::pair<uint32_t, uint32_t>> FollowContentSize( uint32_t uWidth, uint32_t uHeight ) const;

        // The physical host window size that shows the followed X window 1:1, if it is windowed. Main thread.
        std::optional<std::pair<uint32_t, uint32_t>> FollowPhysicalSize( uint32_t uScale ) const;

        // Cross-GPU: commits the frame whose GPU work finished, and releases what it held.
        // bBlock waits for it first. Main thread.
        void FinishCrossGpuFrame( bool bBlock );
    private:

        friend CWaylandPlane;

        // Cross-GPU present (the host compositor reads our images on another GPU).
        int PresentCrossGpu( const FrameInfo_t *pFrameInfo );
        bool InitCrossGpu();
        bool InitCrossGpuSync();
        void DestroyCrossGpuSync();
        struct CrossGpuFrame_t;
        void CommitCrossGpu( CrossGpuFrame_t &frame );
        void CompleteCrossGpu( CrossGpuFrame_t &frame, uint64_t ulDoneTime );
        void CrossGpuWaiterThread();

        static constexpr uint32_t k_uCrossGpuRing = 3;
        struct CrossGpuFrame_t
        {
            uint64_t ulPoint = 0;
            uint32_t uFrame = 0;                   // vulkan_cross_gpu frame (timing)
            std::optional<uint32_t> oSlot;         // m_CrossGpuSlots index, none for a linear output image
            gamescope::Rc<CVulkanTexture> pSrc;    // held until the copy has read it
            gamescope::Rc<CVulkanTexture> pImage;  // what the host compositor reads
            GamescopeAppTextureColorspace eColorspace = GAMESCOPE_APP_TEXTURE_COLORSPACE_SRGB;
            bool bCommitted = false;
            bool bCopyBuffer = false;              // shared ring: show pImage through its copy-format buffer
            uint64_t ulWakeupTime = 0;
        };
        struct CrossGpuSlot_t
        {
            CVulkanTexture *pImage = nullptr;      // the ring image this state belongs to
            uint64_t ulLastUse = 0;
            uint64_t ulCopyPoint = 0;
            uint32_t uReleaseHandle = 0;           // explicit sync: one release timeline per image
            wp_linux_drm_syncobj_timeline_v1 *pRelease = nullptr;
            uint64_t ulReleasePoint = 0;           // last release point given; free once it is signalled
        };
        bool ReleasePointSignalled( const CrossGpuSlot_t &slot ) const;
        bool ImportAcquirePoint( int nSyncFd, uint64_t ulPoint );
        bool m_bCrossGpuInit = false;
        bool m_bCrossGpuFailed = false;
        bool m_bCrossGpuBlock = false;           // AGS_STREAMSCOPE_CROSS_GPU_SYNC=block
        bool m_bCrossGpuSyncobj = false;         // linux-drm-syncobj in use
        uint32_t m_uCrossGpuNoSlot = 0;          // presents in a row with every ring image busy
        std::optional<CrossGpuFrame_t> m_oCrossGpuPending;
        // The composite ring, then the copy ring (unused when copies use the composite ring).
        std::array<CrossGpuSlot_t, 2 * k_uCrossGpuRing> m_CrossGpuSlots{};
        ags_cross_gpu::CopyGate m_CrossGpuCopyGate;
        uint64_t m_ulCrossGpuFrames = 0;
        ags_cross_gpu::Stats m_CrossGpuStats;
        uint64_t m_ulCrossGpuStatsStart = 0;

        // linux-drm-syncobj state, when used.
        int m_nSyncobjDrmFd = -1;
        bool m_bOwnSyncobjDrmFd = false;
        uint32_t m_uAcquireHandle = 0;
        uint32_t m_uImportHandle = 0;
        wp_linux_drm_syncobj_timeline_v1 *m_pAcquireTimeline = nullptr;
        wp_linux_drm_syncobj_surface_v1 *m_pSyncobjSurface = nullptr;

        // Waits for the GPU off the main thread, then wakes the main loop.
        std::thread m_CrossGpuWaiter;
        std::mutex m_CrossGpuWaiterMutex;
        std::condition_variable m_CrossGpuWaiterCv;
        uint64_t m_ulCrossGpuWant = 0;
        bool m_bCrossGpuWaiterStop = false;
        std::atomic<uint64_t> m_ulCrossGpuDone = { 0 };
        std::atomic<uint64_t> m_ulCrossGpuDoneTime = { 0 };

        BackendConnectorHDRInfo m_HDRInfo{};
        uint32_t m_uReferenceLuminance = 203;
        uint32_t m_uMaxTargetLuminance = 203;
        displaycolorimetry_t m_DisplayColorimetry = displaycolorimetry_709;
        std::vector<uint8_t> m_FakeEdid;

        CWaylandBackend *m_pBackend = nullptr;

        // One backing plane plus every layer steamcompmgr can hand us.
        CWaylandPlane m_Planes[k_nMaxLayers + 1];
        bool m_bVisible = true;
        std::shared_ptr<std::vector<uint32_t>> m_pIcon;
        void UpdateToplevel();
        std::atomic<bool> m_bDesiredFullscreenState = { false };
        // AGS_STREAMSCOPE_FOLLOW_WINDOW: the X window size to show windowed, none for fullscreen.
        std::optional<ags_follow::Size> m_oFollowSize;
        // AGS_STREAMSCOPE=1: the shape of the picture (packed width << 32 | height), 0 when not set.
        std::atomic<uint64_t> m_ulFollowContent = { 0 };

        bool m_bHostCompositorIsCurrentlyVRR = false;
    };

    class CWaylandFb final : public CBaseBackendFb
    {
    public:
        CWaylandFb( CWaylandBackend *pBackend, wl_buffer *pHostBuffer );
        // Cross-GPU: keep the dma-buf and give it to the host compositor only when presented.
        CWaylandFb( CWaylandBackend *pBackend, const wlr_dmabuf_attributes &dmabuf );
        ~CWaylandFb();

        IBackendFb *EnsureImported() override;

        void OnCompositorAcquire();
        void OnCompositorRelease();

        wl_buffer *GetHostBuffer() const { return m_pHostBuffer; }
        wlr_buffer *GetClientBuffer() const { return m_pClientBuffer; }

        void Wayland_Buffer_Release( wl_buffer *pBuffer );
        static const wl_buffer_listener s_BufferListener;

        // Cross-GPU ring images: attached and not yet released by the host compositor.
        void SetHostHolds( bool bHolds ) { m_bHostHolds = bHolds; }
        bool HostHolds() const { return m_bHostHolds; }

    private:
        CWaylandBackend *m_pBackend = nullptr;
        wl_buffer *m_pHostBuffer = nullptr;
        wlr_buffer *m_pClientBuffer = nullptr;
        bool m_bCompositorAcquired = false;
        bool m_bHostHolds = false;
        std::optional<wlr_dmabuf_attributes> m_oPendingDmabuf;
    };
    const wl_buffer_listener CWaylandFb::s_BufferListener =
    {
        .release = WAYLAND_USERDATA_TO_THIS( CWaylandFb, Wayland_Buffer_Release ),
    };

    class CWaylandInputThread
    {
    public:
        CWaylandInputThread();
        ~CWaylandInputThread();

        bool Init( CWaylandBackend *pBackend );

        void ThreadFunc();

        // This is only shared_ptr because it works nicely
        // with std::atomic, std::any and such and makes it very easy.
        //
        // It could be a std::unique_ptr if you added a mutex,
        // but I didn't seem it worth it.
        template <typename T>
        std::shared_ptr<T> QueueLaunder( T* pObject );

        void SetRelativePointer( bool bRelative );

    private:

        void HandleKey( uint32_t uKey, bool bPressed );
        void RunHotkey( uint32_t uKey );
        void ReleaseHeldKeys();

        CWaylandBackend *m_pBackend = nullptr;

        CWaiter<4> m_Waiter;

        std::thread m_Thread;
        std::atomic<bool> m_bInitted = { false };

        uint32_t m_uPointerEnterSerial = 0;
        bool m_bMouseEntered = false;
        bool m_bKeyboardEntered = false;

        wl_event_queue *m_pQueue = nullptr;
        std::shared_ptr<wl_display> m_pDisplayWrapper;

        wl_seat *m_pSeat = nullptr;
        wl_keyboard *m_pKeyboard = nullptr;
        wl_pointer *m_pPointer = nullptr;
        wl_touch *m_pTouch = nullptr;
        zwp_relative_pointer_manager_v1 *m_pRelativePointerManager = nullptr;

        uint32_t m_uFakeTimestamp = 0;

        xkb_context *m_pXkbContext = nullptr;
        xkb_keymap *m_pXkbKeymap = nullptr;

        uint32_t m_uKeyModifiers = 0;
        uint32_t m_uModMask[ GAMESCOPE_WAYLAND_MOD_COUNT ];

        double m_flScrollAccum[2] = { 0.0, 0.0 };
        uint32_t m_uAxisSource = WL_POINTER_AXIS_SOURCE_WHEEL;

		wl_surface *m_pCurrentCursorSurface = nullptr;

        std::optional<wl_fixed_t> m_ofPendingCursorX;
        std::optional<wl_fixed_t> m_ofPendingCursorY;

        std::atomic<std::shared_ptr<zwp_relative_pointer_v1>> m_pRelativePointer = nullptr;
        std::unordered_set<uint32_t> m_uScancodesHeld;
        std::unordered_set<uint32_t> m_uScancodesConsumed;

        std::unordered_map<int32_t, WaylandPlaneState> m_TouchPlaneStates;

        void Wayland_Registry_Global( wl_registry *pRegistry, uint32_t uName, const char *pInterface, uint32_t uVersion );
        static const wl_registry_listener s_RegistryListener;

        void Wayland_Seat_Capabilities( wl_seat *pSeat, uint32_t uCapabilities );
        void Wayland_Seat_Name( wl_seat *pSeat, const char *pName );
        static const wl_seat_listener s_SeatListener;

        void Wayland_Pointer_Enter( wl_pointer *pPointer, uint32_t uSerial, wl_surface *pSurface, wl_fixed_t fSurfaceX, wl_fixed_t fSurfaceY );
        void Wayland_Pointer_Leave( wl_pointer *pPointer, uint32_t uSerial, wl_surface *pSurface );
        void Wayland_Pointer_Motion( wl_pointer *pPointer, uint32_t uTime, wl_fixed_t fSurfaceX, wl_fixed_t fSurfaceY );
        void Wayland_Pointer_Button( wl_pointer *pPointer, uint32_t uSerial, uint32_t uTime, uint32_t uButton, uint32_t uState );
        void Wayland_Pointer_Axis( wl_pointer *pPointer, uint32_t uTime, uint32_t uAxis, wl_fixed_t fValue );
        void Wayland_Pointer_Axis_Source( wl_pointer *pPointer, uint32_t uAxisSource );
        void Wayland_Pointer_Axis_Stop( wl_pointer *pPointer, uint32_t uTime, uint32_t uAxis );
        void Wayland_Pointer_Axis_Discrete( wl_pointer *pPointer, uint32_t uAxis, int32_t nDiscrete );
        void Wayland_Pointer_Axis_Value120( wl_pointer *pPointer, uint32_t uAxis, int32_t nValue120 );
        void Wayland_Pointer_Frame( wl_pointer *pPointer );
        static const wl_pointer_listener s_PointerListener;

        void Wayland_Keyboard_Keymap( wl_keyboard *pKeyboard, uint32_t uFormat, int32_t nFd, uint32_t uSize );
        void Wayland_Keyboard_Enter( wl_keyboard *pKeyboard, uint32_t uSerial, wl_surface *pSurface, wl_array *pKeys );
        void Wayland_Keyboard_Leave( wl_keyboard *pKeyboard, uint32_t uSerial, wl_surface *pSurface );
        void Wayland_Keyboard_Key( wl_keyboard *pKeyboard, uint32_t uSerial, uint32_t uTime, uint32_t uKey, uint32_t uState );
        void Wayland_Keyboard_Modifiers( wl_keyboard *pKeyboard, uint32_t uSerial, uint32_t uModsDepressed, uint32_t uModsLatched, uint32_t uModsLocked, uint32_t uGroup );
        void Wayland_Keyboard_RepeatInfo( wl_keyboard *pKeyboard, int32_t nRate, int32_t nDelay );
        static const wl_keyboard_listener s_KeyboardListener;

	    void Wayland_RelativePointer_RelativeMotion( zwp_relative_pointer_v1 *pRelativePointer, uint32_t uTimeHi, uint32_t uTimeLo, wl_fixed_t fDx, wl_fixed_t fDy, wl_fixed_t fDxUnaccel, wl_fixed_t fDyUnaccel );
        static const zwp_relative_pointer_v1_listener s_RelativePointerListener;

        void Wayland_Touch_Down( wl_touch *pTouch, uint32_t uSerial, uint32_t uTime, wl_surface *pSurface, int32_t nId, wl_fixed_t fX, wl_fixed_t fY );
        void Wayland_Touch_Up( wl_touch *pTouch, uint32_t uSerial, uint32_t uTime, int32_t nId );
        void Wayland_Touch_Motion( wl_touch *pTouch, uint32_t uTime, int32_t nId, wl_fixed_t fX, wl_fixed_t fY );
        void Wayland_Touch_Cancel( wl_touch *pTouch );
        static const wl_touch_listener s_TouchListener;
    };
    const wl_registry_listener CWaylandInputThread::s_RegistryListener =
    {
        .global        = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Registry_Global ),
        .global_remove = WAYLAND_NULL(),
    };
    const wl_seat_listener CWaylandInputThread::s_SeatListener =
    {
        .capabilities = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Seat_Capabilities ),
        .name         = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Seat_Name ),
    };
    const wl_pointer_listener CWaylandInputThread::s_PointerListener =
    {
        .enter         = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Pointer_Enter ),
        .leave         = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Pointer_Leave ),
        .motion        = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Pointer_Motion ),
        .button        = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Pointer_Button ),
        .axis          = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Pointer_Axis ),
        .frame         = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Pointer_Frame ),
        .axis_source   = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Pointer_Axis_Source ),
        .axis_stop     = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Pointer_Axis_Stop ),
        .axis_discrete = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Pointer_Axis_Discrete ),
        .axis_value120 = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Pointer_Axis_Value120 ),
    };
    const wl_keyboard_listener CWaylandInputThread::s_KeyboardListener =
    {
        .keymap        = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Keyboard_Keymap ),
        .enter         = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Keyboard_Enter ),
        .leave         = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Keyboard_Leave ),
        .key           = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Keyboard_Key ),
        .modifiers     = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Keyboard_Modifiers ),
        .repeat_info   = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Keyboard_RepeatInfo ),
    };
    const zwp_relative_pointer_v1_listener CWaylandInputThread::s_RelativePointerListener =
    {
        .relative_motion = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_RelativePointer_RelativeMotion ),
    };
    const wl_touch_listener CWaylandInputThread::s_TouchListener =
    {
        .down        = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Touch_Down ),
        .up          = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Touch_Up ),
        .motion      = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Touch_Motion ),
        .frame       = WAYLAND_NULL(),
        .cancel      = WAYLAND_USERDATA_TO_THIS( CWaylandInputThread, Wayland_Touch_Cancel ),
        .shape       = WAYLAND_NULL(),
        .orientation = WAYLAND_NULL(),
    };

    class CWaylandBackend : public CBaseBackend
    {
    public:
        CWaylandBackend();

        /////////////
        // IBackend
        /////////////

        virtual bool Init() override;
        virtual bool PostInit() override;
        virtual std::span<const char *const> GetInstanceExtensions() const override;
        virtual std::span<const char *const> GetDeviceExtensions( VkPhysicalDevice pVkPhysicalDevice ) const override;
        virtual VkImageLayout GetPresentLayout() const override;
        virtual void GetPreferredOutputFormat( uint32_t *pPrimaryPlaneFormat, uint32_t *pOverlayPlaneFormat ) const override;
        virtual bool ValidPhysicalDevice( VkPhysicalDevice pVkPhysicalDevice ) const override;

        virtual void DirtyState( bool bForce = false, bool bForceModeset = false ) override;
        virtual bool PollState() override;

        virtual std::shared_ptr<BackendBlob> CreateBackendBlob( const std::type_info &type, std::span<const uint8_t> data ) override;

        virtual OwningRc<IBackendFb> ImportDmabufToBackend( wlr_dmabuf_attributes *pDmaBuf ) override;
        virtual bool UsesModifiers() const override;
        virtual std::span<const uint64_t> GetSupportedModifiers( uint32_t uDrmFormat ) const override;
        virtual bool PresentsToOtherGpu() const override { return m_bCrossGpu; }
        virtual uint32_t GetCrossGpuCopyFormat() const override;
        virtual void DecidePresentation() override;

        wl_buffer *CreateHostBuffer( wlr_dmabuf_attributes *pDmaBuf );

        virtual IBackendConnector *GetCurrentConnector() override;
        virtual IBackendConnector *GetConnector( GamescopeScreenType eScreenType ) override;

        virtual bool SupportsPlaneHardwareCursor() const override;

        virtual bool SupportsTearing() const override;
        virtual bool UsesVulkanSwapchain() const override;
        virtual bool SupportsIndependentRefresh() const override { return true; }

        virtual bool IsSessionBased() const override;
        virtual bool SupportsExplicitSync() const override;

        virtual bool IsPaused() const override;
        virtual bool IsVisible() const override;

        virtual glm::uvec2 CursorSurfaceSize( glm::uvec2 uvecSize ) const override;
        virtual void HackUpdatePatchedEdid() override;

        virtual bool UsesVirtualConnectors() override;
        virtual std::shared_ptr<IBackendConnector> CreateVirtualConnector( uint64_t ulVirtualConnectorKey ) override;
    protected:
        virtual void OnBackendBlobDestroyed( BackendBlob *pBlob ) override;

        wl_surface *CursorInfoToSurface( const std::shared_ptr<INestedHints::CursorInfo> &info );

        bool SupportsColorManagement() const;

        void SetCursorImage( std::shared_ptr<INestedHints::CursorInfo> info );
        void SetRelativeMouseMode( wl_surface *pSurface, bool bRelative );
        void UpdateCursor();

        friend CWaylandConnector;
        friend CWaylandPlane;
        friend CWaylandInputThread;
        friend CWaylandFb;

        wl_display *GetDisplay() const { return m_pDisplay; }
        wl_shm *GetShm() const { return m_pShm; }
        wl_compositor *GetCompositor() const { return m_pCompositor; }
        wp_single_pixel_buffer_manager_v1 *GetSinglePixelBufferManager() const { return m_pSinglePixelBufferManager; }
        wl_subcompositor *GetSubcompositor() const { return m_pSubcompositor; }
        zwp_linux_dmabuf_v1 *GetLinuxDmabuf() const { return m_pLinuxDmabuf; }
        xdg_wm_base *GetXDGWMBase() const { return m_pXdgWmBase; }
        wp_viewporter *GetViewporter() const { return m_pViewporter; }
        wp_presentation *GetPresentation() const { return m_pPresentation; }
        frog_color_management_factory_v1 *GetFrogColorManagementFactory() const { return m_pFrogColorMgmtFactory; }
        wp_color_manager_v1 *GetWPColorManager() const { return m_pWPColorManager; }
        wp_image_description_v1 *GetWPImageDescription( GamescopeAppTextureColorspace eColorspace ) const { return m_pWPImageDescriptions[ (uint32_t)eColorspace ]; }
        wp_fractional_scale_manager_v1 *GetFractionalScaleManager() const { return m_pFractionalScaleManager; }
        xdg_toplevel_icon_manager_v1 *GetToplevelIconManager() const { return m_pToplevelIconManager; }
        libdecor *GetLibDecor() const { return m_pLibDecor; }

        void UpdateFullscreenState();

        // The output full screen asks for: -O, else the desktop's first output, else nullptr.
        wl_output *FullscreenOutput()
        {
            std::vector<wl_output *> outputs;
            std::vector<std::string> names;
            for ( auto &[ pOutput, info ] : m_pOutputs )
            {
                outputs.push_back( pOutput );
                names.push_back( info.sName );
            }
            int nIndex = ags_fullscreen_output::pick( g_sOutputName ? g_sOutputName : "", m_OutputOrder, names );
            return nIndex >= 0 ? outputs[ nIndex ] : nullptr;
        }

        WaylandOutputInfo *GetOutputInfo( wl_output *pOutput )
        {
            auto iter = m_pOutputs.find( pOutput );
            if ( iter == m_pOutputs.end() )
                return nullptr;

            return &iter->second;
        }

		wl_region *GetEmptyRegion() const { return m_pEmptyRegion; }
        wl_region *GetFullRegion() const { return m_pFullRegion; }
        CWaylandFb *GetBlackFb() const { return m_BlackFb.get(); }

        void OnConnectorDestroyed( CWaylandConnector *pConnector )
        {
            m_pFocusConnector.compare_exchange_strong( pConnector, nullptr );
        }

    private:

        void Wayland_Registry_Global( wl_registry *pRegistry, uint32_t uName, const char *pInterface, uint32_t uVersion );
        static const wl_registry_listener s_RegistryListener;

        void Wayland_Modifier( zwp_linux_dmabuf_v1 *pDmabuf, uint32_t uFormat, uint32_t uModifierHi, uint32_t uModifierLo );

        void Wayland_DmabufFeedback_Done( zwp_linux_dmabuf_feedback_v1 *pFeedback );
        void Wayland_DmabufFeedback_FormatTable( zwp_linux_dmabuf_feedback_v1 *pFeedback, int32_t nFd, uint32_t uSize );
        void Wayland_DmabufFeedback_MainDevice( zwp_linux_dmabuf_feedback_v1 *pFeedback, wl_array *pDevice );
        void Wayland_DmabufFeedback_TrancheDone( zwp_linux_dmabuf_feedback_v1 *pFeedback );
        void Wayland_DmabufFeedback_TrancheTargetDevice( zwp_linux_dmabuf_feedback_v1 *pFeedback, wl_array *pDevice );
        void Wayland_DmabufFeedback_TrancheFormats( zwp_linux_dmabuf_feedback_v1 *pFeedback, wl_array *pIndices );
        void Wayland_DmabufFeedback_TrancheFlags( zwp_linux_dmabuf_feedback_v1 *pFeedback, uint32_t uFlags );
        static const zwp_linux_dmabuf_feedback_v1_listener s_DmabufFeedbackListener;

        // Formats the host compositor's main device itself can read.
        bool MainDeviceSupportsLinear( uint32_t uDrmFormat ) const;
        bool MainDeviceTakesLinearOutput() const;

        void Wayland_Output_Geometry( wl_output *pOutput, int32_t nX, int32_t nY, int32_t nPhysicalWidth, int32_t nPhysicalHeight, int32_t nSubpixel, const char *pMake, const char *pModel, int32_t nTransform );
        void Wayland_Output_Mode( wl_output *pOutput, uint32_t uFlags, int32_t nWidth, int32_t nHeight, int32_t nRefresh );
        void Wayland_Output_Done( wl_output *pOutput );
        void Wayland_Output_Scale( wl_output *pOutput, int32_t nFactor );
        void Wayland_Output_Name( wl_output *pOutput, const char *pName );
        void Wayland_Output_Description( wl_output *pOutput, const char *pDescription );
        static const wl_output_listener s_OutputListener;

        void Wayland_OutputOrder_Output( kde_output_order_v1 *pOrder, const char *pName );
        void Wayland_OutputOrder_Done( kde_output_order_v1 *pOrder );
        static const kde_output_order_v1_listener s_OutputOrderListener;

        void Wayland_Seat_Capabilities( wl_seat *pSeat, uint32_t uCapabilities );
        static const wl_seat_listener s_SeatListener;

        void Wayland_Pointer_Enter( wl_pointer *pPointer, uint32_t uSerial, wl_surface *pSurface, wl_fixed_t fSurfaceX, wl_fixed_t fSurfaceY );
        void Wayland_Pointer_Leave( wl_pointer *pPointer, uint32_t uSerial, wl_surface *pSurface );
        static const wl_pointer_listener s_PointerListener;

        void Wayland_Keyboard_Enter( wl_keyboard *pKeyboard, uint32_t uSerial, wl_surface *pSurface, wl_array *pKeys );
        void Wayland_Keyboard_Leave( wl_keyboard *pKeyboard, uint32_t uSerial, wl_surface *pSurface );
        static const wl_keyboard_listener s_KeyboardListener;

		void Wayland_LockedPointer_Locked( zwp_locked_pointer_v1 *pLockedPointer );
		void Wayland_LockedPointer_Unlocked( zwp_locked_pointer_v1 *pLockedPointer );
		static const zwp_locked_pointer_v1_listener s_LockedPointerListener;

        void Wayland_WPColorManager_SupportedIntent( wp_color_manager_v1 *pWPColorManager, uint32_t uRenderIntent );
        void Wayland_WPColorManager_SupportedFeature( wp_color_manager_v1 *pWPColorManager, uint32_t uFeature );
        void Wayland_WPColorManager_SupportedTFNamed( wp_color_manager_v1 *pWPColorManager, uint32_t uTF );
        void Wayland_WPColorManager_SupportedPrimariesNamed( wp_color_manager_v1 *pWPColorManager, uint32_t uPrimaries );
        void Wayland_WPColorManager_ColorManagerDone( wp_color_manager_v1 *pWPColorManager );
        static const wp_color_manager_v1_listener s_WPColorManagerListener;

        void Wayland_DataSource_Send( struct wl_data_source *pSource, const char *pMime, int nFd );
        void Wayland_DataSource_Cancelled( struct wl_data_source *pSource );
        static const wl_data_source_listener s_DataSourceListener;

        void Wayland_PrimarySelectionSource_Send( struct zwp_primary_selection_source_v1 *pSource, const char *pMime, int nFd );
        void Wayland_PrimarySelectionSource_Cancelled( struct zwp_primary_selection_source_v1 *pSource );
        static const zwp_primary_selection_source_v1_listener s_PrimarySelectionSourceListener;

        CWaylandInputThread m_InputThread;

        wl_display *m_pDisplay = nullptr;
        wl_shm *m_pShm = nullptr;
        wl_compositor *m_pCompositor = nullptr;
        wp_single_pixel_buffer_manager_v1 *m_pSinglePixelBufferManager = nullptr;
        wl_subcompositor *m_pSubcompositor = nullptr;
        zwp_linux_dmabuf_v1 *m_pLinuxDmabuf = nullptr;
        xdg_wm_base *m_pXdgWmBase = nullptr;
        wp_viewporter *m_pViewporter = nullptr;
		wl_region *m_pEmptyRegion = nullptr;
        wl_region *m_pFullRegion = nullptr;
        Rc<CWaylandFb> m_BlackFb;
        OwningRc<CWaylandFb> m_pOwnedBlackFb;
        OwningRc<CVulkanTexture> m_pBlackTexture;
        wp_presentation *m_pPresentation = nullptr;
        frog_color_management_factory_v1 *m_pFrogColorMgmtFactory = nullptr;
        wp_color_manager_v1 *m_pWPColorManager = nullptr;
        wp_image_description_v1 *m_pWPImageDescriptions[ GamescopeAppTextureColorspace_Count ]{};
        zwp_pointer_constraints_v1 *m_pPointerConstraints = nullptr;
        zwp_relative_pointer_manager_v1 *m_pRelativePointerManager = nullptr;
        wp_fractional_scale_manager_v1 *m_pFractionalScaleManager = nullptr;
        xdg_toplevel_icon_manager_v1 *m_pToplevelIconManager = nullptr;
        wp_linux_drm_syncobj_manager_v1 *m_pSyncobjManager = nullptr;

        // TODO: Restructure and remove the need for this.
        std::atomic<CWaylandConnector *> m_pFocusConnector;

        wl_data_device_manager *m_pDataDeviceManager = nullptr;
        wl_data_device *m_pDataDevice = nullptr;
        std::shared_ptr<std::string> m_pClipboard = nullptr;

        zwp_primary_selection_device_manager_v1 *m_pPrimarySelectionDeviceManager = nullptr;
        zwp_primary_selection_device_v1 *m_pPrimarySelectionDevice = nullptr;
        std::shared_ptr<std::string> m_pPrimarySelection = nullptr;

        struct
        {
            std::vector<wp_color_manager_v1_primaries> ePrimaries;
            std::vector<wp_color_manager_v1_transfer_function> eTransferFunctions;
            std::vector<wp_color_manager_v1_render_intent> eRenderIntents;
            std::vector<wp_color_manager_v1_feature> eFeatures;

            bool bSupportsGamescopeColorManagement = false; // Has everything we want and need?
        } m_WPColorManagerFeatures;

        std::unordered_map<wl_output *, WaylandOutputInfo> m_pOutputs;
        kde_output_order_v1 *m_pOutputOrder = nullptr;
        std::vector<std::string> m_OutputOrder;
        std::vector<std::string> m_PendingOutputOrder;

        libdecor *m_pLibDecor = nullptr;

        wl_seat *m_pSeat = nullptr;
        wl_keyboard *m_pKeyboard = nullptr;
        wl_pointer *m_pPointer = nullptr;
        wl_touch *m_pTouch = nullptr;
        zwp_locked_pointer_v1 *m_pLockedPointer = nullptr;
		bool m_bPointerLocked = false;
        wl_surface *m_pLockedSurface = nullptr;
        zwp_relative_pointer_v1 *m_pRelativePointer = nullptr;

        bool m_bCanUseModifiers = false;
        std::unordered_map<uint32_t, std::vector<uint64_t>> m_FormatModifiers;
        zwp_linux_dmabuf_feedback_v1 *m_pDmabufFeedback = nullptr;
        ags_dmabuf::Feedback m_DmabufFeedback;
        bool m_bCrossGpu = false;
        std::unordered_map<uint32_t, wl_buffer *> m_ImportedFbs;

        uint32_t m_uPointerEnterSerial = 0;
        bool m_bMouseEntered = false;
        uint32_t m_uKeyboardEnterSerial = 0;
        bool m_bKeyboardEntered = false;

        std::shared_ptr<INestedHints::CursorInfo> m_pCursorInfo;
        wl_surface *m_pCursorSurface = nullptr;
        std::shared_ptr<INestedHints::CursorInfo> m_pDefaultCursorInfo;
        wl_surface *m_pDefaultCursorSurface = nullptr;
    };
    const wl_registry_listener CWaylandBackend::s_RegistryListener =
    {
        .global        = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_Registry_Global ),
        .global_remove = WAYLAND_NULL(),
    };
    const wl_output_listener CWaylandBackend::s_OutputListener =
    {
        .geometry    = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_Output_Geometry ),
        .mode        = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_Output_Mode ),
        .done        = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_Output_Done ),
        .scale       = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_Output_Scale ),
        .name        = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_Output_Name ),
        .description = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_Output_Description ),
    };
    const kde_output_order_v1_listener CWaylandBackend::s_OutputOrderListener =
    {
        .output = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_OutputOrder_Output ),
        .done   = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_OutputOrder_Done ),
    };
    const wl_seat_listener CWaylandBackend::s_SeatListener =
    {
        .capabilities = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_Seat_Capabilities ),
        .name         = WAYLAND_NULL(),
    };
    const wl_pointer_listener CWaylandBackend::s_PointerListener =
    {
        .enter         = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_Pointer_Enter ),
        .leave         = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_Pointer_Leave ),
        .motion        = WAYLAND_NULL(),
        .button        = WAYLAND_NULL(),
        .axis          = WAYLAND_NULL(),
        .frame         = WAYLAND_NULL(),
        .axis_source   = WAYLAND_NULL(),
        .axis_stop     = WAYLAND_NULL(),
        .axis_discrete = WAYLAND_NULL(),
        .axis_value120 = WAYLAND_NULL(),
    };
    const wl_keyboard_listener CWaylandBackend::s_KeyboardListener =
    {
        .keymap        = WAYLAND_NULL(),
        .enter         = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_Keyboard_Enter ),
        .leave         = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_Keyboard_Leave ),
        .key           = WAYLAND_NULL(),
        .modifiers     = WAYLAND_NULL(),
        .repeat_info   = WAYLAND_NULL(),
    };
	const zwp_locked_pointer_v1_listener CWaylandBackend::s_LockedPointerListener =
	{
		.locked        = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_LockedPointer_Locked ),
		.unlocked      = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_LockedPointer_Unlocked ),
	};

    const wp_color_manager_v1_listener CWaylandBackend::s_WPColorManagerListener
    {
        .supported_intent          = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_WPColorManager_SupportedIntent ),
        .supported_feature         = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_WPColorManager_SupportedFeature ),
        .supported_tf_named        = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_WPColorManager_SupportedTFNamed ),
        .supported_primaries_named = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_WPColorManager_SupportedPrimariesNamed ),
        .done        = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_WPColorManager_ColorManagerDone ),
    };
    const wl_data_source_listener CWaylandBackend::s_DataSourceListener =
    {
        .target             = WAYLAND_NULL(),
        .send               = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_DataSource_Send ),
        .cancelled          = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_DataSource_Cancelled ),
        .dnd_drop_performed = WAYLAND_NULL(),
        .dnd_finished       = WAYLAND_NULL(),
        .action             = WAYLAND_NULL(),
    };
    const zwp_primary_selection_source_v1_listener CWaylandBackend::s_PrimarySelectionSourceListener =
    {
        .send      = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_PrimarySelectionSource_Send ),
        .cancelled = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_PrimarySelectionSource_Cancelled ),
    };

    //////////////////
    // CWaylandFb
    //////////////////

    CWaylandFb::CWaylandFb( CWaylandBackend *pBackend, wl_buffer *pHostBuffer )
        : CBaseBackendFb()
        , m_pBackend     { pBackend }
        , m_pHostBuffer  { pHostBuffer }
    {
        wl_buffer_add_listener( pHostBuffer, &s_BufferListener, this );
    }

    CWaylandFb::CWaylandFb( CWaylandBackend *pBackend, const wlr_dmabuf_attributes &dmabuf )
        : CBaseBackendFb()
        , m_pBackend       { pBackend }
        , m_oPendingDmabuf { dmabuf }
    {
        for ( int i = 0; i < dmabuf.n_planes; i++ )
            m_oPendingDmabuf->fd[i] = fcntl( dmabuf.fd[i], F_DUPFD_CLOEXEC, 0 );
    }

    CWaylandFb::~CWaylandFb()
    {
        // I own the pHostBuffer.
        if ( m_pHostBuffer )
            wl_buffer_destroy( m_pHostBuffer );
        m_pHostBuffer = nullptr;

        if ( m_oPendingDmabuf )
        {
            for ( int i = 0; i < m_oPendingDmabuf->n_planes; i++ )
            {
                if ( m_oPendingDmabuf->fd[i] >= 0 )
                    close( m_oPendingDmabuf->fd[i] );
            }
        }
    }

    IBackendFb *CWaylandFb::EnsureImported()
    {
        if ( m_pHostBuffer || !m_oPendingDmabuf )
            return this;

        for ( int i = 0; i < m_oPendingDmabuf->n_planes; i++ )
        {
            if ( m_oPendingDmabuf->fd[i] < 0 )
                return this;
        }

        m_pHostBuffer = m_pBackend->CreateHostBuffer( &*m_oPendingDmabuf );
        if ( m_pHostBuffer )
            wl_buffer_add_listener( m_pHostBuffer, &s_BufferListener, this );
        return this;
    }

    void CWaylandFb::OnCompositorAcquire()
    {
        // If the compositor has acquired us, track that
        // and increment the ref count.
        if ( !m_bCompositorAcquired )
        {
            m_bCompositorAcquired = true;
            IncRef();
        }
    }

    void CWaylandFb::OnCompositorRelease()
    {
        // Compositor has released us, decrement rc.
        //assert( m_bCompositorAcquired );

        if ( m_bCompositorAcquired )
        {
            m_bCompositorAcquired = false;
            DecRef();
        }
        else
        {
            xdg_log.errorf( "Compositor released us but we were not acquired. Oh no." );
        }
    }

    void CWaylandFb::Wayland_Buffer_Release( wl_buffer *pBuffer )
    {
        assert( m_pHostBuffer );
        assert( m_pHostBuffer == pBuffer );

        xdg_log.debugf( "buffer_release: %p", pBuffer );

        // Across GPUs only ring images are attached, and the ring owns them.
        if ( m_pBackend->PresentsToOtherGpu() )
        {
            m_bHostHolds = false;
            return;
        }

        if ( this == m_pBackend->GetBlackFb() )
            return;

        OnCompositorRelease();
    }

    //////////////////
    // CWaylandConnector
    //////////////////

    CWaylandConnector::CWaylandConnector( CWaylandBackend *pBackend, uint64_t ulVirtualConnectorKey )
        : CBaseBackendConnector{ ulVirtualConnectorKey }
        , m_pBackend( pBackend )
        , m_Planes{ this, this, this, this, this, this, this, this, this }
    {
        m_HDRInfo.bAlwaysPatchEdid = true;
    }

    CWaylandConnector::~CWaylandConnector()
    {
        if ( m_CrossGpuWaiter.joinable() )
        {
            {
                std::scoped_lock lock( m_CrossGpuWaiterMutex );
                m_bCrossGpuWaiterStop = true;
            }
            m_CrossGpuWaiterCv.notify_one();
            m_CrossGpuWaiter.join();
        }
        // The GPU may still read what the last frame holds.
        if ( m_oCrossGpuPending )
            vulkan_cross_gpu_wait( m_oCrossGpuPending->ulPoint, 1'000'000'000ull );
        m_oCrossGpuPending.reset();
        if ( m_bCrossGpuSyncobj )
            DestroyCrossGpuSync();

        m_pBackend->OnConnectorDestroyed( this );
    }

    bool CWaylandConnector::UpdateEdid()
    {
        m_FakeEdid = GenerateSimpleEdid( g_nNestedWidth, g_nNestedHeight );

        return true;
    }

    bool CWaylandConnector::Init()
    {
        for ( uint32_t i = 0; i < std::size( m_Planes ); i++ )
        {
            bool bSuccess = m_Planes[i].Init( i == 0 ? nullptr : &m_Planes[0], i == 0 ? nullptr : &m_Planes[ i - 1 ] );
            if ( !bSuccess )
                return false;
        }

        if ( g_bFullscreen )
        {
            m_bDesiredFullscreenState = true;
            g_bFullscreen = false;
            UpdateFullscreenState();
        }

        UpdateEdid();
        m_pBackend->HackUpdatePatchedEdid();

        if ( g_bForceRelativeMouse )
            this->SetRelativeMouseMode( true );

        return true;
    }

    void CWaylandConnector::SetFullscreen( bool bFullscreen )
    {
        m_bDesiredFullscreenState = bFullscreen;
    }

    void CWaylandConnector::UpdateFullscreenState()
    {
        if ( !m_bVisible )
            g_bFullscreen = false;

        if ( m_bDesiredFullscreenState != g_bFullscreen && m_bVisible && m_Planes[0].HasToplevel() )
        {
            if ( m_bDesiredFullscreenState )
            {
                wl_output *pOutput = m_pBackend->FullscreenOutput();
                WaylandOutputInfo *pInfo = pOutput ? m_pBackend->GetOutputInfo( pOutput ) : nullptr;
                xdg_log.infof( "fullscreen on %s", pInfo ? pInfo->sName.c_str() : "the compositor's choice" );
                libdecor_frame_set_fullscreen( m_Planes[0].GetFrame(), pOutput );
            }
            else
                libdecor_frame_unset_fullscreen( m_Planes[0].GetFrame() );

            g_bFullscreen = m_bDesiredFullscreenState;
        }
    }

    // AGS switches a windowed local game to fullscreen once the game itself runs: gamescopectl fullscreen 1.
    static ConVar<bool> cv_fullscreen( "fullscreen", false, "Make the nested Wayland window fullscreen (1) or windowed (0). No effect on other backends.",
    []( ConVar<bool> &cvFullscreen )
    {
        // g_bRun is false before steamcompmgr_exit deletes the backend, so a late call during shutdown does nothing.
        if ( !g_bRun )
            return;

        CWaylandBackend *pBackend = dynamic_cast<CWaylandBackend *>( ::GetBackend() );
        if ( !pBackend || !pBackend->GetCurrentConnector() )
            return;

        // Following the game window, its size decides.
        if ( ags_follow::enabled() )
        {
            xdg_log.infof( "fullscreen %d ignored: AGS_STREAMSCOPE_FOLLOW_WINDOW decides", int( bool( cvFullscreen ) ) );
            return;
        }

        static_cast<CWaylandConnector *>( pBackend->GetCurrentConnector() )->SetFullscreen( cvFullscreen );
        // Present applies the state, so make sure one comes even if the game is not drawing.
        force_repaint();
    });

    int CWaylandConnector::Present( const FrameInfo_t *pFrameInfo, bool bAsync )
    {
        if ( m_pBackend->PresentsToOtherGpu() )
            return PresentCrossGpu( pFrameInfo );

        UpdateToplevel();
        UpdateFullscreenState();

        bool bNeedsFullComposite = false;

        if ( !m_bVisible )
        {
            for ( CWaylandPlane &plane : m_Planes )
                plane.Present( nullptr );
        }
        else
        {
            // TODO: Dedupe some of this composite check code between us and drm.cpp
            bool bLayer0ScreenSize = close_enough(pFrameInfo->layers.get( 0 ).scale.x, 1.0f) && close_enough(pFrameInfo->layers.get( 0 ).scale.y, 1.0f);

            GamescopeUpscaleFilter eLayer0Filter = pFrameInfo->layers.get( 0 ).filter;
            bool bNeedsCompositeFromFilter = ( eLayer0Filter == GamescopeUpscaleFilter::NEAREST ||
                                               eLayer0Filter == GamescopeUpscaleFilter::PIXEL ) && !bLayer0ScreenSize;

            bNeedsFullComposite |= cv_composite_force;
            bNeedsFullComposite |= pFrameInfo->useFSRLayer0;
            bNeedsFullComposite |= pFrameInfo->useNISLayer0;
            bNeedsFullComposite |= pFrameInfo->useSGSRLayer0;
            bNeedsFullComposite |= pFrameInfo->blurLayer0;
            bNeedsFullComposite |= bNeedsCompositeFromFilter;
            bNeedsFullComposite |= g_bColorSliderInUse;
            bNeedsFullComposite |= pFrameInfo->bFadingOut || pFrameInfo->bCompositeHighlight;
            bNeedsFullComposite |= !g_reshade_effect.empty();

            if ( g_bOutputHDREnabled )
                bNeedsFullComposite |= g_bHDRItmEnable;

            if ( !m_pBackend->SupportsColorManagement() )
                bNeedsFullComposite |= ColorspaceIsHDR( pFrameInfo->layers.get( 0 ).colorspace );

            bNeedsFullComposite |= !!(g_uCompositeDebug & CompositeDebugFlag::Heatmap);

            if ( !bNeedsFullComposite )
            {
                bool bNeedsBacking = true;
                if ( pFrameInfo->layers.count() >= 1 )
                {
                    if ( pFrameInfo->layers.get( 0 ).isScreenSize() &&
                         close_enough( pFrameInfo->layers.get( 0 ).offset.x, 0.0f ) &&
                         close_enough( pFrameInfo->layers.get( 0 ).offset.y, 0.0f ) &&
                         !pFrameInfo->layers.get( 0 ).hasAlpha() )
                        bNeedsBacking = false;
                }

                uint32_t uCurrentPlane = 0;
                if ( bNeedsBacking )
                {
                    CWaylandPlane *pPlane = &m_Planes[uCurrentPlane++];
                    pPlane->Present(
                        WaylandPlaneState
                        {
                            .pBuffer     = m_pBackend->GetBlackFb()->GetHostBuffer(),
                            .flSrcWidth  = 1.0,
                            .flSrcHeight = 1.0,
                            .nDstWidth   = int32_t( g_nOutputWidth ),
                            .nDstHeight  = int32_t( g_nOutputHeight ),
                            .eColorspace = GAMESCOPE_APP_TEXTURE_COLORSPACE_PASSTHRU,
                            .bOpaque     = true,
                            .uFractionalScale = pPlane->GetScale(),
                        } );
                }

                for ( int i = 0; uCurrentPlane < std::size( m_Planes ); i++ )
                    m_Planes[uCurrentPlane++].Present( i < pFrameInfo->layers.count() ? &pFrameInfo->layers.get( i ) : nullptr );
            }
            else
            {
                std::optional oCompositeResult = vulkan_composite( (FrameInfo_t *)pFrameInfo, nullptr, false );

                if ( !oCompositeResult )
                {
                    xdg_log.errorf( "vulkan_composite failed" );
                    return -EINVAL;
                }

                vulkan_wait( *oCompositeResult, true );

                FrameInfo_t::Layer_t compositeLayer{};
                compositeLayer.scale.x = 1.0;
                compositeLayer.scale.y = 1.0;
                compositeLayer.opacity = 1.0;
                compositeLayer.zpos = g_zposBase;

                compositeLayer.tex = vulkan_get_last_output_image( false, false );
                compositeLayer.applyColorMgmt = false;

                compositeLayer.filter = GamescopeUpscaleFilter::NEAREST;
                compositeLayer.ctm = nullptr;
                compositeLayer.colorspace = pFrameInfo->outputEncodingEOTF == EOTF_PQ ? GAMESCOPE_APP_TEXTURE_COLORSPACE_HDR10_PQ : GAMESCOPE_APP_TEXTURE_COLORSPACE_SRGB;

                m_Planes[0].Present( &compositeLayer );

                for ( size_t i = 1; i < std::size( m_Planes ); i++ )
                    m_Planes[i].Present( nullptr );
            }
        }

        for ( int i = int( std::size( m_Planes ) ) - 1; i >= 0; i-- )
            m_Planes[i].Commit();
        UpdateToplevel();

        wl_display_flush( m_pBackend->GetDisplay() );

        GetVBlankTimer().UpdateWasCompositing( bNeedsFullComposite );
        GetVBlankTimer().UpdateLastDrawTime( get_time_in_nanos() - g_SteamCompMgrVBlankTime.ulWakeupTime );

        m_pBackend->PollState();

        return 0;
    }

    //////////////////
    // Cross-GPU present
    //////////////////

    // The reasons Present composites on one GPU too, by name for the log.
    static const char *CrossGpuCompositeReason( const FrameInfo_t *pFrameInfo, bool bSupportsColorManagement )
    {
        if ( pFrameInfo->layers.count() == 0 )
            return "layers";
        const FrameInfo_t::Layer_t &layer0 = pFrameInfo->layers.get( 0 );
        const bool bLayer0ScreenSize = close_enough( layer0.scale.x, 1.0f ) && close_enough( layer0.scale.y, 1.0f );

        if ( cv_composite_force )
            return "forced";
        if ( pFrameInfo->useFSRLayer0 || pFrameInfo->useNISLayer0 || pFrameInfo->useSGSRLayer0 )
            return "upscale";
        if ( pFrameInfo->blurLayer0 )
            return "blur";
        if ( ( layer0.filter == GamescopeUpscaleFilter::NEAREST || layer0.filter == GamescopeUpscaleFilter::PIXEL ) && !bLayer0ScreenSize )
            return "scaled";
        if ( g_bColorSliderInUse || ( g_bOutputHDREnabled && g_bHDRItmEnable ) )
            return "colour";
        if ( !bSupportsColorManagement && ColorspaceIsHDR( layer0.colorspace ) )
            return "colour";
        if ( pFrameInfo->bFadingOut )
            return "fade";
        if ( !g_reshade_effect.empty() )
            return "reshade";
        if ( g_uCompositeDebug & CompositeDebugFlag::Heatmap )
            return "debug";
        if ( g_uOutputRotation )
            return "rotated";
        return nullptr;
    }

    bool CWaylandConnector::InitCrossGpu()
    {
        if ( m_bCrossGpuInit || m_bCrossGpuFailed )
            return m_bCrossGpuInit;
        m_bCrossGpuFailed = true;

        const ags_cross_gpu::Switches &sw = ags_cross_gpu::switches();
        // Explicit sync gives each ring image its own release timeline, so not for
        // composites presented straight from the linear output images.
        const bool bTrySyncobj = sw.eSync == ags_cross_gpu::Sync::Auto && m_pBackend->m_pSyncobjManager &&
            sw.eComposite == ags_cross_gpu::CompositeTarget::DeviceThenCopy;

        if ( !vulkan_cross_gpu_init( bTrySyncobj ) )
            return false;

        m_bCrossGpuBlock = sw.eSync == ags_cross_gpu::Sync::Block;
        m_bCrossGpuSyncobj = bTrySyncobj && vulkan_cross_gpu_exports_sync_fd() && InitCrossGpuSync();
        if ( !m_bCrossGpuBlock )
            m_CrossGpuWaiter = std::thread( [this]() { CrossGpuWaiterThread(); } );

        xdg_log.infof( "Cross-GPU sync: %s", m_bCrossGpuBlock ? "the present waits for the GPU" :
            m_bCrossGpuSyncobj ? "linux-drm-syncobj acquire and release points" :
            m_pBackend->m_pSyncobjManager ? "a waiter thread (explicit sync not used)" : "a waiter thread (the host offers no explicit sync)" );

        m_ulCrossGpuStatsStart = get_time_in_nanos();
        m_bCrossGpuInit = true;
        m_bCrossGpuFailed = false;
        return true;
    }

    bool CWaylandConnector::InitCrossGpuSync()
    {
        auto HasTimelines = []( int nFd )
        {
            uint64_t ulCap = 0;
            return nFd >= 0 && drmGetCap( nFd, DRM_CAP_SYNCOBJ_TIMELINE, &ulCap ) == 0 && ulCap;
        };

        // A syncobj belongs to no GPU in particular, so the host compositor's own device
        // serves when ours lacks timelines.
        m_nSyncobjDrmFd = g_device.drmRenderFd();
        if ( !HasTimelines( m_nSyncobjDrmFd ) )
        {
            m_nSyncobjDrmFd = -1;
            drmDevice *pDevice = nullptr;
            if ( m_pBackend->m_DmabufFeedback.mainDevice && drmGetDeviceFromDevId( *m_pBackend->m_DmabufFeedback.mainDevice, 0, &pDevice ) == 0 )
            {
                if ( pDevice->available_nodes & ( 1 << DRM_NODE_RENDER ) )
                {
                    int nFd = open( pDevice->nodes[ DRM_NODE_RENDER ], O_RDWR | O_CLOEXEC );
                    if ( HasTimelines( nFd ) )
                    {
                        m_nSyncobjDrmFd = nFd;
                        m_bOwnSyncobjDrmFd = true;
                    }
                    else if ( nFd >= 0 )
                        close( nFd );
                }
                drmFreeDevice( &pDevice );
            }
        }
        if ( m_nSyncobjDrmFd < 0 )
        {
            xdg_log.infof( "Cross-GPU: no DRM device with timeline syncobjs" );
            return false;
        }

        auto Import = [this]( uint32_t *pHandle ) -> wp_linux_drm_syncobj_timeline_v1 *
        {
            if ( drmSyncobjCreate( m_nSyncobjDrmFd, 0, pHandle ) != 0 )
                return nullptr;
            int nFd = -1;
            if ( drmSyncobjHandleToFD( m_nSyncobjDrmFd, *pHandle, &nFd ) != 0 )
                return nullptr;
            wp_linux_drm_syncobj_timeline_v1 *pTimeline = wp_linux_drm_syncobj_manager_v1_import_timeline( m_pBackend->m_pSyncobjManager, nFd );
            close( nFd );
            return pTimeline;
        };

        bool bOk = drmSyncobjCreate( m_nSyncobjDrmFd, 0, &m_uImportHandle ) == 0;
        bOk = bOk && ( m_pAcquireTimeline = Import( &m_uAcquireHandle ) );
        for ( CrossGpuSlot_t &slot : m_CrossGpuSlots )
            bOk = bOk && ( slot.pRelease = Import( &slot.uReleaseHandle ) );
        if ( !bOk )
        {
            xdg_log.errorf_errno( "Cross-GPU: making the syncobj timelines failed" );
            DestroyCrossGpuSync();
            return false;
        }

        m_pSyncobjSurface = wp_linux_drm_syncobj_manager_v1_get_surface( m_pBackend->m_pSyncobjManager, m_Planes[0].GetSurface() );
        return true;
    }

    void CWaylandConnector::DestroyCrossGpuSync()
    {
        if ( m_pSyncobjSurface )
            wp_linux_drm_syncobj_surface_v1_destroy( m_pSyncobjSurface );
        m_pSyncobjSurface = nullptr;
        if ( m_pAcquireTimeline )
            wp_linux_drm_syncobj_timeline_v1_destroy( m_pAcquireTimeline );
        m_pAcquireTimeline = nullptr;
        for ( CrossGpuSlot_t &slot : m_CrossGpuSlots )
        {
            if ( slot.pRelease )
                wp_linux_drm_syncobj_timeline_v1_destroy( slot.pRelease );
            slot.pRelease = nullptr;
            if ( slot.uReleaseHandle )
                drmSyncobjDestroy( m_nSyncobjDrmFd, slot.uReleaseHandle );
            slot.uReleaseHandle = 0;
        }
        for ( uint32_t *pHandle : { &m_uAcquireHandle, &m_uImportHandle } )
        {
            if ( *pHandle )
                drmSyncobjDestroy( m_nSyncobjDrmFd, *pHandle );
            *pHandle = 0;
        }
        if ( m_bOwnSyncobjDrmFd && m_nSyncobjDrmFd >= 0 )
            close( m_nSyncobjDrmFd );
        m_nSyncobjDrmFd = -1;
        m_bOwnSyncobjDrmFd = false;
    }

    bool CWaylandConnector::ReleasePointSignalled( const CrossGpuSlot_t &slot ) const
    {
        if ( slot.ulReleasePoint == 0 )
            return true;
        uint32_t uHandle = slot.uReleaseHandle;
        uint64_t ulSignalled = 0;
        if ( drmSyncobjQuery( m_nSyncobjDrmFd, &uHandle, &ulSignalled, 1 ) != 0 )
            return false;
        return ulSignalled >= slot.ulReleasePoint;
    }

    // The copy's sync_file becomes the acquire point the host compositor waits on.
    bool CWaylandConnector::ImportAcquirePoint( int nSyncFd, uint64_t ulPoint )
    {
        if ( nSyncFd < 0 )
            return false;
        int nRet = drmSyncobjImportSyncFile( m_nSyncobjDrmFd, m_uImportHandle, nSyncFd );
        if ( nRet == 0 )
            nRet = drmSyncobjTransfer( m_nSyncobjDrmFd, m_uAcquireHandle, ulPoint, m_uImportHandle, 0, 0 );
        close( nSyncFd );
        return nRet == 0;
    }

    void CWaylandConnector::CrossGpuWaiterThread()
    {
        pthread_setname_np( pthread_self(), "gamescope-xgpu" );

        std::unique_lock lock( m_CrossGpuWaiterMutex );
        while ( true )
        {
            m_CrossGpuWaiterCv.wait( lock, [this]() { return m_bCrossGpuWaiterStop || m_ulCrossGpuWant > m_ulCrossGpuDone; } );
            if ( m_bCrossGpuWaiterStop )
                return;

            const uint64_t ulWant = m_ulCrossGpuWant;
            lock.unlock();
            // Bounded so a stop request is seen even if the GPU hangs.
            const bool bDone = vulkan_cross_gpu_wait( ulWant, 100'000'000ull );
            lock.lock();

            if ( bDone )
            {
                m_ulCrossGpuDoneTime = get_time_in_nanos();
                m_ulCrossGpuDone = ulWant;
                nudge_steamcompmgr();
            }
        }
    }

    void CWaylandConnector::FinishCrossGpuFrame( bool bBlock )
    {
        if ( !m_oCrossGpuPending )
            return;

        CrossGpuFrame_t &frame = *m_oCrossGpuPending;
        uint64_t ulDoneTime = 0;
        if ( m_ulCrossGpuDone >= frame.ulPoint )
            ulDoneTime = m_ulCrossGpuDoneTime;
        else if ( vulkan_cross_gpu_completed() >= frame.ulPoint )
            ulDoneTime = get_time_in_nanos();
        else if ( bBlock )
        {
            m_CrossGpuStats.ulWaits++;
            vulkan_cross_gpu_wait( frame.ulPoint, ~0ull );
            ulDoneTime = get_time_in_nanos();
        }
        else
            return;

        if ( !frame.bCommitted )
            CommitCrossGpu( frame );
        CompleteCrossGpu( frame, ulDoneTime );
        m_oCrossGpuPending.reset();
    }

    void CWaylandConnector::CompleteCrossGpu( CrossGpuFrame_t &frame, uint64_t ulDoneTime )
    {
        if ( std::optional<uint64_t> oGpuNs = vulkan_cross_gpu_gpu_ns( frame.uFrame ) )
            m_CrossGpuStats.gpu.add( *oGpuNs );

        // Draw time runs until the image is complete, as when the present waited for it.
        GetVBlankTimer().UpdateLastDrawTime( ulDoneTime - frame.ulWakeupTime );

        // The game's buffer goes back to the game as soon as the copy has read it.
        frame.pSrc = nullptr;
    }

    void CWaylandConnector::CommitCrossGpu( CrossGpuFrame_t &frame )
    {
        frame.bCommitted = true;

        UpdateFullscreenState();

        CWaylandFb *pFb = nullptr;
        std::optional<WaylandPlaneState> oState;
        IBackendFb *pBaseFb = frame.pImage ? ( frame.bCopyBuffer ? frame.pImage->GetCopyBackendFb() : frame.pImage->GetBackendFb() ) : nullptr;
        if ( m_bVisible && pBaseFb )
        {
            pFb = static_cast<CWaylandFb *>( pBaseFb->EnsureImported() );
            if ( wl_buffer *pBuffer = pFb->GetHostBuffer() )
            {
                oState = ClipPlane( WaylandPlaneState
                {
                    .pBuffer      = pBuffer,
                    .nDestX       = 0,
                    .nDestY       = 0,
                    .flSrcX       = 0.0,
                    .flSrcY       = 0.0,
                    .flSrcWidth   = double( frame.pImage->width() ),
                    .flSrcHeight  = double( frame.pImage->height() ),
                    .nDstWidth    = int32_t( frame.pImage->width() ),
                    .nDstHeight   = int32_t( frame.pImage->height() ),
                    .eColorspace  = frame.eColorspace,
                    .bOpaque      = true,
                    .uFractionalScale = m_Planes[0].GetScale(),
                } );
            }
        }

        CrossGpuSlot_t *pSlot = frame.oSlot ? &m_CrossGpuSlots[ *frame.oSlot ] : nullptr;
        // With explicit sync on, a buffer without points is a protocol error; only ring images have them.
        if ( m_pSyncobjSurface && !pSlot )
            oState.reset();
        if ( oState && m_pSyncobjSurface && pSlot )
            m_Planes[0].SetSyncPoints( { m_pSyncobjSurface, m_pAcquireTimeline, frame.ulPoint, pSlot->pRelease, pSlot->ulReleasePoint + 1 } );

        m_Planes[0].Present( oState );
        if ( m_Planes[0].LastPresentAttached() )
        {
            if ( m_pSyncobjSurface && pSlot )
                pSlot->ulReleasePoint++;
            else
                pFb->SetHostHolds( true );
        }

        for ( size_t i = 1; i < std::size( m_Planes ); i++ )
            m_Planes[i].Present( nullptr );

        for ( int i = int( std::size( m_Planes ) ) - 1; i >= 0; i-- )
            m_Planes[i].Commit();
        UpdateToplevel();

        wl_display_flush( m_pBackend->GetDisplay() );
    }

    int CWaylandConnector::PresentCrossGpu( const FrameInfo_t *pFrameInfo )
    {
        const uint64_t ulStart = get_time_in_nanos();
        const ags_cross_gpu::Switches &sw = ags_cross_gpu::switches();

        UpdateToplevel();
        if ( !InitCrossGpu() )
        {
            xdg_log.errorf( "Cross-GPU present could not start" );
            return -EINVAL;
        }

        // One frame in flight: the previous one goes out first.
        FinishCrossGpuFrame( true );

        // No present waits for its composite any more, so reclaim command buffers and the upload ring here.
        vulkan_garbage_collect();

        CrossGpuFrame_t frame;
        frame.ulWakeupTime = g_SteamCompMgrVBlankTime.ulWakeupTime;
        ags_cross_gpu::PathChoice choice{ ags_cross_gpu::Path::Composite, "hidden" };

        if ( m_bVisible )
        {
            std::vector<OwningRc<CVulkanTexture>> &compositeRing = vulkan_cross_gpu_ring();
            std::vector<OwningRc<CVulkanTexture>> &ownCopyRing = vulkan_cross_gpu_copy_ring();
            const bool bOwnCopyRing = !ownCopyRing.empty();
            std::vector<OwningRc<CVulkanTexture>> &copyRing = bOwnCopyRing ? ownCopyRing : compositeRing;
            if ( compositeRing.size() != k_uCrossGpuRing || !compositeRing[0] || copyRing.size() != k_uCrossGpuRing || !copyRing[0] )
            {
                xdg_log.errorf( "Cross-GPU: no linear images" );
                return -EINVAL;
            }
            CVulkanTexture *pCopy0 = copyRing[0].get();
            // A shared ring image has the composite format; copies are shown in this one.
            const uint32_t uCopyFormat = vulkan_cross_gpu_copy_format();

            const FrameInfo_t::Layer_t *pLayer0 = pFrameInfo->layers.count() ? &pFrameInfo->layers.get( 0 ) : nullptr;
            CVulkanTexture *pTex = pLayer0 ? pLayer0->tex.get() : nullptr;
            const ags_cross_gpu::FrameFacts facts =
            {
                .bCopyAllowed       = sw.bCopy,
                .pszCompositeReason = CrossGpuCompositeReason( pFrameInfo, m_pBackend->SupportsColorManagement() ),
                .uLayerCount        = uint32_t( pFrameInfo->layers.count() ),
                .bTexture           = pTex != nullptr,
                .uTexWidth          = pTex ? pTex->width() : 0,
                .uTexHeight         = pTex ? pTex->height() : 0,
                .uOutWidth          = pCopy0->width(),
                .uOutHeight         = pCopy0->height(),
                .bScaleOne          = pLayer0 && close_enough( pLayer0->scale.x, 1.0f ) && close_enough( pLayer0->scale.y, 1.0f ),
                .bOffsetZero        = pLayer0 && close_enough( pLayer0->offset.x, 0.0f ) && close_enough( pLayer0->offset.y, 0.0f ),
                .bOpacityOne        = pLayer0 && close_enough( pLayer0->opacity, 1.0f ),
                .bSameFormat        = pTex && ToLinearVulkanFormat( pTex->format() ) == ToLinearVulkanFormat( DRMFormatToVulkan( uCopyFormat, false ) ),
                .bSrcAlpha          = pLayer0 && pLayer0->hasAlpha(),
                .bDstAlpha          = DRMFormatHasAlpha( uCopyFormat ),
                .bTransferSrc       = pTex && pTex->transferSrc() && pTex->externalImage(),
                .bOutputPq          = pFrameInfo->outputEncodingEOTF == EOTF_PQ,
                // LINEAR is an 8888 buffer sampled through its sRGB view: the composite then treats it as SRGB.
                .bSdrContent        = pLayer0 && ( pLayer0->colorspace == GAMESCOPE_APP_TEXTURE_COLORSPACE_LINEAR ||
                                      pLayer0->colorspace == GAMESCOPE_APP_TEXTURE_COLORSPACE_SRGB || pLayer0->colorspace == GAMESCOPE_APP_TEXTURE_COLORSPACE_PASSTHRU ),
                .bCtm               = pLayer0 && pLayer0->ctm != nullptr,
            };
            choice = m_CrossGpuCopyGate.gate( ags_cross_gpu::choose_path( facts ) );
            static const bool s_bDebug = getenv( "AGS_STREAMSCOPE_CROSS_GPU_DEBUG" ) != nullptr;
            if ( s_bDebug )
            {
                static uint32_t s_uDebug = 0;
                if ( s_uDebug++ % 120 == 0 )
                    xdg_log.infof( "cross-GPU debug: reason %s tex fmt %d copy ring fmt %d composite ring fmt %d tex %ux%u ring %ux%u srcAlpha %d dstAlpha %d transferSrc %d external %d colorspace %d pq %d ctm %d layers %u",
                        choice.pszReason, pTex ? int( pTex->format() ) : -1, int( DRMFormatToVulkan( uCopyFormat, false ) ), int( compositeRing[0]->format() ), facts.uTexWidth, facts.uTexHeight, facts.uOutWidth, facts.uOutHeight,
                        facts.bSrcAlpha, facts.bDstAlpha, pTex ? pTex->transferSrc() : 0, pTex ? pTex->externalImage() : 0, pLayer0 ? int( pLayer0->colorspace ) : -1, facts.bOutputPq, facts.bCtm, facts.uLayerCount );
            }

            // Composites written straight into a linear output image skip the ring.
            gamescope::Rc<CVulkanTexture> pLastOutput = vulkan_get_last_output_image( false, false );
            const bool bLinearOutput = pLastOutput && pLastOutput->GetBackendFb() != nullptr;
            const bool bCopy = choice.ePath == ags_cross_gpu::Path::Copy;
            std::vector<OwningRc<CVulkanTexture>> &ring = bCopy ? copyRing : compositeRing;
            // Slots of the ring in use; a copy ring of its own has the second half.
            const uint32_t uSlotBase = bCopy && bOwnCopyRing ? k_uCrossGpuRing : 0;
            if ( bCopy || !bLinearOutput )
            {
                const uint64_t ulCompleted = vulkan_cross_gpu_completed();
                std::array<ags_cross_gpu::Slot, k_uCrossGpuRing> slots{};
                for ( uint32_t i = 0; i < k_uCrossGpuRing; i++ )
                {
                    CrossGpuSlot_t &slot = m_CrossGpuSlots[ uSlotBase + i ];
                    // A remade ring (resize) starts over; release timelines carry on.
                    if ( slot.pImage != ring[ i ].get() )
                    {
                        slot.pImage = ring[ i ].get();
                        slot.ulLastUse = 0;
                        slot.ulCopyPoint = 0;
                    }
                    CWaylandFb *pFb = static_cast<CWaylandFb *>( ring[ i ]->GetBackendFb() );
                    CWaylandFb *pCopyFb = static_cast<CWaylandFb *>( ring[ i ]->GetCopyBackendFb() );
                    slots[ i ].bHostHolds = ags_cross_gpu::slot_held( m_bCrossGpuSyncobj, m_bCrossGpuSyncobj && !ReleasePointSignalled( slot ),
                        pFb && pFb->HostHolds(), pCopyFb && pCopyFb->HostHolds() );
                    slots[ i ].bGpuBusy = slot.ulCopyPoint > ulCompleted;
                    slots[ i ].ulLastUse = slot.ulLastUse;
                }

                std::optional<uint32_t> oSlot = ags_cross_gpu::choose_slot( slots );
                if ( !oSlot )
                {
                    // Every image is still read: show this frame at the next vblank instead of tearing one.
                    // shortcut: after half a second of that, reuse the oldest; a host that never releases is broken.
                    if ( ++m_uCrossGpuNoSlot < 30 )
                    {
                        m_CrossGpuStats.ulDropped++;
                        force_repaint();
                        m_pBackend->PollState();
                        return 0;
                    }
                    xdg_log.warnf( "Cross-GPU: the host compositor holds every image; reusing the oldest" );
                    oSlot = 0;
                    for ( uint32_t i = 1; i < k_uCrossGpuRing; i++ )
                    {
                        if ( slots[ i ].ulLastUse < slots[ *oSlot ].ulLastUse )
                            oSlot = i;
                    }
                    // Never write one our own copy is still writing.
                    if ( slots[ *oSlot ].bGpuBusy )
                        vulkan_cross_gpu_wait( m_CrossGpuSlots[ uSlotBase + *oSlot ].ulCopyPoint, ~0ull );
                }
                m_uCrossGpuNoSlot = 0;
                frame.oSlot = uSlotBase + *oSlot;
            }

            frame.uFrame = vulkan_cross_gpu_begin_frame();
            std::optional<CrossGpuSubmit_t> oSubmit;
            if ( choice.ePath == ags_cross_gpu::Path::Copy )
            {
                frame.pSrc = pLayer0->tex;
                frame.pImage = ring[ *frame.oSlot - uSlotBase ];
                frame.bCopyBuffer = !bOwnCopyRing && frame.pImage->GetCopyBackendFb() != nullptr;
                // The same pixels the composite would write (SDR only), so the same description.
                frame.eColorspace = GAMESCOPE_APP_TEXTURE_COLORSPACE_SRGB;
                oSubmit = vulkan_cross_gpu_submit( frame.uFrame, frame.pSrc, frame.pImage, std::nullopt, m_bCrossGpuSyncobj );
            }
            else
            {
                vulkan_cross_gpu_arm_composite_timing( frame.uFrame );
                std::optional<uint64_t> oCompositeSeq = vulkan_composite( (FrameInfo_t *)pFrameInfo, nullptr, false );
                if ( !oCompositeSeq )
                {
                    xdg_log.errorf( "vulkan_composite failed" );
                    return -EINVAL;
                }
                gamescope::Rc<CVulkanTexture> pOutput = vulkan_get_last_output_image( false, false );
                frame.eColorspace = pFrameInfo->outputEncodingEOTF == EOTF_PQ ? GAMESCOPE_APP_TEXTURE_COLORSPACE_HDR10_PQ : GAMESCOPE_APP_TEXTURE_COLORSPACE_SRGB;
                if ( frame.oSlot )
                {
                    frame.pSrc = pOutput;
                    frame.pImage = ring[ *frame.oSlot - uSlotBase ];
                    oSubmit = vulkan_cross_gpu_submit( frame.uFrame, frame.pSrc, frame.pImage, oCompositeSeq, m_bCrossGpuSyncobj );
                }
                else
                {
                    frame.pImage = pOutput;
                    oSubmit = vulkan_cross_gpu_submit( frame.uFrame, nullptr, nullptr, oCompositeSeq, false );
                }
            }
            if ( !oSubmit )
                return -EINVAL;
            frame.ulPoint = oSubmit->ulPoint;

            if ( frame.oSlot )
            {
                m_CrossGpuSlots[ *frame.oSlot ].ulLastUse = ++m_ulCrossGpuFrames;
                m_CrossGpuSlots[ *frame.oSlot ].ulCopyPoint = frame.ulPoint;
            }

            if ( m_bCrossGpuSyncobj && !ImportAcquirePoint( oSubmit->nSyncFd, frame.ulPoint ) )
            {
                // Already complete (no sync_file) or the import failed: signal the point from here once it is.
                vulkan_cross_gpu_wait( frame.ulPoint, ~0ull );
                uint32_t uHandle = m_uAcquireHandle;
                drmSyncobjTimelineSignal( m_nSyncobjDrmFd, &uHandle, &frame.ulPoint, 1 );
            }
            else if ( !m_bCrossGpuSyncobj && oSubmit->nSyncFd >= 0 )
                close( oSubmit->nSyncFd );
        }

        if ( !frame.ulPoint )
        {
            // Hidden: nothing to wait for.
            CommitCrossGpu( frame );
            GetVBlankTimer().UpdateLastDrawTime( get_time_in_nanos() - frame.ulWakeupTime );
        }
        else if ( m_bCrossGpuBlock )
        {
            vulkan_cross_gpu_wait( frame.ulPoint, ~0ull );
            CommitCrossGpu( frame );
            CompleteCrossGpu( frame, get_time_in_nanos() );
        }
        else
        {
            // With explicit sync the host compositor waits for the image; otherwise the commit
            // goes out from the main loop once the waiter sees the GPU finish.
            if ( m_bCrossGpuSyncobj )
                CommitCrossGpu( frame );
            const uint64_t ulPoint = frame.ulPoint;
            m_oCrossGpuPending = std::move( frame );
            {
                std::scoped_lock lock( m_CrossGpuWaiterMutex );
                m_ulCrossGpuWant = ulPoint;
            }
            m_CrossGpuWaiterCv.notify_one();
        }

        GetVBlankTimer().UpdateWasCompositing( true );

        m_pBackend->PollState();

        const uint64_t ulNow = get_time_in_nanos();
        if ( m_bVisible )
            m_CrossGpuStats.frame( choice.ePath, choice.pszReason, ulNow - ulStart );
        if ( ulNow - m_ulCrossGpuStatsStart >= 1'000'000'000ull )
        {
            if ( sw.bStats )
            {
                const char *pszSync = m_bCrossGpuBlock ? "block" : m_bCrossGpuSyncobj ? "syncobj" : "thread";
                xdg_log.infof( "%s", m_CrossGpuStats.line( pszSync, vulkan_cross_gpu_queue_desc() ).c_str() );
            }
            m_CrossGpuStats = {};
            m_ulCrossGpuStatsStart = ulNow;
        }

        return 0;
    }

    GamescopeScreenType CWaylandConnector::GetScreenType() const
    {
        return gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL;
    }
    GamescopePanelOrientation CWaylandConnector::GetCurrentOrientation() const
    {
        return GAMESCOPE_PANEL_ORIENTATION_0;
    }
    bool CWaylandConnector::SupportsHDR() const
    {
        return GetHDRInfo().IsHDR10();
    }
    bool CWaylandConnector::IsHDRActive() const
    {
        // XXX: blah
        return false;
    }
    const BackendConnectorHDRInfo &CWaylandConnector::GetHDRInfo() const
    {
        return m_HDRInfo;
    }
    bool CWaylandConnector::IsVRRActive() const
    {
        return cv_adaptive_sync && m_bHostCompositorIsCurrentlyVRR;
    }
    std::span<const BackendMode> CWaylandConnector::GetModes() const
    {
        return std::span<const BackendMode>{};
    }

    bool CWaylandConnector::SupportsVRR() const
    {
        return CurrentDisplaySupportsVRR();
    }

    std::span<const uint8_t> CWaylandConnector::GetRawEDID() const
    {
        return std::span<const uint8_t>{ m_FakeEdid.begin(), m_FakeEdid.end() };
    }
    std::span<const uint32_t> CWaylandConnector::GetValidDynamicRefreshRates() const
    {
        return std::span<const uint32_t>{};
    }

    void CWaylandConnector::GetNativeColorimetry(
        bool bHDR10,
        displaycolorimetry_t *displayColorimetry, EOTF *displayEOTF,
        displaycolorimetry_t *outputEncodingColorimetry, EOTF *outputEncodingEOTF ) const
    {
        *displayColorimetry = m_DisplayColorimetry;
        *displayEOTF = EOTF_Gamma22;

        if ( bHDR10 && GetHDRInfo().IsHDR10() )
        {
            // For HDR10 output, expected content colorspace != native colorspace.
            *outputEncodingColorimetry = displaycolorimetry_2020;
            *outputEncodingEOTF = GetHDRInfo().eOutputEncodingEOTF;
        }
        else
        {
            // We always use default 'perceptual' intent, so
            // this should be correct for SDR content.
            *outputEncodingColorimetry = m_DisplayColorimetry;
            *outputEncodingEOTF = EOTF_Gamma22;
        }
    }


    void CWaylandConnector::SetCursorImage( std::shared_ptr<INestedHints::CursorInfo> info )
    {
        m_pBackend->SetCursorImage( std::move( info ) );
    }
    void CWaylandConnector::SetRelativeMouseMode( bool bRelative )
    {
        // TODO: Do more tracking across multiple connectors, and activity here if we ever want to use this.
        m_pBackend->SetRelativeMouseMode( m_Planes[0].GetSurface(), bRelative );
    }
    void CWaylandConnector::UpdateToplevel()
    {
        bool bRemote;
        {
            std::lock_guard lock( ags_remote::g_OutputMutex );
            bRemote = ags_remote::g_Output.Remote();
        }
        switch ( ags_remote::toplevel_step( m_bVisible, bRemote, m_Planes[0].HasToplevel() ) )
        {
            case ags_remote::Toplevel::Drop:
                m_Planes[0].DropToplevel();
                break;
            case ags_remote::Toplevel::Create:
                m_Planes[0].CreateToplevel();
                SetIcon( m_pIcon );
                break;
            case ags_remote::Toplevel::Keep:
                break;
        }
    }
    void CWaylandConnector::SetVisible( bool bVisible )
    {
        if ( m_bVisible == bVisible )
            return;

        m_bVisible = bVisible;
        force_repaint();
    }
    std::optional<std::pair<uint32_t, uint32_t>> CWaylandConnector::FollowPhysicalSize( uint32_t uScale ) const
    {
        if ( !m_oFollowSize )
            return std::nullopt;
        return std::pair{ ags_follow::exact_physical( m_oFollowSize->width, uScale ), ags_follow::exact_physical( m_oFollowSize->height, uScale ) };
    }

    bool CWaylandConnector::SetFollowWindow( uint32_t uWidth, uint32_t uHeight )
    {
        if ( uWidth && uHeight )
            m_oFollowSize = ags_follow::Size{ uWidth, uHeight };
        else
            m_oFollowSize.reset();
        m_bDesiredFullscreenState = !m_oFollowSize;

        // Once the host window is floating it takes the followed size; the configure that
        // leaving fullscreen brings is handled in LibDecor_Frame_Configure. A maximized or tiled
        // window keeps its configured size (xdg-shell requires it), the game drawn 1:1 inside.
        auto oSize = FollowPhysicalSize( m_Planes[0].GetScale() );
        if ( oSize && !g_bFullscreen && m_bVisible && m_Planes[0].IsFloating() &&
             ( oSize->first != g_nOutputWidth || oSize->second != g_nOutputHeight ) )
        {
            xdg_log.infof( "Follow window: %ux%u", oSize->first, oSize->second );
            ags_remote::SetWindowSize( g_nOutputWidth, g_nOutputHeight, oSize->first, oSize->second );
            m_Planes[0].RequestDecorCommit();
            force_repaint();
        }
        return true;
    }

    std::optional<std::pair<uint32_t, uint32_t>> CWaylandConnector::FollowContentSize( uint32_t uWidth, uint32_t uHeight ) const
    {
        const uint64_t ul = m_ulFollowContent;
        if ( !ul )
            return std::nullopt;
        auto [uMaxWidth, uMaxHeight] = m_Planes[0].OutputSize();
        // The offered height kept, as SetFollowContent does, so an offered size never shrinks the window.
        const ags_follow::Size size = ags_follow::window_for( { uint32_t( ul >> 32 ), uint32_t( ul ) }, uHeight, uMaxWidth, uMaxHeight );
        if ( !size.width )
            return std::nullopt;
        return std::pair{ size.width, size.height };
    }

    bool CWaylandConnector::SetFollowContent( uint32_t uWidth, uint32_t uHeight )
    {
        m_ulFollowContent = ( uint64_t( uWidth ) << 32 ) | uHeight;

        // A floating window keeps its height and takes the picture's shape, within the desktop
        // output. Fullscreen, maximized and tiled windows keep their size, the picture fitted inside;
        // FollowContentSize shapes the window when it floats again.
        if ( g_bFullscreen || !m_bVisible || !m_Planes[0].IsFloating() || m_oFollowSize )
            return true;
        auto [uMaxWidth, uMaxHeight] = m_Planes[0].OutputSize();
        const ags_follow::Size size = ags_follow::window_for( { uWidth, uHeight }, g_nOutputHeight, uMaxWidth, uMaxHeight );
        if ( size.width && ( size.width != g_nOutputWidth || size.height != g_nOutputHeight ) )
        {
            xdg_log.debugf( "AGS follow: window %ux%u -> %ux%u", g_nOutputWidth, g_nOutputHeight, size.width, size.height );
            ags_remote::SetWindowSize( g_nOutputWidth, g_nOutputHeight, size.width, size.height );
            m_Planes[0].RequestDecorCommit();
            force_repaint();
        }
        return true;
    }

    void CWaylandConnector::SetTitle( std::shared_ptr<std::string> pAppTitle )
    {
        std::string szTitle = pAppTitle ? *pAppTitle : ags_identity::title();
        if ( g_bGrabbed )
            szTitle += " (grabbed)";
        m_Planes[0].SetTitle( szTitle );
    }
    void CWaylandConnector::SetIcon( std::shared_ptr<std::vector<uint32_t>> uIconPixels )
    {
        m_pIcon = uIconPixels;
        if ( !m_pBackend->GetToplevelIconManager() || !m_Planes[0].HasToplevel() )
            return;

        if ( uIconPixels && uIconPixels->size() >= 3 )
        {
            xdg_toplevel_icon_v1 *pIcon = xdg_toplevel_icon_manager_v1_create_icon( m_pBackend->GetToplevelIconManager() );
            if ( !pIcon )
            {
                xdg_log.errorf( "Failed to create xdg_toplevel_icon_v1" );
                return;
            }
            defer( xdg_toplevel_icon_v1_destroy( pIcon ) );

            const uint32_t uWidth  = ( *uIconPixels )[0];
            const uint32_t uHeight = ( *uIconPixels )[1];

            const uint32_t uStride = uWidth * 4;
            const uint32_t uSize   = uStride * uHeight;
            int32_t nFd = CreateShmBuffer( uSize, &( *uIconPixels )[2] );
            if ( nFd < 0 )
            {
                xdg_log.errorf( "Failed to create/map shm buffer" );
                return;
            }
            defer( close( nFd ) );

            wl_shm_pool *pPool = wl_shm_create_pool( m_pBackend->GetShm(), nFd, uSize );
            defer( wl_shm_pool_destroy( pPool ) );

            wl_buffer *pBuffer = wl_shm_pool_create_buffer( pPool, 0, uWidth, uHeight, uStride, WL_SHM_FORMAT_ARGB8888 );
            defer( wl_buffer_destroy( pBuffer ) );

            xdg_toplevel_icon_v1_add_buffer( pIcon, pBuffer, 1 );

            xdg_toplevel_icon_manager_v1_set_icon( m_pBackend->GetToplevelIconManager(), m_Planes[0].GetXdgToplevel(), pIcon );
        }
        else
        {
            xdg_toplevel_icon_manager_v1_set_icon( m_pBackend->GetToplevelIconManager(), m_Planes[0].GetXdgToplevel(), nullptr );
        }
    }

    void CWaylandConnector::SetSelection( std::shared_ptr<std::string> szContents, GamescopeSelection eSelection )
    {
        if ( m_pBackend->m_pDataDeviceManager && !m_pBackend->m_pDataDevice )
            m_pBackend->m_pDataDevice = wl_data_device_manager_get_data_device( m_pBackend->m_pDataDeviceManager, m_pBackend->m_pSeat );

        if ( m_pBackend->m_pPrimarySelectionDeviceManager && !m_pBackend->m_pPrimarySelectionDevice )
            m_pBackend->m_pPrimarySelectionDevice = zwp_primary_selection_device_manager_v1_get_device( m_pBackend->m_pPrimarySelectionDeviceManager, m_pBackend->m_pSeat );

        if ( eSelection == GAMESCOPE_SELECTION_CLIPBOARD && m_pBackend->m_pDataDevice )
        {
            m_pBackend->m_pClipboard = szContents;
            wl_data_source *source = wl_data_device_manager_create_data_source( m_pBackend->m_pDataDeviceManager );
            wl_data_source_add_listener( source, &m_pBackend->s_DataSourceListener, m_pBackend );
            wl_data_source_offer( source, "text/plain" );
            wl_data_source_offer( source, "text/plain;charset=utf-8" );
            wl_data_source_offer( source, "TEXT" );
            wl_data_source_offer( source, "STRING" );
            wl_data_source_offer( source, "UTF8_STRING" );
            wl_data_device_set_selection( m_pBackend->m_pDataDevice, source, m_pBackend->m_uKeyboardEnterSerial );
        }
        else if ( eSelection == GAMESCOPE_SELECTION_PRIMARY && m_pBackend->m_pPrimarySelectionDevice )
        {
            m_pBackend->m_pPrimarySelection = szContents;
            zwp_primary_selection_source_v1 *source = zwp_primary_selection_device_manager_v1_create_source( m_pBackend->m_pPrimarySelectionDeviceManager );
            zwp_primary_selection_source_v1_add_listener( source, &m_pBackend->s_PrimarySelectionSourceListener, m_pBackend );
            zwp_primary_selection_source_v1_offer( source, "text/plain" );
            zwp_primary_selection_source_v1_offer( source, "text/plain;charset=utf-8" );
            zwp_primary_selection_source_v1_offer( source, "TEXT" );
            zwp_primary_selection_source_v1_offer( source, "STRING" );
            zwp_primary_selection_source_v1_offer( source, "UTF8_STRING" );
            zwp_primary_selection_device_v1_set_selection( m_pBackend->m_pPrimarySelectionDevice, source, m_pBackend->m_uPointerEnterSerial );
        }
    }

    //////////////////
    // CWaylandPlane
    //////////////////

    CWaylandPlane::CWaylandPlane( CWaylandConnector *pConnector )
        : m_pConnector{ pConnector }
        , m_pBackend{ pConnector->GetBackend() }
    {
    }

    CWaylandPlane::~CWaylandPlane()
    {
        std::scoped_lock lock{ m_PlaneStateLock };

        m_eWindowState = LIBDECOR_WINDOW_STATE_NONE;
        m_pOutputs.clear();
        m_bNeedsDecorCommit = false;

        m_oCurrentPlaneState = std::nullopt;

        if ( m_pFrame )
            libdecor_frame_unref( m_pFrame ); // Ew.

        if ( m_pSubsurface )
            wl_subsurface_destroy( m_pSubsurface );
        if ( m_pFractionalScale )
            wp_fractional_scale_v1_destroy( m_pFractionalScale );
        if ( m_pWPColorManagedSurface )
            wp_color_management_surface_v1_destroy( m_pWPColorManagedSurface );
        if ( m_pWPColorManagedSurfaceFeedback )
            wp_color_management_surface_feedback_v1_destroy( m_pWPColorManagedSurfaceFeedback );
        if ( m_pFrogColorManagedSurface )
            frog_color_managed_surface_destroy( m_pFrogColorManagedSurface );
        if ( m_pViewport )
            wp_viewport_destroy( m_pViewport );
        if ( m_pSurface )
            wl_surface_destroy( m_pSurface );
    }

    bool CWaylandPlane::Init( CWaylandPlane *pParent, CWaylandPlane *pSiblingBelow )
    {
        m_pParent = pParent;
        m_pSurface = wl_compositor_create_surface( m_pBackend->GetCompositor() );
        wl_surface_set_user_data( m_pSurface, this );
        wl_surface_add_listener( m_pSurface, &s_SurfaceListener, this );

        m_pViewport = wp_viewporter_get_viewport( m_pBackend->GetViewporter(), m_pSurface );

        if ( m_pBackend->GetWPColorManager() )
        {
            m_pWPColorManagedSurface = wp_color_manager_v1_get_surface( m_pBackend->GetWPColorManager(), m_pSurface );
            m_pWPColorManagedSurfaceFeedback = wp_color_manager_v1_get_surface_feedback( m_pBackend->GetWPColorManager(), m_pSurface );

            // Only add the listener for the toplevel to avoid useless spam.
            if ( !pParent )
                wp_color_management_surface_feedback_v1_add_listener( m_pWPColorManagedSurfaceFeedback, &s_WPColorManagementSurfaceListener, this );

            UpdateWPPreferredColorManagement();
        }
        else if ( m_pBackend->GetFrogColorManagementFactory() )
        {
            m_pFrogColorManagedSurface = frog_color_management_factory_v1_get_color_managed_surface( m_pBackend->GetFrogColorManagementFactory(), m_pSurface );

            // Only add the listener for the toplevel to avoid useless spam.
            if ( !pParent )
                frog_color_managed_surface_add_listener( m_pFrogColorManagedSurface, &s_FrogColorManagedSurfaceListener, this );
        }

        if ( m_pBackend->GetFractionalScaleManager() )
        {
            m_pFractionalScale = wp_fractional_scale_manager_v1_get_fractional_scale( m_pBackend->GetFractionalScaleManager(), m_pSurface );

            if ( !pParent )
                wp_fractional_scale_v1_add_listener( m_pFractionalScale, &s_FractionalScaleListener, this );
        }

        if ( !pParent )
        {
			wl_proxy_set_tag( (wl_proxy *)m_pSurface, &GAMESCOPE_toplevel_tag );
            CreateToplevel();
        }
        else
        {
			wl_proxy_set_tag( (wl_proxy *)m_pSurface, &GAMESCOPE_plane_tag );
            m_pSubsurface = wl_subcompositor_get_subsurface( m_pBackend->GetSubcompositor(), m_pSurface, pParent->GetSurface() );
            wl_subsurface_place_above( m_pSubsurface, pSiblingBelow->GetSurface() );
            wl_subsurface_set_sync( m_pSubsurface );
			// Allow pParent to receive input while covered by subsurface planes
			wl_surface_set_input_region( m_pSurface, m_pBackend->GetEmptyRegion() );
        }

        wl_surface_commit( m_pSurface );
        wl_display_roundtrip( m_pBackend->GetDisplay() );

        if ( m_pFrame )
            libdecor_frame_set_visibility( m_pFrame, !g_bBorderlessOutputWindow );

        return true;
    }

    uint32_t CWaylandPlane::GetScale() const
    {
        if ( m_pParent )
            return m_pParent->GetScale();

        return m_uFractionalScale;
    }

    void CWaylandPlane::Present( std::optional<WaylandPlaneState> oState )
    {
        {
            std::unique_lock lock( m_PlaneStateLock );
            m_oCurrentPlaneState = oState;
        }

        m_bLastPresentAttached = false;
        const std::optional<SyncPoints> oSyncPoints = std::exchange( m_oSyncPoints, std::nullopt );

        if ( oState )
        {
            assert( oState->pBuffer );

            if ( m_pFrame )
            {
                struct wp_presentation_feedback *pFeedback = wp_presentation_feedback( m_pBackend->GetPresentation(), m_pSurface );
                wp_presentation_feedback_add_listener( pFeedback, &s_PresentationFeedbackListener, this );
            }

            if ( m_pWPColorManagedSurface )
            {
                WaylandPlaneColorState colorState =
                {
                    .eColorspace  = oState->eColorspace,
                    .pHDRMetadata = oState->pHDRMetadata,
                };

                float flScale = cv_wayland_hdr10_saturation_scale;

                if ( !m_ColorState || *m_ColorState != colorState || m_flPreviousSaturationScale != flScale )
                {
                    m_ColorState = colorState;
                    m_flPreviousSaturationScale = flScale;

                    if ( m_pCurrentImageDescription )
                    {
                        wp_image_description_v1_destroy( m_pCurrentImageDescription );
                        m_pCurrentImageDescription = nullptr;
                    }

                    if ( oState->eColorspace == GAMESCOPE_APP_TEXTURE_COLORSPACE_SCRGB )
                    {
                        m_pCurrentImageDescription = wp_color_manager_v1_create_windows_scrgb( m_pBackend->GetWPColorManager() );
                    }
                    else if ( oState->eColorspace == GAMESCOPE_APP_TEXTURE_COLORSPACE_HDR10_PQ )
                    {
                        wp_image_description_creator_params_v1 *pParams = wp_color_manager_v1_create_parametric_creator( m_pBackend->GetWPColorManager() );

                        if ( close_enough( flScale, 1.0f ) )
                        {
                            wp_image_description_creator_params_v1_set_primaries_named( pParams, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020 );
                        }
                        else
                        {
                            wp_image_description_creator_params_v1_set_primaries( pParams,
                                (int32_t)(0.708 * flScale * 1'000'000.0),
                                (int32_t)(0.292 / flScale * 1'000'000.0),
                                (int32_t)(0.170 / flScale * 1'000'000.0),
                                (int32_t)(0.797 * flScale * 1'000'000.0),
                                (int32_t)(0.131 / flScale * 1'000'000.0),
                                (int32_t)(0.046 / flScale * 1'000'000.0),
                                (int32_t)(0.3127 * 1'000'000.0),
                                (int32_t)(0.3290 * 1'000'000.0) );
                        }
                        wp_image_description_creator_params_v1_set_tf_named( pParams, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ );
                        if ( m_ColorState->pHDRMetadata )
                        {
                            const hdr_metadata_infoframe *pInfoframe = &m_ColorState->pHDRMetadata->View<hdr_output_metadata>().hdmi_metadata_type1;

                            wp_image_description_creator_params_v1_set_mastering_display_primaries( pParams,
                                // Rescale...
                                (((int32_t)pInfoframe->display_primaries[0].x) * 1'000'000) / 0xC350,
                                (((int32_t)pInfoframe->display_primaries[0].y) * 1'000'000) / 0xC350,
                                (((int32_t)pInfoframe->display_primaries[1].x) * 1'000'000) / 0xC350,
                                (((int32_t)pInfoframe->display_primaries[1].y) * 1'000'000) / 0xC350,
                                (((int32_t)pInfoframe->display_primaries[2].x) * 1'000'000) / 0xC350,
                                (((int32_t)pInfoframe->display_primaries[2].y) * 1'000'000) / 0xC350,
                                (((int32_t)pInfoframe->white_point.x) * 1'000'000) / 0xC350,
                                (((int32_t)pInfoframe->white_point.y) * 1'000'000) / 0xC350);

                            wp_image_description_creator_params_v1_set_mastering_luminance( pParams,
                                pInfoframe->min_display_mastering_luminance,
                                pInfoframe->max_display_mastering_luminance );

                            wp_image_description_creator_params_v1_set_max_cll( pParams,
                                pInfoframe->max_cll );

                            wp_image_description_creator_params_v1_set_max_fall( pParams,
                                pInfoframe->max_fall );
                        }
                        m_pCurrentImageDescription = wp_image_description_creator_params_v1_create( pParams );
                    }
                }

                if ( m_pCurrentImageDescription )
                {
                    wp_color_management_surface_v1_set_image_description( m_pWPColorManagedSurface, m_pCurrentImageDescription, WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL );
                }
                else
                {
                    wp_color_management_surface_v1_unset_image_description( m_pWPColorManagedSurface );
                }
            }
            else if ( m_pFrogColorManagedSurface )
            {
                frog_color_managed_surface_set_render_intent( m_pFrogColorManagedSurface, FROG_COLOR_MANAGED_SURFACE_RENDER_INTENT_PERCEPTUAL );
                switch ( oState->eColorspace )
                {
                    default:
                    case GAMESCOPE_APP_TEXTURE_COLORSPACE_PASSTHRU:
                        frog_color_managed_surface_set_known_container_color_volume( m_pFrogColorManagedSurface, FROG_COLOR_MANAGED_SURFACE_PRIMARIES_UNDEFINED );
                        frog_color_managed_surface_set_known_transfer_function( m_pFrogColorManagedSurface, FROG_COLOR_MANAGED_SURFACE_TRANSFER_FUNCTION_UNDEFINED );
                        break;
                    case GAMESCOPE_APP_TEXTURE_COLORSPACE_LINEAR:
                    case GAMESCOPE_APP_TEXTURE_COLORSPACE_SRGB:
                        frog_color_managed_surface_set_known_container_color_volume( m_pFrogColorManagedSurface, FROG_COLOR_MANAGED_SURFACE_PRIMARIES_REC709 );
                        frog_color_managed_surface_set_known_transfer_function( m_pFrogColorManagedSurface, FROG_COLOR_MANAGED_SURFACE_TRANSFER_FUNCTION_GAMMA_22 );
                        break;
                    case GAMESCOPE_APP_TEXTURE_COLORSPACE_HDR10_PQ:
                        frog_color_managed_surface_set_known_container_color_volume( m_pFrogColorManagedSurface, FROG_COLOR_MANAGED_SURFACE_PRIMARIES_REC2020 );
                        frog_color_managed_surface_set_known_transfer_function( m_pFrogColorManagedSurface, FROG_COLOR_MANAGED_SURFACE_TRANSFER_FUNCTION_ST2084_PQ );
                        break;
                    case GAMESCOPE_APP_TEXTURE_COLORSPACE_SCRGB:
                        frog_color_managed_surface_set_known_container_color_volume( m_pFrogColorManagedSurface, FROG_COLOR_MANAGED_SURFACE_PRIMARIES_REC709 );
                        frog_color_managed_surface_set_known_transfer_function( m_pFrogColorManagedSurface, FROG_COLOR_MANAGED_SURFACE_TRANSFER_FUNCTION_SCRGB_LINEAR );
                        break;
                }
            }

            // Fraction with denominator of 120 per. spec
            const uint32_t uScale = oState->uFractionalScale;

            wp_viewport_set_source(
                m_pViewport,
                wl_fixed_from_double( oState->flSrcX ),
                wl_fixed_from_double( oState->flSrcY ),
                wl_fixed_from_double( oState->flSrcWidth ),
                wl_fixed_from_double( oState->flSrcHeight ) );
            wp_viewport_set_destination(
                m_pViewport,
                WaylandScaleToLogical( oState->nDstWidth, uScale ),
                WaylandScaleToLogical( oState->nDstHeight, uScale ) );

            if ( m_pSubsurface )
            {
                wl_subsurface_set_position(
                    m_pSubsurface,
                    WaylandScaleToLogical( oState->nDestX, uScale ),
                    WaylandScaleToLogical( oState->nDestY, uScale ) );
            }
            // The x/y here does nothing? Why? What is it for...
            // Use the subsurface set_position thing instead.
            if ( m_pFrame && m_bUnmappedAwaitingConfigure )
                return;

            m_bHasAttachedBuffer = true;

            if ( oSyncPoints )
            {
                wp_linux_drm_syncobj_surface_v1_set_acquire_point( oSyncPoints->pSurface, oSyncPoints->pAcquire, uint32_t( oSyncPoints->ulAcquire >> 32 ), uint32_t( oSyncPoints->ulAcquire ) );
                wp_linux_drm_syncobj_surface_v1_set_release_point( oSyncPoints->pSurface, oSyncPoints->pRelease, uint32_t( oSyncPoints->ulRelease >> 32 ), uint32_t( oSyncPoints->ulRelease ) );
            }
            m_bLastPresentAttached = true;

            wl_surface_attach( m_pSurface, oState->pBuffer, 0, 0 );
            wl_surface_damage( m_pSurface, 0, 0, INT32_MAX, INT32_MAX );
            wl_surface_set_opaque_region( m_pSurface, oState->bOpaque ? m_pBackend->GetFullRegion() : nullptr );
            wl_surface_set_buffer_scale( m_pSurface, 1 );
        }
        else
        {
            // Attaching NULL only unmaps (and so requires a new configure) if a buffer was mapped.
            if ( m_pFrame && m_bHasAttachedBuffer )
            {
                m_bUnmappedAwaitingConfigure = true;
                m_bToplevelStateReset = true;
            }

            m_bHasAttachedBuffer = false;

            wl_surface_attach( m_pSurface, nullptr, 0, 0 );
            wl_surface_damage( m_pSurface, 0, 0, INT32_MAX, INT32_MAX );
        }
    }

    void CWaylandPlane::CommitLibDecor( libdecor_configuration *pConfiguration )
    {
        int32_t uScale = GetScale();
        libdecor_state *pState = libdecor_state_new(
            WaylandScaleToLogical( g_nOutputWidth, uScale ),
            WaylandScaleToLogical( g_nOutputHeight, uScale ) );
        libdecor_frame_commit( m_pFrame, pState, pConfiguration );
        libdecor_state_free( pState );
    }

    void CWaylandPlane::Commit()
    {
        if ( m_bNeedsDecorCommit && m_pFrame )
        {
            CommitLibDecor( nullptr );
            m_bNeedsDecorCommit = false;
        }

        wl_surface_commit( m_pSurface );

        // Unmapping resets the toplevel, so restore it before the next initial commit.
        if ( m_bToplevelStateReset && m_pFrame )
        {
            libdecor_frame_set_app_id( m_pFrame, ags_identity::app_id().c_str() );
            // libdecor skips a title it already sent.
            xdg_toplevel_set_title( GetXdgToplevel(), libdecor_frame_get_title( m_pFrame ) );
            m_bToplevelStateReset = false;
        }
    }

    void CWaylandPlane::CreateToplevel()
    {
        m_pFrame = libdecor_decorate( m_pBackend->GetLibDecor(), m_pSurface, &s_LibDecorFrameInterface, this );
        libdecor_frame_set_title( m_pFrame, m_szTitle.c_str() );
        libdecor_frame_set_app_id( m_pFrame, ags_identity::app_id().c_str() );
        libdecor_frame_map( m_pFrame );
        libdecor_frame_set_visibility( m_pFrame, !g_bBorderlessOutputWindow );
        // The new toplevel maps with its first configure; no buffer until then.
        m_bUnmappedAwaitingConfigure = true;
        m_bHasAttachedBuffer = false;
        m_bToplevelStateReset = false;
        wl_surface_commit( m_pSurface );
    }

    void CWaylandPlane::DropToplevel()
    {
        if ( !m_pFrame )
            return;
        // The surface already holds a null buffer; destroying the xdg objects removes the entry.
        libdecor_frame_unref( m_pFrame );
        m_pFrame = nullptr;
        m_eWindowState = LIBDECOR_WINDOW_STATE_NONE;
        m_bNeedsDecorCommit = false;
        m_bUnmappedAwaitingConfigure = false;
        m_bToplevelStateReset = false;
    }

    void CWaylandPlane::SetTitle( const std::string &szTitle )
    {
        m_szTitle = szTitle;
        if ( m_pFrame )
            libdecor_frame_set_title( m_pFrame, m_szTitle.c_str() );
    }

    xdg_toplevel *CWaylandPlane::GetXdgToplevel() const
    {
        if ( !m_pFrame )
            return nullptr;

        return libdecor_frame_get_xdg_toplevel( m_pFrame );
    }

    void CWaylandPlane::Present( const FrameInfo_t::Layer_t *pLayer )
    {
        CWaylandFb *pWaylandFb = pLayer && pLayer->tex != nullptr ? static_cast<CWaylandFb*>( pLayer->tex->GetBackendFb()->EnsureImported() ) : nullptr;
        wl_buffer *pBuffer = pWaylandFb ? pWaylandFb->GetHostBuffer() : nullptr;

        if ( pBuffer )
        {
            pWaylandFb->OnCompositorAcquire();

            Present(
                ClipPlane( WaylandPlaneState
                {
                    .pBuffer     = pBuffer,
                    .nDestX      = int32_t( -pLayer->offset.x ),
                    .nDestY      = int32_t( -pLayer->offset.y ),
                    .flSrcX      = 0.0,
                    .flSrcY      = 0.0,
                    .flSrcWidth  = double( pLayer->tex->width() ),
                    .flSrcHeight = double( pLayer->tex->height() ),
                    .nDstWidth   = int32_t( ceil( pLayer->tex->width() / double( pLayer->scale.x ) ) ),
                    .nDstHeight  = int32_t( ceil( pLayer->tex->height() / double( pLayer->scale.y ) ) ),
                    .eColorspace = pLayer->colorspace,
                    .pHDRMetadata = pLayer->hdr_metadata_blob,
                    .bOpaque     = pLayer->zpos == g_zposBase,
                    .uFractionalScale = GetScale(),
                } ) );
        }
        else
        {
            Present( std::nullopt );
        }
    }

    void CWaylandPlane::UpdateVRRRefreshRate()
    {
        if ( m_pParent )
            return;

        if ( !m_pConnector->HostCompositorIsCurrentlyVRR() )
            return;

        if ( m_pOutputs.empty() )
            return;

        int32_t nLargestRefreshRateMhz = 0;
        uint64_t ulOutputSize = 0;
        for ( wl_output *pOutput : m_pOutputs )
        {
            WaylandOutputInfo *pOutputInfo = m_pBackend->GetOutputInfo( pOutput );
            if ( !pOutputInfo )
                continue;

            nLargestRefreshRateMhz = std::max( nLargestRefreshRateMhz, pOutputInfo->nRefresh );
            const uint64_t ulSize = ( uint64_t( uint32_t( pOutputInfo->nWidth ) ) << 32 ) | uint32_t( pOutputInfo->nHeight );
            if ( uint64_t( uint32_t( pOutputInfo->nWidth ) ) * uint32_t( pOutputInfo->nHeight ) > uint64_t( ulOutputSize >> 32 ) * uint32_t( ulOutputSize ) )
                ulOutputSize = ulSize;
        }
        m_ulOutputSize = ulOutputSize;

        if ( nLargestRefreshRateMhz && nLargestRefreshRateMhz != g_nOutputRefresh )
        {
            // TODO(strategy): We should pick the largest refresh rate.
            xdg_log.infof( "Changed refresh to: %.3fhz", ConvertmHzToHz( (float) nLargestRefreshRateMhz ) );
            ags_remote::SetWindowRefresh( g_nOutputRefresh, nLargestRefreshRateMhz );
        }
    }

    void CWaylandPlane::Wayland_Surface_Enter( wl_surface *pSurface, wl_output *pOutput )
    {
		if ( !IsGamescopeToplevel( pSurface ) )
			return;

        m_pOutputs.emplace_back( pOutput );

        UpdateVRRRefreshRate();
    }
    void CWaylandPlane::Wayland_Surface_Leave( wl_surface *pSurface, wl_output *pOutput )
    {
		if ( !IsGamescopeToplevel( pSurface ) )
			return;

        std::erase( m_pOutputs, pOutput );

        UpdateVRRRefreshRate();
    }

    void CWaylandPlane::LibDecor_Frame_Configure( libdecor_frame *pFrame, libdecor_configuration *pConfiguration )
    {
	    if ( !libdecor_configuration_get_window_state( pConfiguration, &m_eWindowState ) )
		    m_eWindowState = LIBDECOR_WINDOW_STATE_NONE;

        int32_t uScale = GetScale();

        int nWidth, nHeight;
        if ( !libdecor_configuration_get_content_size( pConfiguration, m_pFrame, &nWidth, &nHeight ) )
        {
            // XXX(virtual connector): Move g_nOutputWidth etc to connector.
            // Right now we are doubling this up when we should not be.
            //
            // Which is causing problems.
            nWidth  = WaylandScaleToLogical( g_nOutputWidth, uScale );
            nHeight = WaylandScaleToLogical( g_nOutputHeight, uScale );
        }
        uint32_t uWidth  = WaylandScaleToPhysical( nWidth, uScale );
        uint32_t uHeight = WaylandScaleToPhysical( nHeight, uScale );

        // A floating window keeps the followed game window's size whatever the host suggests.
        if ( !m_pParent && IsFloating() )
        {
            if ( auto oSize = m_pConnector->FollowPhysicalSize( uScale ) )
            {
                uWidth  = oSize->first;
                uHeight = oSize->second;
            }
            else if ( auto oContent = m_pConnector->FollowContentSize( uWidth, uHeight ) )
            {
                uWidth  = oContent->first;
                uHeight = oContent->second;
            }
        }
        // AGS_REMOTE owns the output: the window's size is kept for when it ends.
        ags_remote::SetWindowSize( g_nOutputWidth, g_nOutputHeight, uWidth, uHeight );

        m_bUnmappedAwaitingConfigure = false;

        CommitLibDecor( pConfiguration );

        force_repaint();
	}
    void CWaylandPlane::LibDecor_Frame_Close( libdecor_frame *pFrame )
    {
        raise( SIGTERM );
    }
    void CWaylandPlane::LibDecor_Frame_Commit( libdecor_frame *pFrame )
    {
        m_bNeedsDecorCommit = true;
        force_repaint();
    }
    void CWaylandPlane::LibDecor_Frame_DismissPopup( libdecor_frame *pFrame, const char *pSeatName )
    {
    }

    void CWaylandPlane::Wayland_PresentationFeedback_SyncOutput( struct wp_presentation_feedback *pFeedback, wl_output *pOutput )
    {
    }
    void CWaylandPlane::Wayland_PresentationFeedback_Presented( struct wp_presentation_feedback *pFeedback, uint32_t uTVSecHi, uint32_t uTVSecLo, uint32_t uTVNSec, uint32_t uRefreshCycle, uint32_t uSeqHi, uint32_t uSeqLo, uint32_t uFlags )
    {
        uint64_t ulTime = ( ( ( uint64_t( uTVSecHi ) << 32ul ) | uTVSecLo ) * 1'000'000'000lu ) +
                          ( uint64_t( uTVNSec ) );

        if ( uRefreshCycle )
        {
            int32_t nRefresh = RefreshCycleTomHz( uRefreshCycle );
            if ( nRefresh && nRefresh != g_nOutputRefresh )
            {
                xdg_log.infof( "Changed refresh to: %.3fhz", ConvertmHzToHz( (float) nRefresh ) );
                ags_remote::SetWindowRefresh( g_nOutputRefresh, nRefresh );
            }

            m_pConnector->SetHostCompositorIsCurrentlyVRR( false );
        }
        else
        {
            m_pConnector->SetHostCompositorIsCurrentlyVRR( true );

            UpdateVRRRefreshRate();
        }

        GetVBlankTimer().MarkVBlank( ulTime, true );
        wp_presentation_feedback_destroy( pFeedback );

        // Nudge so that steamcompmgr releases commits.
        nudge_steamcompmgr();
    }
    void CWaylandPlane::Wayland_PresentationFeedback_Discarded( struct wp_presentation_feedback *pFeedback )
    {
        wp_presentation_feedback_destroy( pFeedback );

        // Nudge so that steamcompmgr releases commits.
        nudge_steamcompmgr();
    }

    void CWaylandPlane::Wayland_FrogColorManagedSurface_PreferredMetadata(
        frog_color_managed_surface *pFrogSurface,
        uint32_t uTransferFunction,
        uint32_t uOutputDisplayPrimaryRedX,
        uint32_t uOutputDisplayPrimaryRedY,
        uint32_t uOutputDisplayPrimaryGreenX,
        uint32_t uOutputDisplayPrimaryGreenY,
        uint32_t uOutputDisplayPrimaryBlueX,
        uint32_t uOutputDisplayPrimaryBlueY,
        uint32_t uOutputWhitePointX,
        uint32_t uOutputWhitePointY,
        uint32_t uMaxLuminance,
        uint32_t uMinLuminance,
        uint32_t uMaxFullFrameLuminance )
    {
        auto *pHDRInfo = &m_pConnector->m_HDRInfo;
        pHDRInfo->bExposeHDRSupport         = ( cv_hdr_enabled && uTransferFunction == FROG_COLOR_MANAGED_SURFACE_TRANSFER_FUNCTION_ST2084_PQ );
        pHDRInfo->eOutputEncodingEOTF       = ( cv_hdr_enabled && uTransferFunction == FROG_COLOR_MANAGED_SURFACE_TRANSFER_FUNCTION_ST2084_PQ ) ? EOTF_PQ : EOTF_Gamma22;
        pHDRInfo->uMaxContentLightLevel     = uMaxLuminance;
        pHDRInfo->uMaxFrameAverageLuminance = uMaxFullFrameLuminance;
        pHDRInfo->uMinContentLightLevel     = uMinLuminance;

        auto *pDisplayColorimetry = &m_pConnector->m_DisplayColorimetry;
        pDisplayColorimetry->primaries.r = glm::vec2{ uOutputDisplayPrimaryRedX * 0.00002f, uOutputDisplayPrimaryRedY * 0.00002f };
        pDisplayColorimetry->primaries.g = glm::vec2{ uOutputDisplayPrimaryGreenX * 0.00002f, uOutputDisplayPrimaryGreenY * 0.00002f };
        pDisplayColorimetry->primaries.b = glm::vec2{ uOutputDisplayPrimaryBlueX * 0.00002f, uOutputDisplayPrimaryBlueY * 0.00002f };
        pDisplayColorimetry->white = glm::vec2{ uOutputWhitePointX * 0.00002f, uOutputWhitePointY * 0.00002f };

        xdg_log.infof( "PreferredMetadata: Red: %g %g, Green: %g %g, Blue: %g %g, White: %g %g, Max Luminance: %u nits, Min Luminance: %g nits, Max Full Frame Luminance: %u nits",
            uOutputDisplayPrimaryRedX * 0.00002, uOutputDisplayPrimaryRedY * 0.00002,
            uOutputDisplayPrimaryGreenX * 0.00002, uOutputDisplayPrimaryGreenY * 0.00002,
            uOutputDisplayPrimaryBlueX * 0.00002, uOutputDisplayPrimaryBlueY * 0.00002,
            uOutputWhitePointX * 0.00002, uOutputWhitePointY * 0.00002,
            uint32_t( uMaxLuminance ),
            uMinLuminance * 0.0001,
            uint32_t( uMaxFullFrameLuminance ) );
    }

    //

    void CWaylandPlane::Wayland_WPColorManagementSurfaceFeedback_PreferredChanged( wp_color_management_surface_feedback_v1 *pColorManagementSurface, unsigned int data)
    {
        UpdateWPPreferredColorManagement();
    }

    void CWaylandPlane::UpdateWPPreferredColorManagement()
    {
        if ( m_pParent )
            return;

        wp_image_description_v1 *pImageDescription = wp_color_management_surface_feedback_v1_get_preferred( m_pWPColorManagedSurfaceFeedback );
        wp_image_description_info_v1 *pImageDescInfo = wp_image_description_v1_get_information( pImageDescription );
        wp_image_description_info_v1_add_listener( pImageDescInfo, &s_ImageDescriptionInfoListener, this );
        wl_display_roundtrip( m_pBackend->GetDisplay() );

        wp_image_description_info_v1_destroy( pImageDescInfo );
        wp_image_description_v1_destroy( pImageDescription );
    }

    void CWaylandPlane::Wayland_WPImageDescriptionInfo_Done( wp_image_description_info_v1 *pImageDescInfo )
    {
        auto *pHDRInfo = &m_pConnector->m_HDRInfo;
        if (m_pBackend->SupportsColorManagement()) {
            pHDRInfo->bExposeHDRSupport   = ( cv_hdr_enabled && m_pConnector->m_uMaxTargetLuminance > m_pConnector->m_uReferenceLuminance );
            pHDRInfo->eOutputEncodingEOTF = pHDRInfo->bExposeHDRSupport ? EOTF_PQ : EOTF_Gamma22;
        }

        xdg_log.infof( "HDR INFO" );
        xdg_log.infof( "  cv_hdr_enabled: %s", cv_hdr_enabled ? "true" : "false" );
        xdg_log.infof( "  uMaxLum: %u, uRefLum: %u", m_pConnector->m_uMaxTargetLuminance, m_pConnector->m_uReferenceLuminance);
        xdg_log.infof( "  bExposeHDRSupport: %s", pHDRInfo->bExposeHDRSupport ? "true" : "false" );
    }
    void CWaylandPlane::Wayland_WPImageDescriptionInfo_ICCFile( wp_image_description_info_v1 *pImageDescInfo, int32_t nICCFd, uint32_t uICCSize )
    {
        if ( nICCFd >= 0 )
            close( nICCFd );
    }
    void CWaylandPlane::Wayland_WPImageDescriptionInfo_Primaries( wp_image_description_info_v1 *pImageDescInfo, int32_t nRedX, int32_t nRedY, int32_t nGreenX, int32_t nGreenY, int32_t nBlueX, int32_t nBlueY, int32_t nWhiteX, int32_t nWhiteY )
    {

    }
    void CWaylandPlane::Wayland_WPImageDescriptionInfo_PrimariesNamed( wp_image_description_info_v1 *pImageDescInfo, uint32_t uPrimaries )
    {

    }
    void CWaylandPlane::Wayland_WPImageDescriptionInfo_TFPower( wp_image_description_info_v1 *pImageDescInfo, uint32_t uExp)
    {

    }
    void CWaylandPlane::Wayland_WPImageDescriptionInfo_TFNamed( wp_image_description_info_v1 *pImageDescInfo, uint32_t uTF)
    {
    }
    void CWaylandPlane::Wayland_WPImageDescriptionInfo_Luminances( wp_image_description_info_v1 *pImageDescInfo, uint32_t uMinLum, uint32_t uMaxLum, uint32_t uRefLum )
    {
        m_pConnector->m_uReferenceLuminance = uRefLum;
    }
    void CWaylandPlane::Wayland_WPImageDescriptionInfo_TargetPrimaries( wp_image_description_info_v1 *pImageDescInfo, int32_t nRedX, int32_t nRedY, int32_t nGreenX, int32_t nGreenY, int32_t nBlueX, int32_t nBlueY, int32_t nWhiteX, int32_t nWhiteY )
    {
        auto *pDisplayColorimetry = &m_pConnector->m_DisplayColorimetry;
        pDisplayColorimetry->primaries.r = glm::vec2{ nRedX / 1000000.0f, nRedY / 1000000.0f };
        pDisplayColorimetry->primaries.g = glm::vec2{ nGreenX / 1000000.0f, nGreenY / 1000000.0f };
        pDisplayColorimetry->primaries.b = glm::vec2{ nBlueX / 1000000.0f, nBlueY / 1000000.0f };
        pDisplayColorimetry->white = glm::vec2{ nWhiteX / 1000000.0f, nWhiteY / 1000000.0f };
    }
    void CWaylandPlane::Wayland_WPImageDescriptionInfo_TargetLuminance( wp_image_description_info_v1 *pImageDescInfo, uint32_t uMinLum, uint32_t uMaxLum )
    {
        m_pConnector->m_uMaxTargetLuminance = uMaxLum;
    }
    void CWaylandPlane::Wayland_WPImageDescriptionInfo_Target_MaxCLL( wp_image_description_info_v1 *pImageDescInfo, uint32_t uMaxCLL )
    {
        auto *pHDRInfo = &m_pConnector->m_HDRInfo;
        pHDRInfo->uMaxContentLightLevel = uMaxCLL;
        xdg_log.infof( "uMaxContentLightLevel: %u", uMaxCLL );
    }
    void CWaylandPlane::Wayland_WPImageDescriptionInfo_Target_MaxFALL( wp_image_description_info_v1 *pImageDescInfo, uint32_t uMaxFALL )
    {
        auto *pHDRInfo = &m_pConnector->m_HDRInfo;
        pHDRInfo->uMaxFrameAverageLuminance = uMaxFALL;
    }

    //

    void CWaylandPlane::Wayland_FractionalScale_PreferredScale( wp_fractional_scale_v1 *pFractionalScale, uint32_t uScale )
    {
        bool bDirty = false;

        static uint32_t s_uGlobalFractionalScale = 120;
        if ( s_uGlobalFractionalScale != uScale )
        {
            if ( m_bHasRecievedScale )
                ags_remote::ScaleWindowSize( g_nOutputWidth, g_nOutputHeight, uScale, m_uFractionalScale );

            s_uGlobalFractionalScale = uScale;
            bDirty = true;
        }

        if ( m_uFractionalScale != uScale )
        {
            m_uFractionalScale = uScale;
            bDirty = true;
        }

        m_bHasRecievedScale = true;

        if ( bDirty )
            force_repaint();
    }

    ////////////////
    // CWaylandBackend
    ////////////////

    // Not const... weird.
    static libdecor_interface s_LibDecorInterface =
    {
        .error = []( libdecor *pContext, libdecor_error eError, const char *pMessage )
        {
            xdg_log.errorf( "libdecor: %s", pMessage );
        },
    };

    CWaylandBackend::CWaylandBackend()
    {
    }

    bool CWaylandBackend::Init()
    {
        g_nOutputWidth = g_nPreferredOutputWidth;
        g_nOutputHeight = g_nPreferredOutputHeight;
        g_nOutputRefresh = g_nNestedRefresh;

        // TODO: Dedupe the init of this stuff,
        // maybe move it away from globals for multi-display...
        if ( g_nOutputHeight == 0 )
        {
            if ( g_nOutputWidth != 0 )
            {
                fprintf( stderr, "Cannot specify -W without -H\n" );
                return false;
            }
            g_nOutputHeight = 720;
        }
        if ( g_nOutputWidth == 0 )
            g_nOutputWidth = g_nOutputHeight * 16 / 9;
        if ( g_nOutputRefresh == 0 )
            g_nOutputRefresh = ConvertHztomHz( 60 );

        if ( !( m_pDisplay = wl_display_connect( nullptr ) ) )
        {
            xdg_log.errorf( "Couldn't connect to Wayland display." );
            return false;
        }

        wl_registry *pRegistry;
        if ( !( pRegistry = wl_display_get_registry( m_pDisplay ) ) )
        {
            xdg_log.errorf( "Couldn't create Wayland registry." );
            return false;
        }

        wl_registry_add_listener( pRegistry, &s_RegistryListener, this );
        wl_display_roundtrip( m_pDisplay );

        if ( !m_pCompositor || !m_pSubcompositor || !m_pXdgWmBase || !m_pLinuxDmabuf || !m_pViewporter || !m_pPresentation || !m_pRelativePointerManager || !m_pPointerConstraints || !m_pShm )
        {
            xdg_log.errorf( "Couldn't create Wayland objects." );
            return false;
        }

		m_pEmptyRegion = wl_compositor_create_region( m_pCompositor );
		m_pFullRegion = wl_compositor_create_region( m_pCompositor );
		wl_region_add( m_pFullRegion, 0, 0, INT32_MAX, INT32_MAX );

        // Grab stuff from any extra bindings/listeners we set up, eg. format/modifiers.
        wl_display_roundtrip( m_pDisplay );

        wl_registry_destroy( pRegistry );
        pRegistry = nullptr;

        if ( m_pWPColorManager )
        {
            m_WPColorManagerFeatures.bSupportsGamescopeColorManagement = [this]() -> bool
            {
                // Features
                if ( !Algorithm::Contains( m_WPColorManagerFeatures.eFeatures, WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC ) )
                    return false;
                if ( !Algorithm::Contains( m_WPColorManagerFeatures.eFeatures, WP_COLOR_MANAGER_V1_FEATURE_SET_PRIMARIES ) )
                    return false;
                if ( !Algorithm::Contains( m_WPColorManagerFeatures.eFeatures, WP_COLOR_MANAGER_V1_FEATURE_SET_MASTERING_DISPLAY_PRIMARIES ) )
                    return false;
                if ( !Algorithm::Contains( m_WPColorManagerFeatures.eFeatures, WP_COLOR_MANAGER_V1_FEATURE_EXTENDED_TARGET_VOLUME ) )
                    return false;
                if ( !Algorithm::Contains( m_WPColorManagerFeatures.eFeatures, WP_COLOR_MANAGER_V1_FEATURE_SET_LUMINANCES ) )
                    return false;
                if ( !Algorithm::Contains( m_WPColorManagerFeatures.eFeatures, WP_COLOR_MANAGER_V1_FEATURE_WINDOWS_SCRGB ) )
                    return false;

                // Transfer Functions
                if ( !Algorithm::Contains( m_WPColorManagerFeatures.eTransferFunctions, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ ) )
                    return false;

                // Primaries
                if ( !Algorithm::Contains( m_WPColorManagerFeatures.ePrimaries, WP_COLOR_MANAGER_V1_PRIMARIES_SRGB ) )
                    return false;
                if ( !Algorithm::Contains( m_WPColorManagerFeatures.ePrimaries, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020 ) )
                    return false;

                return true;
            }();

            if ( m_WPColorManagerFeatures.bSupportsGamescopeColorManagement )
            {
                // HDR10.
                {
                    wp_image_description_creator_params_v1 *pParams = wp_color_manager_v1_create_parametric_creator( m_pWPColorManager );
                    wp_image_description_creator_params_v1_set_primaries_named( pParams, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020 );
                    wp_image_description_creator_params_v1_set_tf_named( pParams, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ );
                    m_pWPImageDescriptions[ GAMESCOPE_APP_TEXTURE_COLORSPACE_HDR10_PQ ] = wp_image_description_creator_params_v1_create( pParams );
                }

                // scRGB
                {
                    m_pWPImageDescriptions[ GAMESCOPE_APP_TEXTURE_COLORSPACE_SCRGB ] = wp_color_manager_v1_create_windows_scrgb( m_pWPColorManager );
                }
            }
        }

        m_pLibDecor = libdecor_new( m_pDisplay, &s_LibDecorInterface );
        if ( !m_pLibDecor )
        {
            xdg_log.errorf( "Failed to init libdecor." );
            return false;
        }

        // Calls DecidePresentation once the device's DRM nodes are known.
        if ( !vulkan_init( vulkan_get_instance(), VK_NULL_HANDLE ) )
        {
            return false;
        }

        if ( !wlsession_init() )
        {
            xdg_log.errorf( "Failed to initialize Wayland session" );
            return false;
        }

        if ( !m_InputThread.Init( this ) )
        {
            xdg_log.errorf( "Failed to initialize input thread" );
            return false;
        }

        xdg_log.infof( "Initted Wayland backend" );

        return true;
    }

    void CWaylandBackend::DecidePresentation()
    {
        const std::vector<dev_t> vulkanDevices = vulkan_dev_ids();
        const ags_dmabuf::Decision decision = ags_dmabuf::decide( getenv( "AGS_STREAMSCOPE_CROSS_GPU" ), m_DmabufFeedback.mainDevice, vulkanDevices );
        m_bCrossGpu = decision.bCrossGpu;
        auto devName = []( std::optional<dev_t> oDev ) { return oDev ? std::to_string( major( *oDev ) ) + ":" + std::to_string( minor( *oDev ) ) : std::string( "none" ); };
        xdg_log.infof( "Presentation: %s, because %s (host main device %s, Vulkan device %s, linux-dmabuf v%u)",
            m_bCrossGpu ? "cross-GPU (linear images in host memory)" : "same GPU (planes as before)",
            decision.pszReason,
            devName( m_DmabufFeedback.mainDevice ).c_str(),
            devName( vulkanDevices.empty() ? std::nullopt : std::optional<dev_t>( vulkanDevices.back() ) ).c_str(),
            wl_proxy_get_version( (wl_proxy *)m_pLinuxDmabuf ) );
        if ( m_bCrossGpu && !MainDeviceTakesLinearOutput() )
            xdg_log.warnf( "The host compositor's main device lists no LINEAR 8-bit format; presenting LINEAR anyway" );
        if ( m_bCrossGpu )
        {
            const ags_cross_gpu::Switches &sw = ags_cross_gpu::switches();
            xdg_log.infof( "Cross-GPU switches: copy %s, queue %s, composite %s, sync %s, stats %s",
                sw.bCopy ? "on" : "off", sw.bTransferQueue ? "transfer" : "general",
                sw.eComposite == ags_cross_gpu::CompositeTarget::LinearHost ? "linear" : "device",
                sw.eSync == ags_cross_gpu::Sync::Auto ? "auto" : sw.eSync == ags_cross_gpu::Sync::Thread ? "thread" : "block",
                sw.bStats ? "on" : "off" );
        }
    }

    bool CWaylandBackend::PostInit()
    {
        if ( m_pSinglePixelBufferManager )
        {
            wl_buffer *pBlackBuffer = wp_single_pixel_buffer_manager_v1_create_u32_rgba_buffer( m_pSinglePixelBufferManager, 0, 0, 0, ~0u );
            m_pOwnedBlackFb = new CWaylandFb( this, pBlackBuffer );
            m_BlackFb = m_pOwnedBlackFb.get();
        }
        else
        {
            m_pBlackTexture = vulkan_create_flat_texture( 1, 1, 0, 0, 0, 255 );
            if ( !m_pBlackTexture )
            {
                xdg_log.errorf( "Failed to create dummy black texture." );
                return false;
            }
            IBackendFb *pBlackFb = m_pBlackTexture->GetBackendFb();
            // Across GPUs it is never presented, so it never goes to the host compositor.
            m_BlackFb = pBlackFb ? static_cast<CWaylandFb *>( m_bCrossGpu ? pBlackFb : pBlackFb->EnsureImported() ) : nullptr;
        }

        if ( m_BlackFb == nullptr )
        {
            xdg_log.errorf( "Failed to create 1x1 black buffer." );
            return false;
        }

        m_pDefaultCursorInfo = GetX11HostCursor();
        m_pDefaultCursorSurface = CursorInfoToSurface( m_pDefaultCursorInfo );

        xdg_log.infof( "Post-Initted Wayland backend" );

        return true;
    }

    std::span<const char *const> CWaylandBackend::GetInstanceExtensions() const
    {
        return std::span<const char *const>{};
    }

    std::span<const char *const> CWaylandBackend::GetDeviceExtensions( VkPhysicalDevice pVkPhysicalDevice ) const
    {
        return std::span<const char *const>{};
    }

    VkImageLayout CWaylandBackend::GetPresentLayout() const
    {
        return VK_IMAGE_LAYOUT_GENERAL;
    }

    void CWaylandBackend::GetPreferredOutputFormat( uint32_t *pPrimaryPlaneFormat, uint32_t *pOverlayPlaneFormat ) const
    {
        // Prefer opaque for composition on the Wayland backend.

        // Across GPUs the main device must read the format as LINEAR. If it names no such
        // 8-bit format (or no tranches at all), keep the usual list.
        const bool bMainLinear = m_bCrossGpu && MainDeviceTakesLinearOutput();
        auto SupportsFormat = [this, bMainLinear]( uint32_t uDrmFormat )
        {
            return bMainLinear ? MainDeviceSupportsLinear( uDrmFormat ) : IBackend::SupportsFormat( uDrmFormat );
        };

        uint32_t u8BitFormat = DRM_FORMAT_INVALID;
        if ( SupportsFormat( DRM_FORMAT_XRGB8888 ) )
            u8BitFormat = DRM_FORMAT_XRGB8888;
        else if ( SupportsFormat( DRM_FORMAT_XBGR8888 ) )
            u8BitFormat = DRM_FORMAT_XBGR8888;
        else if ( SupportsFormat( DRM_FORMAT_ARGB8888 ) )
            u8BitFormat = DRM_FORMAT_ARGB8888;
        else if ( SupportsFormat( DRM_FORMAT_ABGR8888 ) )
            u8BitFormat = DRM_FORMAT_ABGR8888;

        uint32_t u10BitFormat = DRM_FORMAT_INVALID;
        if ( SupportsFormat( DRM_FORMAT_XBGR2101010 ) )
            u10BitFormat = DRM_FORMAT_XBGR2101010;
        else if ( SupportsFormat( DRM_FORMAT_XRGB2101010 ) )
            u10BitFormat = DRM_FORMAT_XRGB2101010;
        else if ( SupportsFormat( DRM_FORMAT_ABGR2101010 ) )
            u10BitFormat = DRM_FORMAT_ABGR2101010;
        else if ( SupportsFormat( DRM_FORMAT_ARGB2101010 ) )
            u10BitFormat = DRM_FORMAT_ARGB2101010;

        assert( u8BitFormat != DRM_FORMAT_INVALID );

        *pPrimaryPlaneFormat = u10BitFormat != DRM_FORMAT_INVALID ? u10BitFormat : u8BitFormat;
        *pOverlayPlaneFormat = u8BitFormat;
    }

    bool CWaylandBackend::ValidPhysicalDevice( VkPhysicalDevice pVkPhysicalDevice ) const
    {
        return true;
    }

    void CWaylandBackend::DirtyState( bool bForce, bool bForceModeset )
    {
    }
    bool CWaylandBackend::PollState()
    {
        // A cross-GPU frame whose GPU work finished goes out now, without waiting for the next present.
        if ( m_bCrossGpu )
        {
            if ( CWaylandConnector *pConnector = m_pFocusConnector )
                pConnector->FinishCrossGpuFrame( false );
        }

        wl_display_flush( m_pDisplay );

        if ( wl_display_prepare_read( m_pDisplay ) == 0 )
        {
            int nRet = 0;
            pollfd pollfd =
            {
                .fd     = wl_display_get_fd( m_pDisplay ),
                .events = POLLIN,
            };

            do
            {
                nRet = poll( &pollfd, 1, 0 );
            } while ( nRet < 0 && ( errno == EINTR || errno == EAGAIN ) );

            if ( nRet > 0 )
                wl_display_read_events( m_pDisplay );
            else
                wl_display_cancel_read( m_pDisplay );
        }

        wl_display_dispatch_pending( m_pDisplay );

        return false;
    }

    std::shared_ptr<BackendBlob> CWaylandBackend::CreateBackendBlob( const std::type_info &type, std::span<const uint8_t> data )
    {
        return std::make_shared<BackendBlob>( data );
    }

    OwningRc<IBackendFb> CWaylandBackend::ImportDmabufToBackend( wlr_dmabuf_attributes *pDmaBuf )
    {
        // Across GPUs only what we present reaches the host compositor, and only then.
        if ( m_bCrossGpu )
            return new CWaylandFb{ this, *pDmaBuf };

        wl_buffer *pImportedBuffer = CreateHostBuffer( pDmaBuf );
        if ( !pImportedBuffer )
            return nullptr;

        return new CWaylandFb{ this, pImportedBuffer };
    }

    wl_buffer *CWaylandBackend::CreateHostBuffer( wlr_dmabuf_attributes *pDmaBuf )
    {
        zwp_linux_buffer_params_v1 *pBufferParams = zwp_linux_dmabuf_v1_create_params( m_pLinuxDmabuf );
        if ( !pBufferParams )
        {
            xdg_log.errorf( "Failed to create imported dmabuf params" );
            return nullptr;
        }

        for ( int i = 0; i < pDmaBuf->n_planes; i++ )
        {
            zwp_linux_buffer_params_v1_add(
                pBufferParams,
                pDmaBuf->fd[i],
                i,
                pDmaBuf->offset[i],
                pDmaBuf->stride[i],
                pDmaBuf->modifier >> 32,
                pDmaBuf->modifier & 0xffffffff);
        }

        wl_buffer *pImportedBuffer = zwp_linux_buffer_params_v1_create_immed(
            pBufferParams,
            pDmaBuf->width,
            pDmaBuf->height,
            pDmaBuf->format,
            0u );

        if ( !pImportedBuffer )
        {
            xdg_log.errorf( "Failed to import dmabuf" );
            zwp_linux_buffer_params_v1_destroy( pBufferParams );
            return nullptr;
        }

        zwp_linux_buffer_params_v1_destroy( pBufferParams );

        return pImportedBuffer;
    }

    bool CWaylandBackend::UsesModifiers() const
    {
        if ( !cv_wayland_use_modifiers )
            return false;

        return m_bCanUseModifiers;
    }
    std::span<const uint64_t> CWaylandBackend::GetSupportedModifiers( uint32_t uDrmFormat ) const
    {
        auto iter = m_FormatModifiers.find( uDrmFormat );
        if ( iter == m_FormatModifiers.end() )
            return std::span<const uint64_t>{};

        return std::span<const uint64_t>{ iter->second.begin(), iter->second.end() };
    }

    IBackendConnector *CWaylandBackend::GetCurrentConnector()
    {
        return m_pFocusConnector;
    }
    IBackendConnector *CWaylandBackend::GetConnector( GamescopeScreenType eScreenType )
    {
        if ( eScreenType == GAMESCOPE_SCREEN_TYPE_INTERNAL )
            return GetCurrentConnector();

        return nullptr;
    }

    bool CWaylandBackend::SupportsPlaneHardwareCursor() const
    {
        // We use the nested hints cursor stuff.
        // Not our own plane.
        return false;
    }

    bool CWaylandBackend::SupportsTearing() const
    {
        return false;
    }
    bool CWaylandBackend::UsesVulkanSwapchain() const
    {
        return false;
    }

    bool CWaylandBackend::IsSessionBased() const
    {
        return false;
    }

    bool CWaylandBackend::SupportsExplicitSync() const
    {
        return true;
    }

    bool CWaylandBackend::IsPaused() const
    {
        return false;
    }

    bool CWaylandBackend::IsVisible() const
    {
        return true;
    }

    glm::uvec2 CWaylandBackend::CursorSurfaceSize( glm::uvec2 uvecSize ) const
    {
        return uvecSize;
    }

    void CWaylandBackend::HackUpdatePatchedEdid()
    {
        if ( !GetCurrentConnector() )
            return;

        // XXX: We should do this a better way that handles per-window and appid stuff
        // down the line
        if ( cv_hdr_enabled && GetCurrentConnector()->GetHDRInfo().bExposeHDRSupport )
        {
            setenv( "DXVK_HDR", "1", true );
        }
        else
        {
            setenv( "DXVK_HDR", "0", true );
        }

        WritePatchedEdid( GetCurrentConnector()->GetRawEDID(), GetCurrentConnector()->GetHDRInfo(), false );
    }

    bool CWaylandBackend::UsesVirtualConnectors()
    {
        return true;
    }
    std::shared_ptr<IBackendConnector> CWaylandBackend::CreateVirtualConnector( uint64_t ulVirtualConnectorKey )
    {
        std::shared_ptr<CWaylandConnector> pConnector = std::make_shared<CWaylandConnector>( this, ulVirtualConnectorKey );
        m_pFocusConnector = pConnector.get();

        if ( !pConnector->Init() )
        {
            return nullptr;
        }

        return pConnector;
    }

    ///////////////////
    // INestedHints
    ///////////////////

    void CWaylandBackend::OnBackendBlobDestroyed( BackendBlob *pBlob )
    {
        // Do nothing.
    }

    wl_surface *CWaylandBackend::CursorInfoToSurface( const std::shared_ptr<INestedHints::CursorInfo> &info )
    {
        if ( !info )
            return nullptr;

        uint32_t uStride = info->uWidth * 4;
        uint32_t uSize = uStride * info->uHeight;

        int32_t nFd = CreateShmBuffer( uSize, info->pPixels.data() );
        if ( nFd < 0 )
            return nullptr;
        defer( close( nFd ) );

        wl_shm_pool *pPool = wl_shm_create_pool( m_pShm, nFd, uSize );
        defer( wl_shm_pool_destroy( pPool ) );

        wl_buffer *pBuffer = wl_shm_pool_create_buffer( pPool, 0, info->uWidth, info->uHeight, uStride, WL_SHM_FORMAT_ARGB8888 );
        defer( wl_buffer_destroy( pBuffer ) );

        wl_surface *pCursorSurface = wl_compositor_create_surface( m_pCompositor );
        wl_surface_attach( pCursorSurface, pBuffer, 0, 0 );
        wl_surface_damage( pCursorSurface, 0, 0, INT32_MAX, INT32_MAX );
        wl_surface_commit( pCursorSurface );

        return pCursorSurface;
    }

    bool CWaylandBackend::SupportsColorManagement() const
    {
        return m_pFrogColorMgmtFactory != nullptr || ( m_pWPColorManager != nullptr && m_WPColorManagerFeatures.bSupportsGamescopeColorManagement );
    }

    void CWaylandBackend::SetCursorImage( std::shared_ptr<INestedHints::CursorInfo> info )
    {
        m_pCursorInfo = info;

        if ( m_pCursorSurface )
        {
            wl_surface_destroy( m_pCursorSurface );
            m_pCursorSurface = nullptr;
        }

        m_pCursorSurface = CursorInfoToSurface( info );

        UpdateCursor();
    }
    void CWaylandBackend::SetRelativeMouseMode( wl_surface *pSurface, bool bRelative )
    {
        if ( !m_pPointer )
            return;

        if ( !!bRelative != !!m_pLockedPointer || ( pSurface != m_pLockedSurface && bRelative ) )
        {
            if ( m_pLockedPointer )
            {
                assert( m_pRelativePointer );

                zwp_locked_pointer_v1_destroy( m_pLockedPointer );
                m_pLockedPointer = nullptr;
                m_bPointerLocked = false;

                zwp_relative_pointer_v1_destroy( m_pRelativePointer );
                m_pRelativePointer = nullptr;

                m_pLockedSurface = nullptr;
            }

			if ( bRelative )
			{
				m_pLockedPointer = zwp_pointer_constraints_v1_lock_pointer( m_pPointerConstraints, pSurface, m_pPointer, nullptr, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT );
				zwp_locked_pointer_v1_add_listener( m_pLockedPointer, &s_LockedPointerListener, this );

				m_pRelativePointer = zwp_relative_pointer_manager_v1_get_relative_pointer( m_pRelativePointerManager, m_pPointer );

				m_pLockedSurface = pSurface;
			}

            m_InputThread.SetRelativePointer( bRelative );

            UpdateCursor();
        }
    }

    void CWaylandBackend::UpdateCursor()
    {
        // Skip if we don't have a pointer or if the pointer isn't over a gamescope plane (libdecor frame)
        if ( !m_pPointer || !m_bMouseEntered )
            return;

        bool bUseHostCursor = !m_bKeyboardEntered;
        bool bShowCursor = !m_bPointerLocked;

        if ( cv_wayland_mouse_warp_without_keyboard_focus )
            bUseHostCursor &= m_bPointerLocked;

        if ( bUseHostCursor && m_pDefaultCursorSurface )
            wl_pointer_set_cursor( m_pPointer, m_uPointerEnterSerial, m_pDefaultCursorSurface, m_pDefaultCursorInfo->uXHotspot, m_pDefaultCursorInfo->uYHotspot );
        else if ( bShowCursor && m_pCursorSurface )
            wl_pointer_set_cursor( m_pPointer, m_uPointerEnterSerial, m_pCursorSurface, m_pCursorInfo->uXHotspot, m_pCursorInfo->uYHotspot );
        else
            wl_pointer_set_cursor( m_pPointer, m_uPointerEnterSerial, nullptr, 0, 0 );
    }

    /////////////////////
    // Wayland Callbacks
    /////////////////////

    void CWaylandBackend::Wayland_Registry_Global( wl_registry *pRegistry, uint32_t uName, const char *pInterface, uint32_t uVersion )
    {
        if ( !strcmp( pInterface, wl_compositor_interface.name ) && uVersion >= 4u )
        {
            m_pCompositor = (wl_compositor *)wl_registry_bind( pRegistry, uName, &wl_compositor_interface, 4u );
        }
        if ( !strcmp( pInterface, wp_single_pixel_buffer_manager_v1_interface.name ) )
        {
            m_pSinglePixelBufferManager = (wp_single_pixel_buffer_manager_v1 *)wl_registry_bind( pRegistry, uName, &wp_single_pixel_buffer_manager_v1_interface, 1u );
        }
        else if ( !strcmp( pInterface, wl_subcompositor_interface.name ) )
        {
            m_pSubcompositor = (wl_subcompositor *)wl_registry_bind( pRegistry, uName, &wl_subcompositor_interface, 1u );
        }
        else if ( !strcmp( pInterface, xdg_wm_base_interface.name ) && uVersion >= 1u )
        {
            static constexpr xdg_wm_base_listener s_Listener =
            {
                .ping = []( void *pData, xdg_wm_base *pXdgWmBase, uint32_t uSerial )
                {
                    xdg_wm_base_pong( pXdgWmBase, uSerial );
                }
            };
            m_pXdgWmBase = (xdg_wm_base *)wl_registry_bind( pRegistry, uName, &xdg_wm_base_interface, 1u );
            xdg_wm_base_add_listener( m_pXdgWmBase, &s_Listener, this );
        }
        else if ( !strcmp( pInterface, zwp_linux_dmabuf_v1_interface.name ) && uVersion >= 3 )
        {
            // Version 4 names the compositor's main device and replaces the modifier events.
            const uint32_t uBindVersion = std::min( uVersion, 4u );
            m_pLinuxDmabuf = (zwp_linux_dmabuf_v1 *)wl_registry_bind( pRegistry, uName, &zwp_linux_dmabuf_v1_interface, uBindVersion );
            static constexpr zwp_linux_dmabuf_v1_listener s_Listener =
            {
                .format   = WAYLAND_NULL(), // Formats are also advertised by the modifier event, ignore them here.
                .modifier = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_Modifier ),
            };
            zwp_linux_dmabuf_v1_add_listener( m_pLinuxDmabuf, &s_Listener, this );
            if ( uBindVersion >= 4 )
            {
                m_pDmabufFeedback = zwp_linux_dmabuf_v1_get_default_feedback( m_pLinuxDmabuf );
                zwp_linux_dmabuf_feedback_v1_add_listener( m_pDmabufFeedback, &s_DmabufFeedbackListener, this );
            }
        }
        else if ( !strcmp( pInterface, wp_viewporter_interface.name ) )
        {
            m_pViewporter = (wp_viewporter *)wl_registry_bind( pRegistry, uName, &wp_viewporter_interface, 1u );
        }
        else if ( !strcmp( pInterface, wl_seat_interface.name ) && uVersion >= 8u )
        {
            m_pSeat = (wl_seat *)wl_registry_bind( pRegistry, uName, &wl_seat_interface, 8u );
            wl_seat_add_listener( m_pSeat, &s_SeatListener, this );
        }
        else if ( !strcmp( pInterface, wp_presentation_interface.name ) )
        {
            m_pPresentation = (wp_presentation *)wl_registry_bind( pRegistry, uName, &wp_presentation_interface, 1u );
        }
        else if ( !strcmp( pInterface, wl_output_interface.name ) )
        {
            wl_output *pOutput  = (wl_output *)wl_registry_bind( pRegistry, uName, &wl_output_interface, 4u );
            wl_output_add_listener( pOutput , &s_OutputListener, this );
            m_pOutputs.emplace( std::make_pair<struct wl_output *, WaylandOutputInfo>( std::move( pOutput ), WaylandOutputInfo{} ) );
        }
        else if ( !strcmp( pInterface, kde_output_order_v1_interface.name ) )
        {
            m_pOutputOrder = (kde_output_order_v1 *)wl_registry_bind( pRegistry, uName, &kde_output_order_v1_interface, 1u );
            kde_output_order_v1_add_listener( m_pOutputOrder, &s_OutputOrderListener, this );
        }
        else if ( !strcmp( pInterface, frog_color_management_factory_v1_interface.name ) )
        {
            m_pFrogColorMgmtFactory = (frog_color_management_factory_v1 *)wl_registry_bind( pRegistry, uName, &frog_color_management_factory_v1_interface, 1u );
        }
        else if ( !strcmp( pInterface, wp_color_manager_v1_interface.name ) )
        {
            m_pWPColorManager = (wp_color_manager_v1 *)wl_registry_bind( pRegistry, uName, &wp_color_manager_v1_interface, 1u );
            wp_color_manager_v1_add_listener( m_pWPColorManager, &s_WPColorManagerListener, this );
        }
        else if ( !strcmp( pInterface, zwp_pointer_constraints_v1_interface.name ) )
        {
            m_pPointerConstraints = (zwp_pointer_constraints_v1 *)wl_registry_bind( pRegistry, uName, &zwp_pointer_constraints_v1_interface, 1u );
        }
        else if ( !strcmp( pInterface, zwp_relative_pointer_manager_v1_interface.name ) )
        {
            m_pRelativePointerManager = (zwp_relative_pointer_manager_v1 *)wl_registry_bind( pRegistry, uName, &zwp_relative_pointer_manager_v1_interface, 1u );
        }
        else if ( !strcmp( pInterface, wp_fractional_scale_manager_v1_interface.name ) )
        {
            m_pFractionalScaleManager = (wp_fractional_scale_manager_v1 *)wl_registry_bind( pRegistry, uName, &wp_fractional_scale_manager_v1_interface, 1u );
        }
        else if ( !strcmp( pInterface, wl_shm_interface.name ) )
        {
            m_pShm = (wl_shm *)wl_registry_bind( pRegistry, uName, &wl_shm_interface, 1u );
        }
        else if ( !strcmp( pInterface, xdg_toplevel_icon_manager_v1_interface.name ) )
        {
            m_pToplevelIconManager = (xdg_toplevel_icon_manager_v1 *)wl_registry_bind( pRegistry, uName, &xdg_toplevel_icon_manager_v1_interface, 1u );
        }
        else if ( !strcmp( pInterface, wl_data_device_manager_interface.name ) )
        {
            m_pDataDeviceManager = (wl_data_device_manager *)wl_registry_bind( pRegistry, uName, &wl_data_device_manager_interface, 3u );
        }
        else if ( !strcmp( pInterface, zwp_primary_selection_device_manager_v1_interface.name ) )
        {
            m_pPrimarySelectionDeviceManager = (zwp_primary_selection_device_manager_v1 *)wl_registry_bind( pRegistry, uName, &zwp_primary_selection_device_manager_v1_interface, 1u );
        }
        else if ( !strcmp( pInterface, wp_linux_drm_syncobj_manager_v1_interface.name ) )
        {
            // Explicit sync for the cross-GPU images only; bound here because the registry goes before the mode is known.
            m_pSyncobjManager = (wp_linux_drm_syncobj_manager_v1 *)wl_registry_bind( pRegistry, uName, &wp_linux_drm_syncobj_manager_v1_interface, 1u );
        }
    }

    const zwp_linux_dmabuf_feedback_v1_listener CWaylandBackend::s_DmabufFeedbackListener =
    {
        .done                  = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_DmabufFeedback_Done ),
        .format_table          = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_DmabufFeedback_FormatTable ),
        .main_device           = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_DmabufFeedback_MainDevice ),
        .tranche_done          = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_DmabufFeedback_TrancheDone ),
        .tranche_target_device = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_DmabufFeedback_TrancheTargetDevice ),
        .tranche_formats       = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_DmabufFeedback_TrancheFormats ),
        .tranche_flags         = WAYLAND_USERDATA_TO_THIS( CWaylandBackend, Wayland_DmabufFeedback_TrancheFlags ),
    };

    void CWaylandBackend::Wayland_DmabufFeedback_Done( zwp_linux_dmabuf_feedback_v1 *pFeedback )
    {
        m_DmabufFeedback.done();
        // The mode is chosen once at start and the maps are read from other threads, so take
        // the first batch only. shortcut: a GPU hotplug later is not followed; restart for it.
        zwp_linux_dmabuf_feedback_v1_destroy( m_pDmabufFeedback );
        m_pDmabufFeedback = nullptr;
        // The same set the version 3 modifier events gave.
        m_FormatModifiers = m_DmabufFeedback.all;
        m_bCanUseModifiers = false;
        for ( const auto &[ uFormat, modifiers ] : m_FormatModifiers )
        {
            if ( !modifiers.empty() && ( modifiers.size() > 1 || modifiers[0] != DRM_FORMAT_MOD_INVALID ) )
                m_bCanUseModifiers = true;
        }
    }

    void CWaylandBackend::Wayland_DmabufFeedback_FormatTable( zwp_linux_dmabuf_feedback_v1 *pFeedback, int32_t nFd, uint32_t uSize )
    {
        void *pTable = mmap( nullptr, uSize, PROT_READ, MAP_PRIVATE, nFd, 0 );
        close( nFd );
        if ( pTable == MAP_FAILED )
        {
            xdg_log.errorf_errno( "Failed to map the linux-dmabuf format table" );
            m_DmabufFeedback.table.clear();
            return;
        }
        m_DmabufFeedback.table = ags_dmabuf::parse_table( pTable, uSize );
        munmap( pTable, uSize );
    }

    void CWaylandBackend::Wayland_DmabufFeedback_MainDevice( zwp_linux_dmabuf_feedback_v1 *pFeedback, wl_array *pDevice )
    {
        m_DmabufFeedback.mainDevice = ags_dmabuf::read_dev( pDevice->data, pDevice->size );
    }

    void CWaylandBackend::Wayland_DmabufFeedback_TrancheDone( zwp_linux_dmabuf_feedback_v1 *pFeedback )
    {
        m_DmabufFeedback.tranche_done();
    }

    void CWaylandBackend::Wayland_DmabufFeedback_TrancheTargetDevice( zwp_linux_dmabuf_feedback_v1 *pFeedback, wl_array *pDevice )
    {
        m_DmabufFeedback.trancheDevice = ags_dmabuf::read_dev( pDevice->data, pDevice->size );
    }

    void CWaylandBackend::Wayland_DmabufFeedback_TrancheFormats( zwp_linux_dmabuf_feedback_v1 *pFeedback, wl_array *pIndices )
    {
        const uint16_t *pIndex = static_cast<const uint16_t *>( pIndices->data );
        m_DmabufFeedback.trancheIndices.insert( m_DmabufFeedback.trancheIndices.end(), pIndex, pIndex + pIndices->size / sizeof( uint16_t ) );
    }

    void CWaylandBackend::Wayland_DmabufFeedback_TrancheFlags( zwp_linux_dmabuf_feedback_v1 *pFeedback, uint32_t uFlags )
    {
    }

    bool CWaylandBackend::MainDeviceSupportsLinear( uint32_t uDrmFormat ) const
    {
        auto iter = m_DmabufFeedback.main.find( uDrmFormat );
        return iter != m_DmabufFeedback.main.end() && Algorithm::Contains( iter->second, DRM_FORMAT_MOD_LINEAR );
    }

    uint32_t CWaylandBackend::GetCrossGpuCopyFormat() const
    {
        // Opaque only: a copy must not turn the game's X byte into alpha.
        for ( uint32_t uFormat : { DRM_FORMAT_XRGB8888, DRM_FORMAT_XBGR8888 } )
        {
            if ( m_bCrossGpu && MainDeviceSupportsLinear( uFormat ) )
                return uFormat;
        }
        return DRM_FORMAT_INVALID;
    }

    bool CWaylandBackend::MainDeviceTakesLinearOutput() const
    {
        for ( uint32_t uFormat : { DRM_FORMAT_XRGB8888, DRM_FORMAT_XBGR8888, DRM_FORMAT_ARGB8888, DRM_FORMAT_ABGR8888 } )
        {
            if ( MainDeviceSupportsLinear( uFormat ) )
                return true;
        }
        return false;
    }

    void CWaylandBackend::Wayland_Modifier( zwp_linux_dmabuf_v1 *pDmabuf, uint32_t uFormat, uint32_t uModifierHi, uint32_t uModifierLo )
    {
        uint64_t ulModifier = ( uint64_t( uModifierHi ) << 32 ) | uModifierLo;

#if 0
        const char *pszExtraModifierName = "";
        if ( ulModifier == DRM_FORMAT_MOD_INVALID )
            pszExtraModifierName = " (Invalid)";
        if ( ulModifier == DRM_FORMAT_MOD_LINEAR )
            pszExtraModifierName = " (Invalid)";

        xdg_log.infof( "Modifier: %s (0x%" PRIX32 ") %lx%s", drmGetFormatName( uFormat ), uFormat, ulModifier, pszExtraModifierName );
#endif

        if ( ulModifier != DRM_FORMAT_MOD_INVALID )
            m_bCanUseModifiers = true;

        m_FormatModifiers[uFormat].emplace_back( ulModifier );
    }

    // Output

    void CWaylandBackend::Wayland_Output_Geometry( wl_output *pOutput, int32_t nX, int32_t nY, int32_t nPhysicalWidth, int32_t nPhysicalHeight, int32_t nSubpixel, const char *pMake, const char *pModel, int32_t nTransform )
    {
    }
    void CWaylandBackend::Wayland_Output_Mode( wl_output *pOutput, uint32_t uFlags, int32_t nWidth, int32_t nHeight, int32_t nRefresh )
    {
        m_pOutputs[ pOutput ].nRefresh = nRefresh;
        if ( uFlags & WL_OUTPUT_MODE_CURRENT )
        {
            m_pOutputs[ pOutput ].nWidth = nWidth;
            m_pOutputs[ pOutput ].nHeight = nHeight;
        }
    }
    void CWaylandBackend::Wayland_Output_Done( wl_output *pOutput )
    {
    }
    void CWaylandBackend::Wayland_Output_Scale( wl_output *pOutput, int32_t nFactor )
    {
        m_pOutputs[ pOutput ].nScale = nFactor;
    }
    void CWaylandBackend::Wayland_Output_Name( wl_output *pOutput, const char *pName )
    {
        m_pOutputs[ pOutput ].sName = pName;
    }
    void CWaylandBackend::Wayland_OutputOrder_Output( kde_output_order_v1 *pOrder, const char *pName )
    {
        m_PendingOutputOrder.emplace_back( pName );
    }
    void CWaylandBackend::Wayland_OutputOrder_Done( kde_output_order_v1 *pOrder )
    {
        m_OutputOrder = std::move( m_PendingOutputOrder );
        m_PendingOutputOrder.clear();
    }
    void CWaylandBackend::Wayland_Output_Description( wl_output *pOutput, const char *pDescription )
    {
    }

    // Seat

    void CWaylandBackend::Wayland_Seat_Capabilities( wl_seat *pSeat, uint32_t uCapabilities )
    {
        if ( !!( uCapabilities & WL_SEAT_CAPABILITY_POINTER ) != !!m_pPointer )
        {
            if ( m_pPointer )
            {
                wl_pointer_release( m_pPointer );
                m_pPointer = nullptr;
            }
            else
            {
                m_pPointer = wl_seat_get_pointer( m_pSeat );
                wl_pointer_add_listener( m_pPointer, &s_PointerListener, this );
            }
        }

        if ( !!( uCapabilities & WL_SEAT_CAPABILITY_KEYBOARD ) != !!m_pKeyboard )
        {
            if ( m_pKeyboard )
            {
                wl_keyboard_release( m_pKeyboard );
                m_pKeyboard = nullptr;

                m_bKeyboardEntered = false;
                UpdateCursor();
            }
            else
            {
                m_pKeyboard = wl_seat_get_keyboard( m_pSeat );
                wl_keyboard_add_listener( m_pKeyboard, &s_KeyboardListener, this );
            }
        }
    }

    // Pointer

    void CWaylandBackend::Wayland_Pointer_Enter( wl_pointer *pPointer, uint32_t uSerial, wl_surface *pSurface, wl_fixed_t fSurfaceX, wl_fixed_t fSurfaceY )
    {
		if ( !IsGamescopeToplevel( pSurface ) )
			return;

        m_uPointerEnterSerial = uSerial;
        m_bMouseEntered = true;

        UpdateCursor();
    }
    void CWaylandBackend::Wayland_Pointer_Leave( wl_pointer *pPointer, uint32_t uSerial, wl_surface *pSurface )
    {
		if ( !IsGamescopeToplevel( pSurface ) )
			return;

        m_bMouseEntered = false;
    }

    // Keyboard

    void CWaylandBackend::Wayland_Keyboard_Enter( wl_keyboard *pKeyboard, uint32_t uSerial, wl_surface *pSurface, wl_array *pKeys )
    {
		if ( !IsGamescopeToplevel( pSurface ) )
			return;

        m_uKeyboardEnterSerial = uSerial;
        m_bKeyboardEntered = true;

        UpdateCursor();
    }
    void CWaylandBackend::Wayland_Keyboard_Leave( wl_keyboard *pKeyboard, uint32_t uSerial, wl_surface *pSurface )
    {
		if ( !IsGamescopeToplevel( pSurface ) )
			return;

        m_bKeyboardEntered = false;

        UpdateCursor();
    }

	void CWaylandBackend::Wayland_LockedPointer_Locked( zwp_locked_pointer_v1 *pLockedPointer )
	{
		m_bPointerLocked = true;
		UpdateCursor();
	}
	void CWaylandBackend::Wayland_LockedPointer_Unlocked( zwp_locked_pointer_v1 *pLockedPointer )
	{
		m_bPointerLocked = false;
		UpdateCursor();
	}

    // WP Color Manager

    void CWaylandBackend::Wayland_WPColorManager_SupportedIntent( wp_color_manager_v1 *pWPColorManager, uint32_t uRenderIntent )
    {
        m_WPColorManagerFeatures.eRenderIntents.push_back( static_cast<wp_color_manager_v1_render_intent>( uRenderIntent ) );
    }
    void CWaylandBackend::Wayland_WPColorManager_SupportedFeature( wp_color_manager_v1 *pWPColorManager, uint32_t uFeature )
    {
        m_WPColorManagerFeatures.eFeatures.push_back( static_cast<wp_color_manager_v1_feature>( uFeature ) );
    }
    void CWaylandBackend::Wayland_WPColorManager_SupportedTFNamed( wp_color_manager_v1 *pWPColorManager, uint32_t uTF )
    {
        m_WPColorManagerFeatures.eTransferFunctions.push_back( static_cast<wp_color_manager_v1_transfer_function>( uTF ) );
    }
    void CWaylandBackend::Wayland_WPColorManager_SupportedPrimariesNamed( wp_color_manager_v1 *pWPColorManager, uint32_t uPrimaries )
    {
        m_WPColorManagerFeatures.ePrimaries.push_back( static_cast<wp_color_manager_v1_primaries>( uPrimaries ) );
    }
    void CWaylandBackend::Wayland_WPColorManager_ColorManagerDone( wp_color_manager_v1 *pWPColorManager )
    {

    }

    // Data Source

    void CWaylandBackend::Wayland_DataSource_Send( struct wl_data_source *pSource, const char *pMime, int nFd )
    {
        ssize_t len = m_pClipboard->length();
        if ( write( nFd, m_pClipboard->c_str(), len ) != len )
            xdg_log.infof( "Failed to write all %zd bytes to clipboard", len );
        close( nFd );
    }
    void CWaylandBackend::Wayland_DataSource_Cancelled( struct wl_data_source *pSource )
    {
        wl_data_source_destroy( pSource );
    }

    // Primary Selection Source

    void CWaylandBackend::Wayland_PrimarySelectionSource_Send( struct zwp_primary_selection_source_v1 *pSource, const char *pMime, int nFd )
    {
	ssize_t len = m_pPrimarySelection->length();
        if ( write( nFd, m_pPrimarySelection->c_str(), len ) != len )
	    xdg_log.infof( "Failed to write all %zd bytes to clipboard", len );
        close( nFd );
    }
    void CWaylandBackend::Wayland_PrimarySelectionSource_Cancelled( struct zwp_primary_selection_source_v1 *pSource)
    {
        zwp_primary_selection_source_v1_destroy( pSource );
    }

    ///////////////////////
    // CWaylandInputThread
    ///////////////////////

    CWaylandInputThread::CWaylandInputThread()
        : m_Thread{ [this](){ this->ThreadFunc(); } }
    {
    }

    CWaylandInputThread::~CWaylandInputThread()
    {
        m_bInitted = true;
        m_bInitted.notify_all();

        m_Waiter.Shutdown();
        m_Thread.join();
    }

    bool CWaylandInputThread::Init( CWaylandBackend *pBackend )
    {
        m_pBackend = pBackend;

        if ( !( m_pXkbContext = xkb_context_new( XKB_CONTEXT_NO_FLAGS ) ) )
        {
            xdg_log.errorf( "Couldn't create xkb context." );
            return false;
        }

        if ( !( m_pQueue = wl_display_create_queue( m_pBackend->GetDisplay() ) ) )
        {
            xdg_log.errorf( "Couldn't create input thread queue." );
            return false;
        }

        if ( !( m_pDisplayWrapper = QueueLaunder( m_pBackend->GetDisplay() ) ) )
        {
            xdg_log.errorf( "Couldn't create display proxy for input thread" );
            return false;
        }

        wl_registry *pRegistry;
        if ( !( pRegistry = wl_display_get_registry( m_pDisplayWrapper.get() ) ) )
        {
            xdg_log.errorf( "Couldn't create registry for input thread" );
            return false;
        }
        wl_registry_add_listener( pRegistry, &s_RegistryListener, this );

        wl_display_roundtrip_queue( pBackend->GetDisplay(), m_pQueue );
        wl_display_roundtrip_queue( pBackend->GetDisplay(), m_pQueue );

        wl_registry_destroy( pRegistry );
        pRegistry = nullptr;

        if ( !m_pSeat || !m_pRelativePointerManager )
        {
            xdg_log.errorf( "Couldn't create Wayland input objects." );
            return false;
        }

        m_bInitted = true;
        m_bInitted.notify_all();
        return true;
    }

    // The display connection is dead by the time we get here, so say why before we take the process with us.
    static void LogDisplayError( const char *pszWhat, wl_display *pDisplay )
    {
        int nError = wl_display_get_error( pDisplay );

        if ( nError == EPROTO )
        {
            const wl_interface *pInterface = nullptr;
            uint32_t uId = 0;
            uint32_t uCode = wl_display_get_protocol_error( pDisplay, &pInterface, &uId );

            xdg_log.errorf( "%s: protocol error %u on %s@%u", pszWhat, uCode, pInterface ? pInterface->name : "<unknown>", uId );
        }
        else
        {
            xdg_log.errorf( "%s: %s", pszWhat, strerror( nError ) );
        }
    }

    void CWaylandInputThread::ThreadFunc()
    {
        m_bInitted.wait( false );

        if ( !m_Waiter.IsRunning() )
            return;

        int nFD = wl_display_get_fd( m_pBackend->GetDisplay() );
        if ( nFD < 0 )
        {
            xdg_log.errorf( "Couldn't get Wayland display fd for input thread." );
            abort();
        }

        CFunctionWaitable waitable( nFD );
        m_Waiter.AddWaitable( &waitable );

        int nRet = 0;
        while ( m_Waiter.IsRunning() )
        {
            if ( ( nRet = wl_display_dispatch_queue_pending( m_pBackend->GetDisplay(), m_pQueue ) ) < 0 )
            {
                LogDisplayError( "Failed to dispatch input thread queue", m_pBackend->GetDisplay() );
                abort();
            }

            if ( ( nRet = wl_display_prepare_read_queue( m_pBackend->GetDisplay(), m_pQueue ) ) < 0 )
            {
                if ( errno == EAGAIN || errno == EINTR )
                    continue;

                LogDisplayError( "Failed to prepare read of input thread queue", m_pBackend->GetDisplay() );
                abort();
            }

            if ( ( nRet = m_Waiter.PollEvents() ) <= 0 )
            {
                wl_display_cancel_read( m_pBackend->GetDisplay() );
                if ( nRet < 0 )
                {
                    xdg_log.errorf_errno( "Input thread poll failed" );
                    abort();
                }

                assert( nRet == 0 );
                continue;
            }

            if ( ( nRet = wl_display_read_events( m_pBackend->GetDisplay() ) ) < 0 )
            {
                LogDisplayError( "Failed to read events on input thread", m_pBackend->GetDisplay() );
                abort();
            }

            // Reading also queues releases and presentation feedback for steamcompmgr.
            nudge_steamcompmgr();
        }
    }

    template <typename T>
    std::shared_ptr<T> CWaylandInputThread::QueueLaunder( T* pObject )
    {
        if ( !pObject )
            return nullptr;

        T *pObjectWrapper = (T*)wl_proxy_create_wrapper( (void *)pObject );
        if ( !pObjectWrapper )
            return nullptr;
        wl_proxy_set_queue( (wl_proxy *)pObjectWrapper, m_pQueue );

        return std::shared_ptr<T>{ pObjectWrapper, []( T *pThing ){ wl_proxy_wrapper_destroy( (void *)pThing ); } };
    }

    void CWaylandInputThread::SetRelativePointer( bool bRelative )
    {
        if ( bRelative == !!m_pRelativePointer.load() )
            return;
        // This constructors/destructors the display's mutex, so should be safe to do across threads.
        if ( !bRelative )
        {
            m_pRelativePointer = nullptr;
        }
        else
        {
            zwp_relative_pointer_v1 *pRelativePointer = zwp_relative_pointer_manager_v1_get_relative_pointer( m_pRelativePointerManager, m_pPointer );
            m_pRelativePointer = std::shared_ptr<zwp_relative_pointer_v1>{ pRelativePointer, []( zwp_relative_pointer_v1 *pObject ){ zwp_relative_pointer_v1_destroy( pObject ); } };
            zwp_relative_pointer_v1_add_listener( pRelativePointer, &s_RelativePointerListener, this );
        }
    }

    static bool IsHotkey( uint32_t uKey )
    {
        switch ( uKey )
        {
            case KEY_F:
            case KEY_N:
            case KEY_B:
            case KEY_U:
            case KEY_Y:
            case KEY_I:
            case KEY_O:
            case KEY_S:
                return true;
            default:
                return false;
        }
    }

    void CWaylandInputThread::HandleKey( uint32_t uKey, bool bPressed )
    {
        if ( bPressed )
        {
            m_uScancodesHeld.insert( uKey );

            if ( ( m_uKeyModifiers & m_uModMask[ GAMESCOPE_WAYLAND_MOD_META ] ) && IsHotkey( uKey ) )
            {
                m_uScancodesConsumed.insert( uKey );
                return;
            }
        }
        else
        {
            m_uScancodesHeld.erase( uKey );

            if ( m_uScancodesConsumed.erase( uKey ) )
            {
                RunHotkey( uKey );
                return;
            }
        }

        wlserver_lock();
        wlserver_key( uKey, bPressed, ++m_uFakeTimestamp );
        wlserver_unlock();
    }

    void CWaylandInputThread::RunHotkey( uint32_t uKey )
    {
        switch ( uKey )
        {
            case KEY_F:
                static_cast< CWaylandConnector * >( m_pBackend->GetCurrentConnector() )->SetFullscreen( !g_bFullscreen );
                break;

            case KEY_N:
                g_wantedUpscaleFilter = GamescopeUpscaleFilter::PIXEL;
                break;

            case KEY_B:
                g_wantedUpscaleFilter = GamescopeUpscaleFilter::LINEAR;
                break;

            case KEY_U:
                g_wantedUpscaleFilter = ( g_wantedUpscaleFilter == GamescopeUpscaleFilter::FSR ) ?
                    GamescopeUpscaleFilter::LINEAR : GamescopeUpscaleFilter::FSR;
                break;

            case KEY_Y:
                g_wantedUpscaleFilter = ( g_wantedUpscaleFilter == GamescopeUpscaleFilter::NIS ) ?
                    GamescopeUpscaleFilter::LINEAR : GamescopeUpscaleFilter::NIS;
                break;

            case KEY_I:
                g_upscaleFilterSharpness = std::min( 20, g_upscaleFilterSharpness + 1 );
                break;

            case KEY_O:
                g_upscaleFilterSharpness = std::max( 0, g_upscaleFilterSharpness - 1 );
                break;

            case KEY_S:
                gamescope::CScreenshotManager::Get().TakeScreenshot( true );
                break;

            default:
                break;
        }
    }

    void CWaylandInputThread::ReleaseHeldKeys()
    {
        m_uKeyModifiers = 0;

        wlserver_lock();
        for ( uint32_t uKey : m_uScancodesHeld )
        {
            if ( !m_uScancodesConsumed.contains( uKey ) )
                wlserver_key( uKey, false, ++m_uFakeTimestamp );
        }
        wlserver_keyboard_release_modifiers();
        wlserver_unlock();

        m_uScancodesHeld.clear();
        m_uScancodesConsumed.clear();
    }

    // Registry

    void CWaylandInputThread::Wayland_Registry_Global( wl_registry *pRegistry, uint32_t uName, const char *pInterface, uint32_t uVersion )
    {
        if ( !strcmp( pInterface, wl_seat_interface.name ) && uVersion >= 8u )
        {
            m_pSeat = (wl_seat *)wl_registry_bind( pRegistry, uName, &wl_seat_interface, 8u );
            wl_seat_add_listener( m_pSeat, &s_SeatListener, this );
        }
        else if ( !strcmp( pInterface, zwp_relative_pointer_manager_v1_interface.name ) )
        {
            m_pRelativePointerManager = (zwp_relative_pointer_manager_v1 *)wl_registry_bind( pRegistry, uName, &zwp_relative_pointer_manager_v1_interface, 1u );
        }
    }

    // Seat

    void CWaylandInputThread::Wayland_Seat_Capabilities( wl_seat *pSeat, uint32_t uCapabilities )
    {
        if ( !!( uCapabilities & WL_SEAT_CAPABILITY_POINTER ) != !!m_pPointer )
        {
            if ( m_pPointer )
            {
                wl_pointer_release( m_pPointer );
                m_pPointer = nullptr;
            }
            else
            {
                m_pPointer = wl_seat_get_pointer( m_pSeat );
                wl_pointer_add_listener( m_pPointer, &s_PointerListener, this );
            }
        }

        if ( !!( uCapabilities & WL_SEAT_CAPABILITY_KEYBOARD ) != !!m_pKeyboard )
        {
            if ( m_pKeyboard )
            {
                wl_keyboard_release( m_pKeyboard );
                m_pKeyboard = nullptr;

                if ( m_bKeyboardEntered )
                {
                    m_bKeyboardEntered = false;
                    ReleaseHeldKeys();
                }
            }
            else
            {
                m_pKeyboard = wl_seat_get_keyboard( m_pSeat );
                wl_keyboard_add_listener( m_pKeyboard, &s_KeyboardListener, this );
            }
        }

        if ( !!( uCapabilities & WL_SEAT_CAPABILITY_TOUCH ) != !!m_pTouch )
        {
            if ( m_pTouch )
            {
                Wayland_Touch_Cancel( m_pTouch );
                wl_touch_release( m_pTouch );
                m_pTouch = nullptr;
            }
            else
            {
                m_pTouch = wl_seat_get_touch( m_pSeat );
                wl_touch_add_listener( m_pTouch, &s_TouchListener, this );
            }
        }
    }

    void CWaylandInputThread::Wayland_Seat_Name( wl_seat *pSeat, const char *pName )
    {
        xdg_log.infof( "Seat name: %s", pName );
    }

    // Pointer

	void CWaylandInputThread::Wayland_Pointer_Enter( wl_pointer *pPointer, uint32_t uSerial, wl_surface *pSurface, wl_fixed_t fSurfaceX, wl_fixed_t fSurfaceY )
	{
		if ( !IsGamescopeToplevel( pSurface ) )
			return;

		m_pCurrentCursorSurface = pSurface;
		m_bMouseEntered = true;
		m_uPointerEnterSerial = uSerial;

		Wayland_Pointer_Motion( pPointer, 0, fSurfaceX, fSurfaceY );
	}
	void CWaylandInputThread::Wayland_Pointer_Leave( wl_pointer *pPointer, uint32_t uSerial, wl_surface *pSurface )
	{
		if ( !IsGamescopeToplevel( pSurface ) )
			return;

		m_pCurrentCursorSurface = nullptr;
		m_bMouseEntered = false;
	}
	void CWaylandInputThread::Wayland_Pointer_Motion( wl_pointer *pPointer, uint32_t uTime, wl_fixed_t fSurfaceX, wl_fixed_t fSurfaceY )
	{
		// Ignore any pointer events for which the `enter` event surface didn't pass `IsGamescopeToplevel` (libdecor frame)
		if ( !m_bMouseEntered )
			return;

		CWaylandPlane *pPlane = (CWaylandPlane *)wl_surface_get_user_data( m_pCurrentCursorSurface );

		if ( !pPlane )
			return;

        if ( m_pRelativePointer.load() != nullptr )
            return;

        if ( !cv_wayland_mouse_warp_without_keyboard_focus && !m_bKeyboardEntered )
        {
            // Don't do any motion/movement stuff if we don't have kb focus
            m_ofPendingCursorX = fSurfaceX;
            m_ofPendingCursorY = fSurfaceY;
            return;
        }

		auto oState = pPlane->GetCurrentState();
        if ( !oState )
            return;

        uint32_t uScale = oState->uFractionalScale;

        double flX = ( wl_fixed_to_double( fSurfaceX ) * uScale / 120.0 + oState->nDestX ) / g_nOutputWidth;
        double flY = ( wl_fixed_to_double( fSurfaceY ) * uScale / 120.0 + oState->nDestY ) / g_nOutputHeight;

        wlserver_lock();
        wlserver_touchmotion( flX, flY, 0, ++m_uFakeTimestamp );
        wlserver_unlock();
    }
    void CWaylandInputThread::Wayland_Pointer_Button( wl_pointer *pPointer, uint32_t uSerial, uint32_t uTime, uint32_t uButton, uint32_t uState )
    {
        // Ignore any pointer events for which the `enter` event surface didn't pass `IsGamescopeToplevel` (libdecor frame)
        if ( !m_bMouseEntered )
            return;
        // Don't do any motion/movement stuff if we don't have kb focus
        if ( !cv_wayland_mouse_warp_without_keyboard_focus && !m_bKeyboardEntered )
            return;

        wlserver_lock();
        wlserver_mousebutton( uButton, uState == WL_POINTER_BUTTON_STATE_PRESSED, ++m_uFakeTimestamp );
        wlserver_unlock();
    }
    void CWaylandInputThread::Wayland_Pointer_Axis( wl_pointer *pPointer, uint32_t uTime, uint32_t uAxis, wl_fixed_t fValue )
    {
        // Ignore any pointer events for which the `enter` event surface didn't pass `IsGamescopeToplevel` (libdecor frame)
        if ( !m_bMouseEntered )
            return;
    }
    void CWaylandInputThread::Wayland_Pointer_Axis_Source( wl_pointer *pPointer, uint32_t uAxisSource )
    {
        // Ignore any pointer events for which the `enter` event surface didn't pass `IsGamescopeToplevel` (libdecor frame)
        if ( !m_bMouseEntered )
            return;

        m_uAxisSource = uAxisSource;
    }
    void CWaylandInputThread::Wayland_Pointer_Axis_Stop( wl_pointer *pPointer, uint32_t uTime, uint32_t uAxis )
    {
        // Ignore any pointer events for which the `enter` event surface didn't pass `IsGamescopeToplevel` (libdecor frame)
        if ( !m_bMouseEntered )
            return;
    }
    void CWaylandInputThread::Wayland_Pointer_Axis_Discrete( wl_pointer *pPointer, uint32_t uAxis, int32_t nDiscrete )
    {
        // Ignore any pointer events for which the `enter` event surface didn't pass `IsGamescopeToplevel` (libdecor frame)
        if ( !m_bMouseEntered )
            return;
    }
    void CWaylandInputThread::Wayland_Pointer_Axis_Value120( wl_pointer *pPointer, uint32_t uAxis, int32_t nValue120 )
    {
        // Ignore any pointer events for which the `enter` event surface didn't pass `IsGamescopeToplevel` (libdecor frame)
        if ( !m_bMouseEntered )
            return;
        if ( !cv_wayland_mouse_warp_without_keyboard_focus && !m_bKeyboardEntered )
            return;

        assert( uAxis == WL_POINTER_AXIS_VERTICAL_SCROLL || uAxis == WL_POINTER_AXIS_HORIZONTAL_SCROLL );

        // Vertical is first in the wl_pointer_axis enum, flip y,x -> x,y
        m_flScrollAccum[ !uAxis ] += nValue120 / 120.0;
    }
    void CWaylandInputThread::Wayland_Pointer_Frame( wl_pointer *pPointer )
    {
        defer( m_uAxisSource = WL_POINTER_AXIS_SOURCE_WHEEL );
        double flX = m_flScrollAccum[0];
        double flY = m_flScrollAccum[1];
        m_flScrollAccum[0] = 0.0;
        m_flScrollAccum[1] = 0.0;

        if ( !cv_wayland_mouse_warp_without_keyboard_focus && !m_bKeyboardEntered )
            return;

        if ( m_uAxisSource != WL_POINTER_AXIS_SOURCE_WHEEL )
            return;

        if ( flX == 0.0 && flY == 0.0 )
            return;

        wlserver_lock();
        wlserver_mousewheel( flX, flY, ++m_uFakeTimestamp );
        wlserver_unlock();
    }

    // Keyboard

    void CWaylandInputThread::Wayland_Keyboard_Keymap( wl_keyboard *pKeyboard, uint32_t uFormat, int32_t nFd, uint32_t uSize )
    {
        // We are not doing much with the keymap, we pass keycodes thru.
        // Ideally we'd use this to influence our keymap to clients, eg. x server.

        defer( close( nFd ) );
        if ( uFormat != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 )
		return;

        char *pMap = (char *)mmap( nullptr, uSize, PROT_READ, MAP_PRIVATE, nFd, 0 );
        if ( !pMap || pMap == MAP_FAILED )
        {
            xdg_log.errorf( "Failed to map keymap fd." );
            return;
        }
        defer( munmap( pMap, uSize ) );

        xkb_keymap *pKeymap = xkb_keymap_new_from_string( m_pXkbContext, pMap, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS );
        if ( !pKeymap )
        {
            xdg_log.errorf( "Failed to create xkb_keymap" );
            return;
        }

        xkb_keymap_unref( m_pXkbKeymap );
        m_pXkbKeymap = pKeymap;

        for ( uint32_t i = 0; i < GAMESCOPE_WAYLAND_MOD_COUNT; i++ )
            m_uModMask[ i ] = 1u << xkb_keymap_mod_get_index( m_pXkbKeymap, WaylandModifierToXkbModifierName( ( WaylandModifierIndex ) i ) );
    }
    void CWaylandInputThread::Wayland_Keyboard_Enter( wl_keyboard *pKeyboard, uint32_t uSerial, wl_surface *pSurface, wl_array *pKeys )
    {
		if ( !IsGamescopeToplevel( pSurface ) )
			return;

        m_bKeyboardEntered = true;
        if ( !m_uScancodesHeld.empty() )
            ReleaseHeldKeys();

        if ( m_ofPendingCursorX )
        {
            assert( m_ofPendingCursorY.has_value() );

            Wayland_Pointer_Motion( m_pPointer, 0, *m_ofPendingCursorX, *m_ofPendingCursorY );
            m_ofPendingCursorX = std::nullopt;
            m_ofPendingCursorY = std::nullopt;
        }
    }
    void CWaylandInputThread::Wayland_Keyboard_Leave( wl_keyboard *pKeyboard, uint32_t uSerial, wl_surface *pSurface )
    {
		if ( !IsGamescopeToplevel( pSurface ) )
			return;

        m_bKeyboardEntered = false;
        ReleaseHeldKeys();
    }
    void CWaylandInputThread::Wayland_Keyboard_Key( wl_keyboard *pKeyboard, uint32_t uSerial, uint32_t uTime, uint32_t uKey, uint32_t uState )
    {
        if ( !m_bKeyboardEntered )
            return;

        const bool bPressed = uState == WL_KEYBOARD_KEY_STATE_PRESSED;
        if ( m_uScancodesHeld.contains( uKey ) == bPressed )
            return;

        HandleKey( uKey, bPressed );
    }
    void CWaylandInputThread::Wayland_Keyboard_Modifiers( wl_keyboard *pKeyboard, uint32_t uSerial, uint32_t uModsDepressed, uint32_t uModsLatched, uint32_t uModsLocked, uint32_t uGroup )
    {
        m_uKeyModifiers = uModsDepressed | uModsLatched | uModsLocked;

        if ( !m_bKeyboardEntered )
            return;

        wlserver_lock();
        wlserver_keyboard_modifiers( uModsDepressed & 0xff, uModsLatched & 0xff, uModsLocked & 0xff, uGroup );
        wlserver_unlock();
    }
    void CWaylandInputThread::Wayland_Keyboard_RepeatInfo( wl_keyboard *pKeyboard, int32_t nRate, int32_t nDelay )
    {
    }

    // Relative Pointer

    void CWaylandInputThread::Wayland_RelativePointer_RelativeMotion( zwp_relative_pointer_v1 *pRelativePointer, uint32_t uTimeHi, uint32_t uTimeLo, wl_fixed_t fDx, wl_fixed_t fDy, wl_fixed_t fDxUnaccel, wl_fixed_t fDyUnaccel )
    {
		// Don't do any motion/movement stuff if we don't have kb focus
		if ( !m_pBackend->m_bPointerLocked || ( !cv_wayland_mouse_relmotion_without_keyboard_focus && !m_bKeyboardEntered ) )
			return;

        wlserver_lock();
        wlserver_mousemotion( wl_fixed_to_double( fDxUnaccel ), wl_fixed_to_double( fDyUnaccel ), ++m_uFakeTimestamp );
        wlserver_unlock();
    }

    // Touch

    static std::pair<double, double> TouchToOutput( const WaylandPlaneState &state, wl_fixed_t fX, wl_fixed_t fY )
    {
        double flX = ( wl_fixed_to_double( fX ) * state.uFractionalScale / 120.0 + state.nDestX ) / g_nOutputWidth;
        double flY = ( wl_fixed_to_double( fY ) * state.uFractionalScale / 120.0 + state.nDestY ) / g_nOutputHeight;
        return { flX, flY };
    }

    void CWaylandInputThread::Wayland_Touch_Down( wl_touch *pTouch, uint32_t uSerial, uint32_t uTime, wl_surface *pSurface, int32_t nId, wl_fixed_t fX, wl_fixed_t fY )
    {
        if ( !IsGamescopeToplevel( pSurface ) )
            return;

        CWaylandPlane *pPlane = (CWaylandPlane *)wl_surface_get_user_data( pSurface );
        if ( !pPlane )
            return;

        auto oState = pPlane->GetCurrentState();
        if ( !oState )
            return;

        m_TouchPlaneStates[ nId ] = *oState;
        auto [ flX, flY ] = TouchToOutput( *oState, fX, fY );

        wlserver_lock();
        wlserver_touchdown( flX, flY, nId, ++m_uFakeTimestamp );
        wlserver_unlock();
    }
    void CWaylandInputThread::Wayland_Touch_Up( wl_touch *pTouch, uint32_t uSerial, uint32_t uTime, int32_t nId )
    {
        // wlserver_touchup releases every emulated button, so only lift touches we put down.
        if ( !m_TouchPlaneStates.erase( nId ) )
            return;

        wlserver_lock();
        wlserver_touchup( nId, ++m_uFakeTimestamp );
        wlserver_unlock();
    }
    void CWaylandInputThread::Wayland_Touch_Motion( wl_touch *pTouch, uint32_t uTime, int32_t nId, wl_fixed_t fX, wl_fixed_t fY )
    {
        auto iter = m_TouchPlaneStates.find( nId );
        if ( iter == m_TouchPlaneStates.end() )
            return;

        auto [ flX, flY ] = TouchToOutput( iter->second, fX, fY );

        wlserver_lock();
        wlserver_touchmotion( flX, flY, nId, ++m_uFakeTimestamp );
        wlserver_unlock();
    }
    void CWaylandInputThread::Wayland_Touch_Cancel( wl_touch *pTouch )
    {
        wlserver_lock();
        for ( auto &[ nId, state ] : m_TouchPlaneStates )
            wlserver_touchup( nId, ++m_uFakeTimestamp );
        wlserver_unlock();

        m_TouchPlaneStates.clear();
    }

    /////////////////////////
    // Backend Instantiator
    /////////////////////////

    template <>
    bool IBackend::Set<CWaylandBackend>()
    {
        return Set( new CWaylandBackend{} );
    }
}
