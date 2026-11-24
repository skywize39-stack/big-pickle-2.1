#include "features/visuals/chams/ChamsHook.hpp"
#include "features/visuals/chams/ChamsMaterials.hpp"
#include "sdk/SDK.hpp"
#include "sdk/build/CssoBuild.hpp"
#include "config/Config.hpp"
#include "core/diagnostics/Diagnostics.hpp"
#include "features/combat/players/PlayerList.hpp"
#include "features/combat/antiaim/AntiAim.hpp"
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>

// ============================================================
//  ChamsHook.cpp — DrawModelExecute detour implementation
// ============================================================

#define CHAMS_LOG(fmt, ...) ((void)0)

using DrawModelExecuteFn = void(__fastcall*)(void*, void*, void*, void*, void*);

// Accessed by Chams::Init / Shutdown
DrawModelExecuteFn g_origDrawModelExecute = nullptr;
bool               g_hookActive           = false;

// Last chams step, used by the __except handler to localize faults.
static std::atomic<int>         s_chamsStage{ 0 };
static const char* volatile     s_chamsModel = nullptr;
static void*        volatile    s_chamsInfo  = nullptr;
static void*        volatile    s_chamsMat   = nullptr;
static EXCEPTION_POINTERS* volatile s_chamsEp = nullptr;
static LONG CaptureChamsException( EXCEPTION_POINTERS* ep )
{
    s_chamsEp = ep;
    return EXCEPTION_EXECUTE_HANDLER;
}
#define CHAMS_STAGE(n) s_chamsStage.store( (n), std::memory_order_relaxed )

// Nova-engine model render info layout
struct NovaModelRenderInfo_t
{
    Vec3          origin;
    Vec3          angles;
    void*         pRenderable;
    void*         pModel;
    void*         pModelToWorld;
    void*         pLightingOffset;
    void*         pLightingOrigin;
    int           flags;
    int           entity_index;
    int           skin;
    int           body;
    int           hitboxset;
    unsigned short instance;
    unsigned short pad;
};

struct Matrix3x4
{
    float m[3][4];
};
static_assert( sizeof( Matrix3x4 ) == 12 * sizeof( float ) );

static constexpr int       kMaxFakeBones    = 128;
static constexpr uintptr_t kStudioHdrOffset = 0xCC0;

// Native third-person flag word_186CCDA84 (client+0x6CCDA84), the same global
// the verified camera handlers write. Viewmodel chams are first-person only —
// in third person the camera pulls back and painted viewmodel parts would float
// beside the properly chams'd local model.
static bool IsThirdPerson()
{
    const uintptr_t clientBase =
        reinterpret_cast<uintptr_t>( GetModuleHandleA( "client.dll" ) );
    return clientBase &&
        *reinterpret_cast<const uint8_t*>(
            clientBase + SDK::Build::Camera::ThirdPersonFlag ) != 0;
}

// ------------------------------------------------------------------
//  Pass helpers
// ------------------------------------------------------------------
static void ResetChamsRenderState()
{
    if ( !SDK::g_pStudioRender ) return;
    float white[3] = { 1.f, 1.f, 1.f };
    SDK::g_pStudioRender->SetForcedMaterial( nullptr, 0, 0 );
    SDK::g_pStudioRender->SetColorModulation( white );
    SDK::g_pStudioRender->SetAlphaModulation( 1.f );
}

// Absolute time, not frame increments: a seamless 2.4-second RGB cycle.
// Keep the entire model present: intensity breathes, configured alpha does not.
static float PulseIntensity()
{
    const double seconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch() ).count();
    const double phase = std::fmod( seconds, 2.4 ) / 2.4;
    return 0.32f + 0.68f * static_cast<float>( 0.5 - 0.5 * cos( phase * 6.283185307179586 ) );
}

static void DrawPass( SDK::IMaterial* mat, void* thisptr, void* pRenderable,
                      void* pState, void* pInfoRaw, void* pBoneData, float intensity = 1.f )
{
    float modulation[3] = { intensity, intensity, intensity };
    float savedColor[3] = { 1.f, 1.f, 1.f };
    bool restoreColor = false;
    s_chamsMat = mat;
    // Both the material shader tint and StudioRender receive RGB, not alpha.
    // Reuse the exact material API already verified/guarded for NightMode;
    // no new vtable slots or guessed IMaterialVar interfaces.
    __try
    {
        CHAMS_STAGE( 11 );
        SDK::g_pStudioRender->SetForcedMaterial( mat, 0, 0 );
        if ( mat && intensity != 1.f && mat->IsNightModeCompatible() )
        {
            mat->GetColorModulation( &savedColor[0], &savedColor[1], &savedColor[2] );
            restoreColor = true;
            mat->ColorModulate( savedColor[0] * intensity,
                                savedColor[1] * intensity,
                                savedColor[2] * intensity );
        }
        CHAMS_STAGE( 12 );
        SDK::g_pStudioRender->SetColorModulation( modulation );
        CHAMS_STAGE( 13 );
        SDK::g_pStudioRender->SetAlphaModulation( 1.f );
        CHAMS_STAGE( 9 );
        g_origDrawModelExecute( thisptr, pRenderable, pState, pInfoRaw, pBoneData );
    }
    __finally
    {
        CHAMS_STAGE( 10 );
        __try
        {
            if ( restoreColor )
                mat->ColorModulate( savedColor[0], savedColor[1], savedColor[2] );
        }
        __finally
        {
            ResetChamsRenderState();
        }
    }
}

static int ClampStyle( int s )
{
    return ( s < 0 || s >= CHAMS_COUNT ) ? CHAMS_MATERIAL : s;
}

// Pulse overlay retains its saved ID but uses a separate additive Pulse
// material, leaving the standalone opaque fill and existing Glow untouched.
static SDK::IMaterial* OverlayMaterial( int overlayStyle, int r, int g, int b, int a )
{
    int style = CHAMS_GLOW;
    switch ( overlayStyle )
    {
    case OVERLAY_WIREFRAME: style = CHAMS_WIREFRAME; break;
    case OVERLAY_GHOST:     style = CHAMS_GHOST;     break;
    case OVERLAY_PULSE:     style = CHAMS_PULSE;     break;
    default: break;
    }
    return ChamsMaterials::Get( style, false, r, g, b, a, overlayStyle == OVERLAY_PULSE );
}

static float OverlayIntensity()
{
    return g_config.settings.visuals.chams.overlay_style == OVERLAY_PULSE ? PulseIntensity() : 1.f;
}

static void ApplyRainbow( bool on, float speed, int& r, int& g, int& b )
{
    if ( !on ) return;
    const float time = (float)GetTickCount64() / 1000.f;
    float hue = fmodf( time * speed, 1.f );
    hue = floorf( hue * 64.f ) / 64.f;                   // 64 cached hues
    float rr, gg, bb;
    ChamsMaterials::HSVtoRGB( hue, 1.f, 1.f, rr, gg, bb );
    r = (int)( rr * 255 ); g = (int)( gg * 255 ); b = (int)( bb * 255 );
}

static float NormalizeYawDelta( float yaw )
{
    while ( yaw > 180.f )  yaw -= 360.f;
    while ( yaw < -180.f ) yaw += 360.f;
    return yaw;
}

// DME already receives the engine-built world-space local matrix. Building a
// second SetupBones pose from this render hook is unsafe in this client, so the
// fake ghost gets an independent copy rotated by the exact published
// real->fake yaw delta around the interpolated model origin.
static bool BuildFakeBoneBuffer( SDK::C_BaseEntity* local,
                                 const NovaModelRenderInfo_t* info,
                                 const void* boneData, Matrix3x4* out )
{
    if ( !local || !info || !boneData || !out )
        return false;

    AntiAim::PoseSnapshot pose{};
    if ( !AntiAim::GetPoseSnapshot( pose ) || !pose.fakeValid )
        return false;

    const float delta = NormalizeYawDelta( pose.fakeYaw - pose.realYaw );
    if ( fabsf( delta ) < 0.05f )
        return false;

    int boneCount = 0;
    __try
    {
        const uintptr_t studio = *reinterpret_cast<const uintptr_t*>(
            reinterpret_cast<uintptr_t>( local ) + kStudioHdrOffset );
        const uintptr_t inner = studio
            ? *reinterpret_cast<const uintptr_t*>( studio ) : 0;
        if ( inner )
            boneCount = *reinterpret_cast<const int*>( inner + 0x9C );
        if ( boneCount <= 0 || boneCount > kMaxFakeBones )
            return false;
        memcpy( out, boneData, static_cast<size_t>( boneCount ) * sizeof( Matrix3x4 ) );
    }
    __except ( EXCEPTION_EXECUTE_HANDLER )
    {
        return false;
    }

    const Vec3 pivot = info->origin;
    if ( !std::isfinite( pivot.x ) || !std::isfinite( pivot.y ) ||
         !std::isfinite( pivot.z ) )
        return false;

    const float radians = delta * ( 3.14159265358979323846f / 180.f );
    const float c = cosf( radians );
    const float s = sinf( radians );
    for ( int i = 0; i < boneCount; ++i )
    {
        Matrix3x4& mat = out[i];
        for ( int column = 0; column < 3; ++column )
        {
            const float x = mat.m[0][column];
            const float y = mat.m[1][column];
            mat.m[0][column] = c * x - s * y;
            mat.m[1][column] = s * x + c * y;
        }

        const float x = mat.m[0][3] - pivot.x;
        const float y = mat.m[1][3] - pivot.y;
        mat.m[0][3] = pivot.x + c * x - s * y;
        mat.m[1][3] = pivot.y + s * x + c * y;
    }
    return true;
}

// Draws one model with a single-pass group material plus optional
// overlay (no xray pass for local / arms / weapon).
static bool ApplyGroupChams( void* thisptr, void* pRenderable, void* pState,
                             void* pInfoRaw, void* pBoneData,
                             int r, int g, int b, int a, int style,
                             bool overlay, int or_, int og, int ob, int oa )
{
    if ( !SDK::g_pStudioRender )
        return false;
    auto& cfg = g_config.settings.visuals.chams;
    style = ClampStyle( style );

    SDK::IMaterial* base = ChamsMaterials::Get( style, false, r, g, b, a );
    if ( !base && style != CHAMS_ORIGINAL )
        return false;
    DrawPass( base, thisptr, pRenderable, pState, pInfoRaw, pBoneData,
              style == CHAMS_PULSE ? PulseIntensity() : 1.f );

    if ( overlay )
        if ( SDK::IMaterial* ov = OverlayMaterial( cfg.overlay_style, or_, og, ob, oa ) )
            DrawPass( ov, thisptr, pRenderable, pState, pInfoRaw, pBoneData, OverlayIntensity() );
    return true;
}

static void __fastcall ChamsImpl( void* thisptr, void* pRenderable,
                                  void* pState, void* pInfoRaw, void* pBoneData )
{
    // ModelRenderInfo_t is the 4th register argument (r9) in this build;
    // r8 is DrawModelState_t. Reading the struct from r8 fed a garbage
    // pModel into GetModelName() and crashed the game.
    const auto* pInfo = reinterpret_cast<const NovaModelRenderInfo_t*>( pInfoRaw );

    const char* modelName = nullptr;
    if ( pInfo && pInfo->pModel && SDK::g_pModelInfo )
        modelName = SDK::g_pModelInfo->GetModelName( pInfo->pModel );

    CHAMS_STAGE( 1 );
    s_chamsModel = modelName;
    s_chamsInfo  = pInfoRaw;

    auto& cfg = g_config.settings.visuals.chams;

    // ---- viewmodel groups: arms and weapon ----
    // Viewmodel weapon models are "models/weapons/v_*"; arms either come as
    // their own "arms"/"sleeve" model or are baked into the v_ model (then
    // the arms toggle simply has nothing extra to paint).
    if ( cfg.chams && modelName )
    {
        const bool isArms = strstr( modelName, "arms" ) != nullptr ||
                            strstr( modelName, "sleeve" ) != nullptr;
        const bool isViewModelWeapon = !isArms &&
            strstr( modelName, "models/weapons/v_" ) != nullptr;

        if ( isArms || isViewModelWeapon )
        {
            CHAMS_STAGE( 2 );
            if ( !IsThirdPerson() && ( isArms ? cfg.arms : cfg.weapon ) )
            {
                const int r = isArms ? cfg.arms_r     : cfg.weapon_r;
                const int g = isArms ? cfg.arms_g     : cfg.weapon_g;
                const int b = isArms ? cfg.arms_b     : cfg.weapon_b;
                const int a = isArms ? cfg.arms_a     : cfg.weapon_a;
                const int s = isArms ? cfg.arms_style : cfg.weapon_style;
                const bool ov = isArms ? cfg.arms_overlay : cfg.weapon_overlay;
                const int ovr = isArms ? cfg.arms_ov_r : cfg.weapon_ov_r;
                const int ovg = isArms ? cfg.arms_ov_g : cfg.weapon_ov_g;
                const int ovb = isArms ? cfg.arms_ov_b : cfg.weapon_ov_b;
                const int ova = isArms ? cfg.arms_ov_a : cfg.weapon_ov_a;
                if ( ApplyGroupChams( thisptr, pRenderable, pState, pInfoRaw, pBoneData,
                                      r, g, b, a, s, ov, ovr, ovg, ovb, ova ) )
                    return;
            }
            // A viewmodel model never enters the enemy player path below.
            g_origDrawModelExecute( thisptr, pRenderable, pState, pInfoRaw, pBoneData );
            return;
        }
    }

    const bool isPlayer = modelName &&
        ( strstr( modelName, "models/player" ) != nullptr ||
          strstr( modelName, "models/ragdoll" ) != nullptr );

    if ( isPlayer && SDK::g_pStudioRender )
    {
        if ( !SDK::g_pEntityList || !SDK::g_pEngine ||
             !SDK::g_pEngine->IsInGame() || !SDK::g_pEngine->IsConnected() )
        {
            g_origDrawModelExecute( thisptr, pRenderable, pState, pInfoRaw, pBoneData );
            return;
        }

        const int localIndex  = SDK::g_pEngine->GetLocalPlayer();
        const int entityIndex = pInfo->entity_index;

        if ( localIndex <= 0 || entityIndex <= 0 )
        {
            g_origDrawModelExecute( thisptr, pRenderable, pState, pInfoRaw, pBoneData );
            return;
        }

        auto* pLocal  = reinterpret_cast<SDK::C_BaseEntity*>( SDK::g_pEntityList->GetClientEntity( localIndex  ) );
        auto* pEntity = reinterpret_cast<SDK::C_BaseEntity*>( SDK::g_pEntityList->GetClientEntity( entityIndex ) );

        if ( !pLocal || !pEntity )
        {
            g_origDrawModelExecute( thisptr, pRenderable, pState, pInfoRaw, pBoneData );
            return;
        }

        if ( pEntity == pLocal )
        {
            // Draw the fake-angle ghost first with its independent bone copy;
            // the ordinary local model remains on the real animation pose.
            CHAMS_STAGE( 3 );
            if ( cfg.fake && IsThirdPerson() && pBoneData )
            {
                alignas( 16 ) Matrix3x4 fakeBones[kMaxFakeBones]{};
                if ( BuildFakeBoneBuffer( pLocal, pInfo, pBoneData, fakeBones ) )
                    ApplyGroupChams( thisptr, pRenderable, pState, pInfoRaw, fakeBones,
                        cfg.fake_r, cfg.fake_g, cfg.fake_b, cfg.fake_a, cfg.fake_style,
                        cfg.fake_overlay, cfg.fake_ov_r, cfg.fake_ov_g,
                        cfg.fake_ov_b, cfg.fake_ov_a );
            }

            // Local player model (visible in thirdperson). Single-pass
            // material from the local group.
            if ( cfg.local &&
                 ApplyGroupChams( thisptr, pRenderable, pState, pInfoRaw, pBoneData,
                     cfg.local_r, cfg.local_g, cfg.local_b, cfg.local_a, cfg.local_style,
                     cfg.local_overlay, cfg.local_ov_r, cfg.local_ov_g, cfg.local_ov_b, cfg.local_ov_a ) )
                return;

            g_origDrawModelExecute( thisptr, pRenderable, pState, pInfoRaw, pBoneData );
            return;
        }

        CHAMS_STAGE( 4 );
        const int localTeam  = pLocal ->GetTeamNum();
        const int entityTeam = pEntity->GetTeamNum();
        if ( localTeam <= 0 || entityTeam <= 0 || entityTeam == localTeam )
        {
            g_origDrawModelExecute( thisptr, pRenderable, pState, pInfoRaw, pBoneData );
            return;
        }

        if ( !cfg.chams )
        {
            g_origDrawModelExecute( thisptr, pRenderable, pState, pInfoRaw, pBoneData );
            return;
        }

        // PlayerList: hidden players keep the default material pipeline.
        if ( PlayerList::GetVisualOverride( entityIndex ).hide )
        {
            g_origDrawModelExecute( thisptr, pRenderable, pState, pInfoRaw, pBoneData );
            return;
        }

        const int visStyle = ClampStyle( cfg.chams_style_visible );
        const int occStyle = ClampStyle( cfg.chams_style_occluded );

        int vr = cfg.visible_r,  vg = cfg.visible_g,  vb = cfg.visible_b,  va = cfg.visible_a;
        int orr= cfg.occluded_r, og = cfg.occluded_g, ob = cfg.occluded_b, oa = cfg.occluded_a;
        if ( cfg.rainbow )
        {
            ApplyRainbow( true, cfg.rainbow_speed, vr, vg, vb );
            orr = vr; og = vg; ob = vb;
        }

        CHAMS_STAGE( 5 );
        // occluded (through walls); "Original" = no xray pass
        if ( occStyle != CHAMS_ORIGINAL )
            if ( SDK::IMaterial* xray = ChamsMaterials::Get( occStyle, true, orr, og, ob, oa ) )
                DrawPass( xray, thisptr, pRenderable, pState, pInfoRaw, pBoneData,
                          occStyle == CHAMS_PULSE ? PulseIntensity() : 1.f );

        CHAMS_STAGE( 6 );
        // visible base; "Original" = the game's own textures
        SDK::IMaterial* vis = ChamsMaterials::Get( visStyle, false, vr, vg, vb, va );
        DrawPass( visStyle == CHAMS_ORIGINAL ? nullptr : vis,
                 thisptr, pRenderable, pState, pInfoRaw, pBoneData,
                 vis && visStyle == CHAMS_PULSE ? PulseIntensity() : 1.f );

        CHAMS_STAGE( 7 );
        if ( cfg.overlay )
            if ( SDK::IMaterial* ov = OverlayMaterial( cfg.overlay_style, cfg.overlay_r, cfg.overlay_g, cfg.overlay_b, cfg.overlay_a ) )
                DrawPass( ov, thisptr, pRenderable, pState, pInfoRaw, pBoneData, OverlayIntensity() );
        return;
    }

    g_origDrawModelExecute( thisptr, pRenderable, pState, pInfoRaw, pBoneData );
}

void __fastcall hkDrawModelExecute( void* thisptr, void* pRenderable,
                                    void* pState, void* pInfoRaw, void* pBoneData )
{
    if ( !g_origDrawModelExecute ) return;

    // Contain any fault inside the chams code. The original render call is
    // still issued so the game survives, and the exception code plus the
    // breadcrumbs above tell us exactly which step failed.
    __try
    {
        ChamsImpl( thisptr, pRenderable, pState, pInfoRaw, pBoneData );
    }
    __except ( CaptureChamsException( GetExceptionInformation() ) )
    {
        static std::atomic<int> s_reported{ 0 };
        if ( s_reported.fetch_add( 1 ) < 8 )
        {
            EXCEPTION_POINTERS* ep = s_chamsEp;
            void* faultAddr = ep && ep->ExceptionRecord
                ? ep->ExceptionRecord->ExceptionAddress : nullptr;
            DIAG_ERROR( "chams: exception 0x%08X at stage=%d addr=%p info=%p mat=%p studio=%p model=%s",
                        static_cast<unsigned>( GetExceptionCode() ),
                        s_chamsStage.load( std::memory_order_relaxed ),
                        faultAddr, s_chamsInfo, s_chamsMat, SDK::g_pStudioRender,
                        s_chamsModel ? s_chamsModel : "(null)" );
        }
        g_origDrawModelExecute( thisptr, pRenderable, pState, pInfoRaw, pBoneData );
    }
}
