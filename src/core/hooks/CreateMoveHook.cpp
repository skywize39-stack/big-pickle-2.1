#include "core/commands/CommandBuffer.hpp"
#include "sdk/build/CssoBuild.hpp"
#include "core/events/EventLog.hpp"
#include "core/hooks/CreateMoveHook.hpp"
#include "core/hooks/D3DHook.hpp"
#include "sdk/SDK.hpp"
#include "config/Config.hpp"
#include "features/visuals/chams/Chams.hpp"
#include "features/combat/aimbot/Aimbot.hpp"
#include "features/combat/rage/LagCompensation.hpp"
#include "features/combat/triggerbot/Triggerbot.hpp"
#include "features/networking/fakelag/FakeLag.hpp"
#include "features/networking/fakeduck/FakeDuck.hpp"
#include "features/networking/doubletap/DoubleTap.hpp"
#include "features/networking/doubletap/DefensiveDT.hpp"
#include "features/networking/doubletap/Exploits.hpp"
#include "features/combat/antiaim/AntiAim.hpp"
#include "features/visuals/camera/ThirdPerson.hpp"
#include "features/movement/autopeek/AutoPeek.hpp"
#include "features/movement/autostrafe/AutoStrafe.hpp"
#include "features/misc/killsay/KillSay.hpp"
#include "features/misc/voicekill/VoiceKill.hpp"
#include "features/misc/clantag/ClanTag.hpp"
#include "features/visuals/esp/ESPManager.hpp"
#include "render/surface/SurfaceRenderer.hpp"
#include "features/combat/players/PlayerList.hpp"
#include "core/runtime/FeatureDispatcher.hpp"
#include "core/diagnostics/Diagnostics.hpp"
#include "features/visuals/smoke/NoSmoke.hpp"
#include "core/prediction/EnginePrediction.hpp"
#include "third_party/MinHook/minhook.h"

#include <Windows.h>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstring>
#include <memory>

// ============================================================
//  CreateMoveHook.cpp
//
//  Hooks CInput::CreateMove (vtable index 3) to build a
//  per-frame entity snapshot consumed by the ESP system.
//
//  Also hooks CInput::KeyButtons (vtable index 2) for bhop.
// ============================================================

using namespace SDK;

// Shared snapshot (written here, read by ProjectFrame and the PaintTraverse
// ESP passes).
std::mutex      g_snapshotMutex;
EntitySnapshot  g_snapshotData;
void*           g_pLocalPlayer = nullptr;

// ----------------------------------------------------------------
//  Native game functions for CRC + verified command sync
// ----------------------------------------------------------------
using KeyTranslationCopy_t = Commands::CopyFn;
using CUserCmdCRC_t         = Commands::CrcFn;
using CrcScramble_t         = Commands::ScrambleFn;

static KeyTranslationCopy_t oKeyTranslation = nullptr;
static CUserCmdCRC_t        oCRC            = nullptr;
static CrcScramble_t        oCrcScramble    = nullptr;

// CPrediction::RunCommand, confirmed in this CSSO client.dll at RVA 0x299DA0
// (CPrediction vtable 0x180811300, slot 17).
// x64 ABI from the reversed prologue: (prediction, player, usercmd, moveHelper).
using RunCommandFn = void( __fastcall* )( void* prediction, void* player,
                                          void* usercmd, void* moveHelper );
static RunCommandFn oRunCommand = nullptr;
static void* s_runCommandTarget = nullptr;

static void __fastcall RunCommandDetour( void* prediction, void* player,
                                         void* usercmd, void* moveHelper )
{
    static std::atomic<bool> s_first{ false };
    if ( !s_first.exchange( true ) )
        DIAG_INFO( "RunCommand: first call" );
    DIAG_STAGE( "prediction:RunCommand" );
    // Observe the native fire-tick clock before RunCommand increments it.
    EnginePrediction::ObserveRunCommand( player, usercmd );
    // Reference tickbase bookkeeping: record m_nTickBase for the command
    // being predicted (the fire tick, not the incremented value).
    if ( player == g_pLocalPlayer )
        Exploits->RunCommand( reinterpret_cast<SDK::CUserCmd*>( usercmd ) );
    oRunCommand( prediction, player, usercmd, moveHelper );
}

// ----------------------------------------------------------------
//  Skeleton capture — done in the game thread (CreateMove), not the
//  render thread. SetupBones and the bone-matrix reads are only safe
//  here; calling them from EndScene silently crashes/no-ops.
// ----------------------------------------------------------------
using SetupBonesFn = bool( __fastcall* )( void* entity, float* boneMatrix,
                                          int maxBones, int boneMask, float curtime );

// C_BaseAnimating::SetupBones in the CURRENT client.dll (0x6AFA3D49):
//   client+0x183550, VProf scope "C_BaseAnimating::SetupBones".
// Signature: bool(renderable = entity+8, float* bones, int maxBones,
//                  int boneMask, float curtime)
// The old 0x10C510 RVA pointed into unrelated code and faulted at +0xB.
static constexpr uintptr_t kSetupBonesRVA = 0x183550;
static constexpr bool kSkeletonCaptureEnabled = true;
// m_pStudioHdr moved -8 with the rest of the class block: entity+0xCC8 -> 0xCC0.
static constexpr uintptr_t kStudioHdrOffset = 0xCC0;
static constexpr uint8_t kSetupBonesPrologue[] = {
    0x44,0x89,0x44,0x24,0x18,0x48,0x89,0x54,0x24,0x10,0x55,0x53,0x48,0x8D,0xAC,0x24
};

// Capture world-space positions for the skeleton bones of one entity.
// Writes into ps.world_bones[] / ps.bone_parent[] / ps.bones_valid. Never throws.
// Screen projection happens on the render thread every frame.
//
// Reversed offsets (verified via BuildTransformations sub_180100110):
//   entity + 0xCC0         -> CStudioHdr* (new build; was 0xCC8)
//   CStudioHdr[0]          -> inner / studiohdr_t*
//   CStudioHdr[9]  (+0x48) -> per-bone flags DWORD* array
//   CStudioHdr[13] (+0x68) -> parent bone index int* array  (KEY: not inline!)
//   *(inner + 0x9C)        = numbones (loop bound in BuildTransformations)
//   SetupBones takes IClientRenderable = entity + 8
//   boneMask 0x100 = BONE_USED_BY_HITBOX
// Read network identity independently of SetupBones success. A failed bone
// build must not turn the same entity into a new/unknown network timeline.
static void CapturePlayerNetworkMetadata(void* entity, PlayerSnapshot& ps)
{
    ps.networkOriginValid = false;
    ps.network_step_ticks = 0;
    ps.modelIdentity = 0;
    ps.hitboxSet = -1;
    if (!entity) return;
    __try
    {
        const auto base = reinterpret_cast<uintptr_t>(entity);
        ps.networkOrigin = *reinterpret_cast<const Vec3*>(base + nOriginOffset);
        ps.networkOriginValid = std::isfinite(ps.networkOrigin.x) &&
            std::isfinite(ps.networkOrigin.y) && std::isfinite(ps.networkOrigin.z);
        const auto studio = *reinterpret_cast<const uintptr_t*>(base + kStudioHdrOffset);
        if (studio) ps.modelIdentity = *reinterpret_cast<const uintptr_t*>(studio);
        ps.hitboxSet = *reinterpret_cast<const int*>(base + 0x8B8);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static float NormalizeCapturedYaw(float yaw)
{
    if (!std::isfinite(yaw)) return 0.f;
    yaw = fmodf(yaw, 360.f);
    while (yaw > 180.f) yaw -= 360.f;
    while (yaw < -180.f) yaw += 360.f;
    return yaw;
}

// Capture the animation arguments that produced the same pose SetupBones will
// expose below. IDA proof for this build:
//   CCSPlayerAnimState::Update stores eye yaw/pitch at +0x7C/+0x80;
//   client+0x34C2CF passes QAngle(state+0x84) to SetAbsAngles, so +0x88 is
//   the rendered body yaw. Networked eye yaw stays sourced from +0x8618:
//   animstate eye yaw also contains aim-punch, which must cancel rather than
//   become part of the resolver's global real-vs-fake rotation.
static void CapturePlayerAnimationMetadata(void* entity, PlayerSnapshot& ps)
{
    ps.velocity = {};
    ps.eye_yaw = ps.eye_pitch = ps.feet_yaw = 0.f;
    ps.animation_angles_valid = false;
    if (!entity) return;

    __try
    {
        const uintptr_t player = reinterpret_cast<uintptr_t>(entity);
        ps.velocity = *reinterpret_cast<const Vec3*>(player + nVelocityOffset);

        float eyePitch = *reinterpret_cast<const float*>(
            player + Build::Animation::EyeAngles);
        float eyeYaw = *reinterpret_cast<const float*>(
            player + Build::Animation::EyeAngles + sizeof(float));
        float feetYaw = *reinterpret_cast<const float*>(
            player + Build::Animation::AbsAnglesYaw);

        const uintptr_t state = *reinterpret_cast<const uintptr_t*>(
            player + Build::Animation::PlayerAnimState);
        if (state && *reinterpret_cast<void* const*>(
                state + Build::Animation::AnimStateOwner) == entity)
        {
            feetYaw = *reinterpret_cast<const float*>(
                state + Build::Animation::AnimStateRenderYaw);
        }

        if (!std::isfinite(ps.velocity.x) || !std::isfinite(ps.velocity.y) ||
            !std::isfinite(ps.velocity.z) || !std::isfinite(eyeYaw) ||
            !std::isfinite(eyePitch) || !std::isfinite(feetYaw))
        {
            ps.velocity = {};
            return;
        }

        ps.eye_yaw = NormalizeCapturedYaw(eyeYaw);
        ps.eye_pitch = eyePitch > 89.f ? 89.f : (eyePitch < -89.f ? -89.f : eyePitch);
        ps.feet_yaw = NormalizeCapturedYaw(feetYaw);
        ps.animation_angles_valid = true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        ps.velocity = {};
        ps.animation_angles_valid = false;
    }
}

static void CaptureSkeletonBones( void* entity, PlayerSnapshot& ps )
{
    ps.bones_valid = false;
    ps.num_bones   = 0;
    ps.hitboxes_valid = false;
    ps.num_hitboxes = 0;
    if ( !kSkeletonCaptureEnabled || !entity || !g_uClientBase )
        return;

    auto* bonesCode = reinterpret_cast<const uint8_t*>( g_uClientBase + kSetupBonesRVA );
    if ( std::memcmp( bonesCode, kSetupBonesPrologue, sizeof( kSetupBonesPrologue ) ) != 0 )
    {
        static std::atomic<bool> s_warned{ false };
        if ( !s_warned.exchange( true ) )
            DIAG_WARN( "skeleton capture disabled: SetupBones prologue mismatch at client+0x%X "
                       "(found %02X %02X %02X %02X)", kSetupBonesRVA,
                       bonesCode[0], bonesCode[1], bonesCode[2], bonesCode[3] );
        return;
    }
    auto SetupBones = reinterpret_cast<SetupBonesFn>( g_uClientBase + kSetupBonesRVA );

    // matrix3x4_t = 12 floats per bone; max 128 bones.
    float boneMatrix[128 * 12] = {};

    // SetupBones takes engine simulation/render time, not platform uptime.
    // Let the native cache/animation pipeline own the pose: no invalidation,
    // simulation-time relabelling, or writes into another entity's bone state.
    float curtime = 0.f;
    if (!LagCompensation::ReadRenderTime(curtime)) return;
    const int   boneMask = 0x100; // BONE_USED_BY_HITBOX

    bool ok = false;
    __try
    {
        auto* renderable = reinterpret_cast<void*>(
            reinterpret_cast<uintptr_t>( entity ) + 8 );
        ok = SetupBones( renderable, boneMatrix, 128, boneMask, curtime );
    }
    __except ( EXCEPTION_EXECUTE_HANDLER )
    {
        return;
    }
    if ( !ok )
        return;

    int numbones = 0;
    uintptr_t inner = 0;
    __try
    {
        auto studioHdr = *reinterpret_cast<uintptr_t*>(
            reinterpret_cast<uintptr_t>( entity ) + kStudioHdrOffset );
        if ( !studioHdr ) return;

        inner = *reinterpret_cast<uintptr_t*>( studioHdr );
        if ( !inner ) return;

        ps.modelIdentity = inner;

        // numbones from *(inner + 0x9C), confirmed by BuildTransformations loop bound
        numbones = *reinterpret_cast<int*>( inner + 0x9C );
        if ( numbones <= 0 || numbones > kMaxBones ) return;

        // Per-bone "used by" flags: CStudioHdr[9] = *(CStudioHdr + 0x48) -> DWORD[]
        auto flagsArray = *reinterpret_cast<uint32_t**>( studioHdr + 0x48 );

        // Parent bone indices: CStudioHdr[13] = *(CStudioHdr + 0x68) -> int*
        auto parentArray = *reinterpret_cast<int**>( studioHdr + 0x68 );

        for ( int i = 0; i < numbones; ++i )
        {
            const float* mat = &boneMatrix[i * 12];
            const Vec3 world{ mat[3], mat[7], mat[11] };

            ps.world_bones[i]  = world;

            bool isHitbox = flagsArray ? ( flagsArray[i] & 0x100 ) != 0 : false;
            ps.bone_hitbox[i] = isHitbox;

            int8_t parent = -1;
            if ( isHitbox && parentArray )
            {
                int rawParent = parentArray[i];
                if ( rawParent >= 0 && rawParent < numbones )
                    parent = static_cast<int8_t>( rawParent );
            }
            ps.bone_parent[i] = parent;
        }

        ps.num_bones   = static_cast<uint8_t>( numbones );
        ps.bones_valid = true;
    }
    __except ( EXCEPTION_EXECUTE_HANDLER )
    {
        ps.bones_valid = false;
        return;
    }

    // --------------------------------------------------------------
    //  Hitbox capture — same studiohdr + bone matrices.
    //
    //  Reversed from sub_1800FB2E0 / sub_1800F39E0 (hitbox select):
    //    entity + 0x8B8            = hitbox set index
    //    *(inner + 0xB0)           = hitboxset offset from studiohdr
    //    *(inner + 0xB4)           = num hitbox sets
    //    mstudiohitboxset_t (12B): +4 numhitboxes, +8 hitboxarray offset
    //    mstudiobbox_t (0x44):     +0 bone, +4 group, +8 bbmin, +0x14 bbmax,
    //                             +0x20 name, +0x24 angle, +0x30 radius
    //    world center = VectorTransform(boneMatrix[bone], (bbmin+bbmax)*0.5)
    // --------------------------------------------------------------
    ps.hitboxes_valid = false;
    ps.num_hitboxes   = 0;

    __try
    {
        const int hitboxSetIndex = *reinterpret_cast<int*>(
            reinterpret_cast<uintptr_t>( entity ) + 0x8B8 );
        const int numHitboxSets  = *reinterpret_cast<int*>( inner + 0xB4 );
        ps.hitboxSet = hitboxSetIndex;

        if ( hitboxSetIndex >= 0 && hitboxSetIndex < numHitboxSets )
        {
            const int hitboxSetOffset = *reinterpret_cast<int*>( inner + 0xB0 );
            const uintptr_t hitboxSet = inner + hitboxSetOffset
                                        + static_cast<uintptr_t>( hitboxSetIndex ) * 12u;

            const int numHitboxes = *reinterpret_cast<int*>( hitboxSet + 4 );
            const int hitboxArrOffset = *reinterpret_cast<int*>( hitboxSet + 8 );

            const int count = numHitboxes > kMaxHitboxes ? kMaxHitboxes : numHitboxes;
            const uintptr_t hitboxArr = hitboxSet + static_cast<uintptr_t>( hitboxArrOffset );

            int stored = 0;
            for ( int i = 0; i < count; ++i )
            {
                const uintptr_t hb = hitboxArr + static_cast<uintptr_t>( i ) * 0x44u;

                const int bone  = *reinterpret_cast<int*>( hb );
                const int group = *reinterpret_cast<int*>( hb + 4 );
                if ( bone < 0 || bone >= numbones )
                    continue;

                const Vec3 bbmin{ *reinterpret_cast<float*>( hb + 8 ),
                                  *reinterpret_cast<float*>( hb + 12 ),
                                  *reinterpret_cast<float*>( hb + 16 ) };
                const Vec3 bbmax{ *reinterpret_cast<float*>( hb + 20 ),
                                  *reinterpret_cast<float*>( hb + 24 ),
                                  *reinterpret_cast<float*>( hb + 28 ) };

                const float hitboxRadius=*reinterpret_cast<const float*>(hb+0x30);
                if (!std::isfinite(bbmin.x) || !std::isfinite(bbmin.y) || !std::isfinite(bbmin.z) ||
                    !std::isfinite(bbmax.x) || !std::isfinite(bbmax.y) || !std::isfinite(bbmax.z) ||
                    !std::isfinite(hitboxRadius)) continue;

                const float* mat = &boneMatrix[bone * 12];
                bool matrixFinite = true;
                for (int j=0;j<12;++j) matrixFinite = matrixFinite && std::isfinite(mat[j]);
                if (!matrixFinite) continue;
                const float basis = mat[0]*mat[0]+mat[1]*mat[1]+mat[2]*mat[2];
                if (basis < 0.25f || basis > 4.f) continue;

                // Model-space bounds (needed for the Pandora multipoint math).
                const Vec3 center = ( bbmin + bbmax ) * 0.5f;

                Vec3 world;
                world.x = mat[0] * center.x + mat[1] * center.y + mat[2] * center.z + mat[3];
                world.y = mat[4] * center.x + mat[5] * center.y + mat[6] * center.z + mat[7];
                world.z = mat[8] * center.x + mat[9] * center.y + mat[10] * center.z + mat[11];

                // World-space capsule endpoints / box corners (same transform).
                Vec3 wmin;
                wmin.x = mat[0] * bbmin.x + mat[1] * bbmin.y + mat[2] * bbmin.z + mat[3];
                wmin.y = mat[4] * bbmin.x + mat[5] * bbmin.y + mat[6] * bbmin.z + mat[7];
                wmin.z = mat[8] * bbmin.x + mat[9] * bbmin.y + mat[10] * bbmin.z + mat[11];

                Vec3 wmax;
                wmax.x = mat[0] * bbmax.x + mat[1] * bbmax.y + mat[2] * bbmax.z + mat[3];
                wmax.y = mat[4] * bbmax.x + mat[5] * bbmax.y + mat[6] * bbmax.z + mat[7];
                wmax.z = mat[8] * bbmax.x + mat[9] * bbmax.y + mat[10] * bbmax.z + mat[11];

                ps.hitbox_bone[stored]         = static_cast<int8_t>( bone );
                ps.hitbox_group[stored]        = static_cast<int8_t>( group );
                ps.hitbox_studio_index[stored] = static_cast<int8_t>( i );
                ps.hitbox_world_center[stored] = world;
                ps.hitbox_model_min[stored]    = bbmin;
                ps.hitbox_model_max[stored]    = bbmax;
                ps.hitbox_world_min[stored]    = wmin;
                ps.hitbox_world_max[stored]    = wmax;
                memcpy( ps.hitbox_matrix[stored], mat, 12 * sizeof( float ) );
                // m_flRadius at +0x30 (confirmed in sub_1800F39E0: reads
                // *(hitbox + 48), branches on <= 0 for box vs capsule).
                ps.hitbox_radius[stored]       = hitboxRadius;
                ++stored;
            }

            ps.num_hitboxes   = stored;
            ps.hitboxes_valid = stored > 0;
        }
    }
    __except ( EXCEPTION_EXECUTE_HANDLER )
    {
    }
}

// Metadata only: never call SetupBones or modify animation/cache state here.
// Sampling after NET_UPDATE_END and before FRAME_RENDER_START interpolation
// prevents rendered movement from being misread as remote packet movement.
static void CaptureNetworkTimelines()
{
    EnginePrediction::ObserveClock();
    const auto& cfg = g_config.settings.aimbot;
    if (!cfg.enabled || !cfg.rage) { LagCompensation::Reset(); return; }
    LagCompensation::Timing timing;
    if (!g_pEngine || !g_pEntityList || !LagCompensation::ReadTiming(timing))
    { LagCompensation::Reset(); return; }
    const int count = (std::clamp)(g_pEngine->GetMaxClients(), 0, 64);
    const int localIndex = g_pEngine->GetLocalPlayer();
    if (localIndex < 1 || localIndex > count) { LagCompensation::Reset(); return; }
    auto* local = reinterpret_cast<C_BaseEntity*>(g_pEntityList->GetClientEntity(localIndex));
    if (!local) { LagCompensation::Reset(); return; }
    const int team = local->GetTeamNum();
    static PlayerSnapshot sample;
    for (int i=1; i<=64; ++i)
    {
        sample = {};
        if (i <= count && i != localIndex)
        {
            __try
            {
                auto* entity = reinterpret_cast<C_BaseEntity*>(g_pEntityList->GetClientEntity(i));
                sample.entity = entity;
                if (entity)
                {
                    sample.alive = entity->GetHealth() > 0 && entity->GetLifeState() == 0 &&
                        entity->GetTeamNum() != team;
                    sample.dormant = *reinterpret_cast<const bool*>(reinterpret_cast<uintptr_t>(entity)+0x1F6);
                    if (sample.alive && !sample.dormant)
                    {
                        sample.simtime = entity->GetSimulationTime();
                        CapturePlayerNetworkMetadata(entity, sample);
                    }
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) { sample.alive = false; }
        }
        LagCompensation::ObserveNetworkState(i, sample, timing);
    }
}

// ----------------------------------------------------------------
//  CInput::CreateMove detour
//
//  Flow: original fills cmd + verified with original angles →
//  we modify cmd for aimbot → sync verified (server gets aimbot angles) →
//  return true so engine processes normally.
// ----------------------------------------------------------------
// Native signature is `(CInput* this, int seq, float frametime, bool active)`.
// CHLClient::CreateMove (client+0x1EAC10) forwards r9b verbatim; there is no
// fifth register argument. A 5-argument detour only reads garbage from the
// caller's stack home space and cannot change where the movement branch goes.
using CreateMoveFn = bool( __fastcall* )( void* thisptr, int sequence_number,
                                          float input_sample_frametime, bool active );
static CreateMoveFn oCreateMove = nullptr;

// Native movement writers, recovered from CInput::CreateMove:
//   client+0x263A40 sidemove, +0x263CE0 upmove, +0x263D90 forwardmove.
// All three take (CInput*, CUserCmd*) and are idempotent. We call them only
// when the native branch skipped movement despite a held movement key.
using MoveWriterFn = void( __fastcall* )( void* input, void* cmd );
static MoveWriterFn oWriteForwardMove = nullptr;
static MoveWriterFn oWriteSideMove    = nullptr;
static MoveWriterFn oWriteUpMove      = nullptr;

// Raw kbutton_t state blocks (imagebase 0x180000000). +8 is the state word;
// bit 0 is "key down". Reading it directly avoids consuming the edge bits
// that CInput::KeyState (vtable slot 10) clears on every query.
static constexpr uintptr_t kForwardKeyRva = 0xCC0A18;
static constexpr uintptr_t kBackKeyRva    = 0xCC0A38;
static constexpr uintptr_t kLeftKeyRva    = 0xCC09E8;
static constexpr uintptr_t kRightKeyRva   = 0xCC09F8;
static constexpr uintptr_t kJoyStateRva   = 0x6D61CD8;
static constexpr uintptr_t kThirdPersonFlag = 0xA1;

static bool MovementKeyHeld()
{
    if ( !g_uClientBase ) return false;
    auto held = []( uintptr_t rva ) {
        const auto* state = reinterpret_cast<const uint32_t*>(
            g_uClientBase + rva + 8 );
        return ( *state & 1u ) != 0;
    };
    return held( kForwardKeyRva ) || held( kBackKeyRva ) ||
           held( kLeftKeyRva )    || held( kRightKeyRva );
}

// Extra CL_Move calls execute synchronously without a network/animation frame
// between them. Reuse only enemy geometry, NEVER local prediction or shot state.
static EntitySnapshot s_moveSnapshot;
static void* s_snapshotLocal = nullptr;

static bool __fastcall CreateMoveDetour( void* thisptr, int sequence_number,
                                         float input_sample_frametime, bool active )
{
    static std::atomic<bool> s_first{ false };
    if ( !s_first.exchange( true ) )
        DIAG_INFO( "CreateMove: first call (seq=%d, active=%d)",
                   sequence_number, active ? 1 : 0 );
    DIAG_HEARTBEAT( "CreateMove" );
    // The server tick interval decides whether prediction / lag comp / weapon
    // cooldowns are usable at all. Sample it before any gameplay work.
    EnginePrediction::ObserveClock();
    DIAG_STAGE( "CreateMove:original(%d)", sequence_number );
    const bool result = oCreateMove( thisptr, sequence_number, input_sample_frametime,
                                     active );

    // Per-command movement audit. This is the only place that sees the exact
    // branch inputs native CreateMove used, so log them before anything else
    // can rewrite the command.
    {
        static std::atomic<int> s_moveDiag{ 0 };
        const int slot = s_moveDiag.fetch_add( 1, std::memory_order_relaxed );
        if ( slot < 64 )
        {
            auto** diagCommands = reinterpret_cast<CUserCmd**>(
                reinterpret_cast<uintptr_t>( thisptr ) + CINPUT_OFFSET_COMMANDS );
            if ( diagCommands && *diagCommands )
            {
                auto* diagCmd = &( *diagCommands )[ sequence_number % MULTIPLAYER_BACKUP ];
                if ( diagCmd->command_number == sequence_number )
                {
                    const float fwd  = diagCmd->forwardmove.Decode();
                    const float side = diagCmd->sidemove.Decode();
                    const float up   = diagCmd->upmove.Decode();
                    const int tp = *reinterpret_cast<const uint8_t*>(
                        reinterpret_cast<uintptr_t>( thisptr ) + kThirdPersonFlag );
                    const int joy = g_uClientBase
                        ? *reinterpret_cast<const int*>( g_uClientBase + kJoyStateRva ) : -1;
                    const int keys = MovementKeyHeld() ? 1 : 0;

                    // A zero move with a movement key held means the native
                    // branch was bypassed (active/camera/joystick gate). Re-run
                    // the native writers so the command still carries WASD.
                    bool fallback = false;
                    if ( active && keys &&
                         fabsf( fwd ) < 0.01f && fabsf( side ) < 0.01f && fabsf( up ) < 0.01f &&
                         oWriteForwardMove && oWriteSideMove && oWriteUpMove )
                    {
                        oWriteSideMove   ( thisptr, diagCmd );
                        oWriteUpMove     ( thisptr, diagCmd );
                        oWriteForwardMove( thisptr, diagCmd );
                        fallback = true;
                    }

                    DIAG_INFO( "CreateMove[%d]: seq=%d active=%d tp=%d joy=%d keys=%d fb=%d "
                               "buttons=0x%X fwd=%.2f side=%.2f up=%.2f",
                               slot, sequence_number, active ? 1 : 0, tp, joy, keys,
                               fallback ? 1 : 0, diagCmd->buttons,
                               diagCmd->forwardmove.Decode(),
                               diagCmd->sidemove.Decode(),
                               diagCmd->upmove.Decode() );
                }
            }
        }
    }

    DIAG_STAGE( "CreateMove:PollStatus" );
    // PaintTraverse only publishes atomic state; report it here, outside the
    // VGUI render lock and after the original command path has returned.
    SurfaceRenderer::PollStatus();

    if ( !g_pEngine || !g_pEntityList )
        return result;
    if ( !g_pEngine->IsInGame() || !g_pEngine->IsConnected() )
    {
        FakeDuck::Reset();
        DoubleTap::Reset();
        AutoPeek::Reset();
        DefensiveDT::Reset();
        PlayerList::ClearSession();
        LagCompensation::Reset();
        s_snapshotLocal = nullptr;
        g_pLocalPlayer = nullptr;
        EnginePrediction::ResetSession();
        return result;
    }

    const bool shifted = DoubleTap::IsShifting();
    // This snapshot is ~358 KiB. Never materialize a per-command value or
    // conditional temporary on the game's thread stack. Construct directly
    // in persistent storage on normal commands; synchronous DT extras reuse
    // enemy geometry and update the local command fields below.
    EntitySnapshot& snap = s_moveSnapshot;
    if (!shifted)
    {
        std::destroy_at(&s_moveSnapshot);
        std::construct_at(&s_moveSnapshot);
    }
    const int localIdx = g_pEngine->GetLocalPlayer();
    snap.localPlayerIndex = localIdx;
    snap.maxClients       = std::clamp(g_pEngine->GetMaxClients(), 0, 64);

    auto* local = localIdx >= 1 && localIdx <= snap.maxClients
        ? reinterpret_cast<C_BaseEntity*>(g_pEntityList->GetClientEntity(localIdx)) : nullptr;
    // InGame can become true before the local entity exists during signon.
    // Do not enter features/prediction with a missing or out-of-roster local.
    if (!local || localIdx < 1 || localIdx > snap.maxClients)
    {
        g_pLocalPlayer = nullptr;
        s_snapshotLocal = nullptr;
        DoubleTap::Reset();
        FakeDuck::Reset();
        AutoPeek::Reset();
        DefensiveDT::Reset();
        EnginePrediction::ResetSession();
        return result;
    }
    if (s_snapshotLocal && local != s_snapshotLocal)
        EnginePrediction::ResetSession();
    const int localTeam = local->GetTeamNum();
    g_pLocalPlayer = local;
    if (shifted && (!local || local != s_snapshotLocal))
    {
        DoubleTap::Reset();
        return result;
    }
    if ( local )
        snap.localOrigin = local->GetAbsOrigin();

    // Preserve the camera yaw before Triggerbot/Rage/AntiAim edit the command.
    // It belongs to the game-thread ESP snapshot, never to the render thread.
    auto** snapshotCommands = reinterpret_cast<CUserCmd**>(
        reinterpret_cast<uintptr_t>( thisptr ) + CINPUT_OFFSET_COMMANDS );
    if ( snapshotCommands && *snapshotCommands )
    {
        auto* snapshotCmd = &( *snapshotCommands )[ sequence_number % MULTIPLAYER_BACKUP ];
        if ( snapshotCmd->command_number == sequence_number )
        {
            snap.cmdTickCount = snapshotCmd->tick_count;
            snap.inputButtons = snapshotCmd->buttons;
            snap.cameraYaw = GetYaw( snapshotCmd );
            snap.cameraPitch = GetPitch( snapshotCmd );
            DIAG_STAGE( "CreateMove:dispatch(%d)", sequence_number );
            FeatureDispatcher::OnCreateMove( snapshotCmd, local );
        }
    }

    // The donor runs prediction/aimbot on generated commands too. Avoid N
    // SetupBones/record captures, NOT N combat decisions. Local movement,
    // recoil, native spread, weapon readiness and traces stay per-command.
    if (!shifted)
    {
        DIAG_STAGE( "CreateMove:snapshot(%d)", sequence_number );
        // --------------------------------------------------------------
        //  Anti-flash: keep the local player's flash state cleared every
        //  tick so the white overlay never builds up.
        // --------------------------------------------------------------
        if ( g_config.settings.misc.no_flash && local )
        {
            *(float*)( (uintptr_t)local + nFlashDurationOffset ) = 0.f;
            *(float*)( (uintptr_t)local + nFlashMaxAlphaOffset  ) = 0.f;
        }

        ThirdPerson::Run();

        for ( int i = 1; i <= snap.maxClients; ++i )
        {
            auto& ps = snap.players[i];
            ps.health    = 0;
            ps.alive     = false;

            if ( i == localIdx )
                continue;

            auto* entity = reinterpret_cast<C_BaseEntity*>( g_pEntityList->GetClientEntity( i ) );
            if ( !entity )
                continue;

            ps.entity = reinterpret_cast<void*>( entity );
            ps.health  = entity->GetHealth();
            ps.team    = entity->GetTeamNum();
            ps.dormant = *(bool*)( (uintptr_t)entity + 0x1F6 );
            ps.alive   = ps.health > 0 && *(BYTE*)( (uintptr_t)entity + 0xCF ) == 0;

            if ( ps.alive )
            {
                ps.is_scoped   = entity->IsScoped();
                ps.is_defusing = entity->IsDefusing();
                ps.is_walking  = entity->IsWalking();
                ps.has_defuser = entity->HasDefuser();
                ps.has_helmet  = entity->HasHelmet();
                ps.armor       = entity->GetArmor();
                ps.flags       = entity->GetFlags();
                ps.flash_duration  = entity->GetFlashDuration();
                ps.flash_max_alpha = entity->GetFlashMaxAlpha();

                const char* wName = entity->GetWeaponName();
                if ( wName )
                {
                    // Strip "weapon_" prefix
                    if ( strncmp( wName, "weapon_", 7 ) == 0 )
                        strncpy_s( ps.weapon_name, wName + 7, 31 );
                    else
                        strncpy_s( ps.weapon_name, wName, 31 );
                }

                // ----------------------------------------------------------
                //  BUG FIX: is_planting
                //
                //  The original code used:
                //    entity->IsInBombZone() && entity->GetProgressBarDuration() > 0
                //
                //  GetProgressBarDuration() reads m_iProgressBarDuration which is
                //  only populated for the LOCAL player; on remote players it is
                //  always 0, so the flag never fired.
                //
                //  Combine classname check, m_bStartedArming, and m_iProgressBarDuration.
                //  Checking classname prevents reading garbage data at 0xEC8 from non-C4 weapons.
                // ----------------------------------------------------------
                constexpr int TEAM_T = 2;
                ps.is_planting = false;
                if ( ps.team == TEAM_T && entity->IsInBombZone() )
                {
                    void* pWeapon = entity->GetActiveWeapon();
                    if ( pWeapon )
                    {
                        const char* szClass = (const char*)( (uintptr_t)pWeapon + nWeaponClassnameOffset );
                        if ( szClass && strstr( szClass, "c4" ) )
                        {
                            // Now we are sure it's a C4, we can safely read m_bStartedArming (0xEC8)
                            // Removed nProgress check as it's often 0 for remote players in this engine
                            ps.is_planting = *(bool*)( (uintptr_t)pWeapon + nIsPlantingOffset );
                        }
                    }
                }
            }

            // Skip same-team and dead players from the visible set
            if ( !ps.alive || ps.team == localTeam )
            {
                ps.alive = false;
                // Names are still captured for teammates (health>0) so the
                // playerlist menu shows the full server roster.
                if ( ps.health > 0 )
                {
                    player_info_t info{};
                    if ( g_pEngine->GetPlayerInfo( i, &info ) )
                        strcpy_s( ps.name, info.name );
                }
                continue;
            }

            ps.origin = entity->GetAbsOrigin();

            // Skeleton bones are captured as world positions; the render thread
            // projects them (and the box feet/head) every frame. SetupBones is
            // only safe here on the game thread.
            if ( ps.alive && !ps.dormant )
            {
                ps.simtime = entity->GetSimulationTime();
                LagCompensation::CopyNetworkState(i, reinterpret_cast<uintptr_t>(entity), ps.simtime, ps);
                CapturePlayerAnimationMetadata(reinterpret_cast<void*>(entity), ps);
                CaptureSkeletonBones( reinterpret_cast<void*>( entity ), ps );
            }

            player_info_t info{};
            if ( g_pEngine->GetPlayerInfo( i, &info ) )
                strcpy_s( ps.name, info.name );
            else
                ps.name[0] = '\0';
        }

        // Refresh the playerlist session roster (index -> nickname) before any
        // consumer (triggerbot, rage, visuals) evaluates per-player overrides.
        PlayerList::UpdateFromSnapshot( snap );
        s_snapshotLocal = local;
    }


    // ----------------------------------------------------------------
    //  Engine prediction window.
    //
    //  The server executes this command's movement BEFORE the weapon
    //  fires, so every fire-related feature below must evaluate against
    //  the one-tick-ahead state: predicted eye position for the aim
    //  angles, fire-tick curtime for the weapon cooldown gates, and the
    //  post-movement velocity for the inaccuracy cone. Native Update owns
    //  entity history restore/save and movement/weapon simulation. Preview
    //  attacks are suppressed; Finish invalidates the current preview before
    //  verified-command sync, allowing normal final execution on ordinary
    //  AND generated commands.
    // ----------------------------------------------------------------
    // Prepare return/air movement before predicting or selecting a shot.
    // On a NEW rage shot, begin return next command: moving back on the firing
    // command after HC would invalidate the eye used for that very shot.
    {
        auto** ppCommands = reinterpret_cast<CUserCmd**>(
            reinterpret_cast<uintptr_t>(thisptr) + CINPUT_OFFSET_COMMANDS);
        if (ppCommands && *ppCommands)
        {
            auto* cmd = &(*ppCommands)[sequence_number % MULTIPLAYER_BACKUP];
            if (cmd->command_number == sequence_number)
            {
                DoubleTap::PrepareCommand(cmd, local);
                if (g_config.settings.aimbot.enabled && g_config.settings.aimbot.rage)
                    AutoPeek::IgnoreAttack(cmd->command_number);
                AutoPeek::Run(cmd, local);
                AutoStrafe::Run(cmd, local);
                FakeDuck::Prepare(cmd, local);
                // Autostop owns movement before any prediction can mutate local
                // velocity. This same live-target path runs with prediction off.
                if (DoubleTap::CanRunAttackPipeline() && FakeLag::GameWindowUsable())
                    Aimbot::PrepareAutoStop(cmd, local, localTeam, snap);
            }
        }
    }

    DIAG_STAGE( "CreateMove:prediction(%d)", sequence_number );
    EnginePrediction::Start( thisptr, sequence_number, local );
    {
        auto** commands = reinterpret_cast<CUserCmd**>(
            reinterpret_cast<uintptr_t>(thisptr) + CINPUT_OFFSET_COMMANDS);
        if (commands && *commands)
        {
            auto* cmd = &(*commands)[sequence_number % MULTIPLAYER_BACKUP];
            if (cmd->command_number == sequence_number)
                FakeDuck::AfterPrediction(cmd, local);
        }
    }

    // Network poses/lag records cannot change inside this synchronous burst.
    // Local prediction and every attack gate CAN change and must run anew.
    if (!shifted) Aimbot::UpdateRecords(snap, localTeam);
    DIAG_STAGE( "CreateMove:combat(%d)", sequence_number );
    if ( DoubleTap::CanRunAttackPipeline() && FakeLag::GameWindowUsable() )
    {
        // Rage must see only the physical input captured in snap. Triggerbot
        // is a synthetic producer of IN_ATTACK and must not become a manual
        // fire edge for Rage's cooldown/HC gates.
        Aimbot::Run(thisptr, sequence_number, local, localTeam, snap);
        // Run triggerbot after Rage has finished reading and owning the
        // command. Its IN_ATTACK is then an independent final action rather
        // than provisional input that can leak into Ragebot::Run.
        Triggerbot::Run(thisptr, sequence_number, local, localTeam, snap);
    }

    // ----------------------------------------------------------------
    //  Final notification only. Existing return/air movement is already an
    //  input to prediction, including the independent live-velocity stop.
    //  New auto-peek return begins next command, not after validating this shot.
    // ----------------------------------------------------------------
    {
        auto** ppCommands = reinterpret_cast<CUserCmd**>(
            reinterpret_cast<uintptr_t>( thisptr ) + CINPUT_OFFSET_COMMANDS );
        if ( ppCommands && *ppCommands )
        {
            auto* cmd = &( *ppCommands )[ sequence_number % MULTIPLAYER_BACKUP ];
            if ( cmd->command_number == sequence_number )
            {
                // Notify only after rage passed its final eye/damage/HC gates.
                // R8 continues to trigger return from the real clip decrease.
                const bool manualAttack = (cmd->buttons & IN_ATTACK) != 0 &&
                    (snap.inputButtons & IN_ATTACK) != 0;
                if (Aimbot::HasCommittedRageShot(cmd->command_number) || manualAttack)
                {
                    void* weapon = local ? local->GetActiveWeapon() : nullptr;
                    const char* cls = weapon ? reinterpret_cast<const char*>(
                        reinterpret_cast<uintptr_t>(weapon) + nWeaponClassnameOffset) : nullptr;
                    const bool autoR8 = g_config.settings.aimbot.auto_revolver &&
                        cls && strstr(cls, "revolver");
                    if (!autoR8 && FakeLag::GameWindowUsable())
                        AutoPeek::OnShotCommitted(cmd->command_number);
                }
                // Movement was finalized before prediction; never apply a
                // second brake here or roll it back on a failed shot preview.
            }
        }
    }

    // Double tap must observe the real rage command before anti-aim replaces
    // its yaw. It records the first shot and arms a command shift if the weapon
    // cycle can fit inside the configured amount.
    {
        auto** ppCommands = reinterpret_cast<CUserCmd**>(
            reinterpret_cast<uintptr_t>( thisptr ) + CINPUT_OFFSET_COMMANDS );
        if ( ppCommands && *ppCommands )
        {
            auto* cmd = &( *ppCommands )[ sequence_number % MULTIPLAYER_BACKUP ];
            if ( cmd->command_number == sequence_number )
            {
                DoubleTap::OnCreateMove( cmd, local );
                // Defensive DT: если включён и враг открыл нас — шифтим
                // (запрос будет проигнорирован если обычный DT уже занят burst'ом)
                DefensiveDT::OnCreateMove( cmd, local,
                    snap.localPlayerIndex > 0 ? local->GetTeamNum() : 0,
                    snap.maxClients );
            }
        }
    }

    // Resolve this CL_Move's packet decision before anti-aim. Reading the old
    // s_shouldChoke value here used the previous command and shifted the
    // real/fake pair by one tick.
    DIAG_STAGE( "CreateMove:fakelag(%d)", sequence_number );
    FakeLag::Run();

    // Anti-aim runs after the rage movement pipeline so its movement correction
    // preserves the auto-stop / auto-peek direction in the final command.
    if ( FakeLag::GameWindowUsable() )
        AntiAim::Run( thisptr, sequence_number, local );

    // Preserve only the original arming shot. Follow-ups keep their own
    // freshly predicted combat angle and lag-comp tick.
    {
        auto** ppCommands = reinterpret_cast<CUserCmd**>(
            reinterpret_cast<uintptr_t>( thisptr ) + CINPUT_OFFSET_COMMANDS );
        if ( ppCommands && *ppCommands )
        {
            auto* cmd = &( *ppCommands )[ sequence_number % MULTIPLAYER_BACKUP ];
            if ( cmd->command_number == sequence_number )
                DoubleTap::FinalizeCommand( cmd );
        }
    }

    // Reference tickbase reconciliation + server clock sampling run once per
    // executed CreateMove; both are internally guarded no-ops when their
    // slots are not due.
    Exploits->UpdateServerClock( Exploits->GetServerTick( 0 ) );
    Exploits->NetUpdate();

    // Sample AFTER every movement/angle producer, immediately before the
    // verified-ring copy. A live report can now distinguish activation/native
    // binding failures from a later overwrite, rather than logging only the
    // provisional Rage command. No gameplay work is performed here.
    if ((sequence_number & 127) == 0 && g_config.settings.aimbot.enabled &&
        g_config.settings.aimbot.rage)
    {
        auto* finalCmd = Commands::CommandBuffer(thisptr).Find(sequence_number);
        if (finalCmd)
            DIAG_INFO("[movement-final] cmd=%d tick=%d native=%d reason=%s fwd=%.3f side=%.3f up=%.3f yaw=%.2f buttons=%X select=%d",
                finalCmd->command_number, finalCmd->tick_count,
                EnginePrediction::Reliable() ? 1 : 0, EnginePrediction::FailureReason(),
                finalCmd->forwardmove.Decode(), finalCmd->sidemove.Decode(),
                finalCmd->upmove.Decode(), finalCmd->viewangles_yaw.Decode(),
                finalCmd->buttons, finalCmd->weaponselect);
    }

    // Invalidate the attack-free native preview before final command sync.
    // The engine must execute final movement/angles/attack normally.
    EnginePrediction::Finish();

    // ----------------------------------------------------------------
    //  Sync verified command after aimbot modifies angles.
    //  Server receives these modified angles for the shot.
    // ----------------------------------------------------------------
    Commands::CommandBuffer(thisptr).Synchronize(sequence_number, oCRC, oKeyTranslation, oCrcScramble);

    if (!shifted)
    {
        std::lock_guard<std::mutex> lock( g_snapshotMutex );
        g_snapshotData = snap;
    }

    return result;
}

// ----------------------------------------------------------------
//  CInput::KeyButtons detour — bunny-hop
//
//  The raw oKeyButtons result carries IN_JUMP for whichever key the
//  player bound to +jump (any key, or a wheel impulse). Auto-hop
//  records that raw state, strips the bit and re-applies it only on
//  the ground tick so the re-jump fires exactly on landing. No
//  physical-key polling here on purpose: it would act as a phantom
//  extra bind and would keep hopping while the player types in chat,
//  because GetAsyncKeyState ignores the game's input focus.
// ----------------------------------------------------------------
using KeyButtonsFn = int( __fastcall* )( void* thisptr, int a2 );
static KeyButtonsFn oKeyButtons = nullptr;

static bool s_bhopJumpIntent = false;

bool Hooks::BhopJumpIntent()
{
    return s_bhopJumpIntent;
}

static int __fastcall KeyButtonsDetour( void* thisptr, int a2 )
{
    int buttons = oKeyButtons( thisptr, a2 );

    // Slot 1 is the +jump query. Its unmodified result IS the jump intent:
    // every bound key lands here, and the engine reports nothing while the
    // player is chatting or the game window lacks keyboard focus.
    if ( a2 == 1 )
        s_bhopJumpIntent = ( buttons & IN_JUMP ) != 0;

    if ( a2 == 1 && g_config.settings.misc.bhop &&
         g_pEntityList && g_pEngine &&
         g_pEngine->IsInGame() && g_pEngine->IsConnected() )
    {
        const bool jumpHeld = s_bhopJumpIntent;

        buttons &= ~IN_JUMP;
        if ( jumpHeld )
        {
            const int localIdx = g_pEngine->GetLocalPlayer();
            auto* local = reinterpret_cast<C_BaseEntity*>( g_pEntityList->GetClientEntity( localIdx ) );
            if ( local && ( local->GetFlags() & FL_ONGROUND ) )
                buttons |= IN_JUMP;
        }
    }

    return buttons;
}

// ----------------------------------------------------------------
//  IBaseClientDLL::FrameStageNotify detour.
//  Animation is handled by the verified C_CSPlayer update routine below;
//  FrameStageNotify must not contain a second guessed angle mirror.
// ----------------------------------------------------------------
using FrameStageNotifyFn = void( __fastcall* )( void* thisptr, int stage );
static FrameStageNotifyFn oFrameStageNotify = nullptr;
static void* s_frameStageTarget = nullptr;

static bool AaMirrorActive()
{
    const auto& aa = g_config.settings.misc.antiaim;
    if ( !aa.enabled || !g_pLocalPlayer )
        return false;

    // ThirdPerson::Run() resolves Always/Hold/Toggle once on the game thread.
    // Mirroring must consume that same state; a raw key check would desync the
    // local model when the new toggle mode is used.
    if ( !ThirdPerson::IsActive() )
        return false;

    // Only overwrite the pose while alive; dead players keep their corpse pose
    return *(BYTE*)( (uintptr_t)g_pLocalPlayer + nLifeStateOffset ) == 0;
}

static void __fastcall FrameStageNotifyDetour( void* thisptr, int stage )
{
    static std::atomic<bool> s_first{ false };
    if ( !s_first.exchange( true ) )
        DIAG_INFO( "FrameStageNotify: first call (stage=%d)", stage );
    DIAG_STAGE( "FrameStageNotify:%d", stage );
    DIAG_HEARTBEAT( "FrameStageNotify" );
    // Never branch on the detour body before the original is known: a
    // trampoline that was never created (MH_CreateHook failed, or the hook
    // was torn down by Hooks::Shutdown) would be a null call inside the
    // engine's own frame stage.
    if ( !oFrameStageNotify )
        return;

    oFrameStageNotify( thisptr, stage );

    if (stage == FRAME_NET_UPDATE_END)
    {
        DIAG_STAGE( "FrameStageNotify:networkTimelines" );
        CaptureNetworkTimelines();
    }

    // Projection is deliberately kept in the established frame-stage path.
    // PaintTraverse is a narrow liveness callback only; it must not run D3D,
    // ImGui, or World-to-Screen work under the VGUI paint lock.
    if ( stage == FRAME_RENDER_END )
    {
        DIAG_STAGE( "FrameStageNotify:ProjectFrame" );
        Visuals::ProjectFrame();
    }
}

// ----------------------------------------------------------------
//  CCSPlayerAnimState::Update detour — keeps the real anti-aim pose on the
//  local third-person model. Fake chams draw the published fake side using a
//  separate transformed bone buffer and never mutate this animstate.
//
//  Supplied client.dll (0x6AFA3D49) proof:
//    C_CSPlayer::UpdateClientAnimState = client+0x311D10 (vtable slot 265)
//      - remote branch:
//          xmm2 = m_angEye[0] (+0x8614) + m_angAimPunch[0] (+0x8620)
//          xmm1 = m_angEye[1] (+0x8618) + m_angAimPunch[1] (+0x8624)
//          rcx  = [player + 0x8450]  (the C_CSPlayerAnimState pointer)
//          call client+0x34BE20
//      - local branch: same call, but the eye angles come from the live view
//        (vtable +0x4A0) instead of m_angEye. That is exactly why the local
//        model always faced the real camera yaw and why writing m_angRotation
//        (+0x52C) never fixed it: C_BasePlayer renders with its eye angles.
//
//    CCSPlayerAnimState::Update = client+0x34BE20
//      void __fastcall(animstate, float eyeYaw, float eyePitch, uint64 a4)
//      prologue: 44 88 4C 24 20 57 48 83 EC 60 0F 29 74 24 50 48 ...
//      animstate + 0x58 = owning player (assigned in sub_18034B640).
//
//  Overriding the two float arguments here feeds the model the real/choked
//  pose without touching prediction, user commands or networked eye angles.
// ----------------------------------------------------------------
using AnimStateUpdateFn = void( __fastcall* )( void* animstate, float eyeYaw,
                                               float eyePitch, uint64_t a4 );
static AnimStateUpdateFn oAnimStateUpdate = nullptr;
static void* s_animStateUpdateTarget = nullptr;

// C_CSPlayer::m_pAnimState — read directly in sub_180311D10 for both the local
// and the remote branch, so it is the authoritative owner check.
static constexpr uintptr_t kPlayerAnimStateOffset = 0x8450;

static bool IsLocalAnimState( void* animstate )
{
    if ( !animstate || !g_pLocalPlayer )
        return false;
    __try
    {
        return *reinterpret_cast<void**>(
            reinterpret_cast<uintptr_t>( g_pLocalPlayer ) + kPlayerAnimStateOffset ) == animstate;
    }
    __except ( EXCEPTION_EXECUTE_HANDLER )
    {
        return false;
    }
}

static void __fastcall AnimStateUpdateDetour( void* animstate, float eyeYaw,
                                              float eyePitch, uint64_t a4 )
{
    if ( !oAnimStateUpdate )
        return;

    AntiAim::PoseSnapshot pose{};
    if ( AaMirrorActive() && IsLocalAnimState( animstate ) &&
         AntiAim::GetPoseSnapshot( pose ) )
    {
        static std::atomic<bool> s_logged{ false };
        if ( !s_logged.exchange( true ) )
            DIAG_INFO( "AnimState: real pose yaw=%.2f pitch=%.2f fake=%.2f (native %.2f/%.2f)",
                        pose.realYaw, pose.realPitch, pose.fakeYaw, eyeYaw, eyePitch );
        eyeYaw   = pose.realYaw;
        eyePitch = pose.realPitch;
    }

    oAnimStateUpdate( animstate, eyeYaw, eyePitch, a4 );
}

// ----------------------------------------------------------------
//  CHudScope::Paint detour (client.dll + 0x383380 = sub_180383380,
//  CHudScope vtable slot 132). When scoped, the HUD draws the black
//  scope overlay (scope_lens fullscreen texture with a circular hole
//  + scope_arc rim + crosshair lines + black corner bars). Returning
//  early removes the overlay entirely while keeping the zoom FOV
//  applied by the view renderer. The crosshair lines are then drawn
//  by our own renderer (see FeatureDispatcher::OnRender) so the
//  crosshair survives without the black frame.
//
//  The old 0x2C9C80 RVA is a CLoadingDiscPanel constructor in this
//  build; hooking it never touched the scope overlay.
// ----------------------------------------------------------------
using HudScopePaintFn = void( __fastcall* )( void* hudScope );
static HudScopePaintFn oHudScopePaint = nullptr;

static void __fastcall HudScopePaintDetour( void* hudScope )
{
    if ( !g_config.settings.misc.remove_scope_overlay )
        oHudScopePaint( hudScope );
}

// ----------------------------------------------------------------
//  C_BasePlayer::GetFOV detour (client.dll + 0x1ADDA0 =
//  sub_1801ADDA0, vtable off_1807A20F0 slot 283 / +2264). This is
//  the function that computes the FOV used for the 3D view: convar
//  "fov" -> weapon FOV -> GetDefaultFOV (networked m_iFOV at 0x16A4,
//  which the server sets to the zoom value e.g. 20/10/55 while
//  scoped), with zoom smoothing. Overriding its result while scoped
//  lets us change the scope zoom level client-side.
//
//  The old 0x1ADB60 RVA is a vtex/TGA helper in this build, so the
//  previous hook never ran on scoped view setup.
// ----------------------------------------------------------------
using GetFOVFn = float( __fastcall* )( void* player );
static GetFOVFn oGetFOV = nullptr;

static float __fastcall GetFOVDetour( void* player )
{
    const float result = oGetFOV( player );

    const float scopeFov = g_config.settings.misc.scope_fov;
    if ( scopeFov <= 0.f || player != g_pLocalPlayer )
        return result;

    auto* local = reinterpret_cast<SDK::C_BaseEntity*>( player );
    if ( !local || !local->IsScoped() )
        return result;

    // The native GetFOV (sub_1801ADDA0) keeps the interpolated zoom in
    // player+0x1694 and reuses it on later calls. Returning the override
    // alone leaves that cache at the original zoom (e.g. 20), so the next
    // native call immediately drifts back. Update the cache to the same
    // value we return; this is the field the scope Paint code reads for
    // its line offsets as well.
    __try
    {
        *reinterpret_cast<int*>( (uintptr_t)player + 0x1694 ) = (int)scopeFov;
    }
    __except ( EXCEPTION_EXECUTE_HANDLER )
    {
    }

    return scopeFov;
}

// ----------------------------------------------------------------
//  Hook lifecycle
// ----------------------------------------------------------------
// Wraps MinHook with a stage marker and an explicit log line so a failure
// points at the exact RVA that no longer matches after a game update.
static bool InstallTrackedHook( const char* name, void* target, void* detour,
                                void** original, bool required )
{
    DIAG_STAGE( "hook:%s", name );

    if ( !target )
    {
        DIAG_ERROR( "hook %-20s: target is null", name );
        return !required;
    }

    const MH_STATUS createStatus = MH_CreateHook( target, detour, original );
    if ( createStatus != MH_OK )
    {
        DIAG_ERROR( "hook %-20s: MH_CreateHook target=%p failed status=%d",
                    name, target, static_cast<int>( createStatus ) );
        return !required;
    }

    const MH_STATUS enableStatus = MH_EnableHook( target );
    if ( enableStatus != MH_OK )
    {
        DIAG_ERROR( "hook %-20s: MH_EnableHook target=%p failed status=%d",
                    name, target, static_cast<int>( enableStatus ) );
        MH_RemoveHook( target );
        if ( original ) *original = nullptr;
        return !required;
    }

    DIAG_INFO( "hook %-20s: OK target=%p original=%p", name, target,
               original ? *original : nullptr );
    return true;
}

// Never patch a function whose prologue no longer matches the build these
// RVAs were reversed from. A stale RVA must fail closed, not corrupt .text.
static bool MatchesBytes( const void* target, const uint8_t* expected, size_t count )
{
    return target && std::memcmp( target, expected, count ) == 0;
}

// SEH helper kept out of functions that own C++ objects with destructors (MSVC C2712).
static void* ResolveClientVtableSlot( void* inst, int slot )
{
    if ( !inst || slot < 0 )
        return nullptr;

    __try
    {
        void** vtab = *reinterpret_cast<void***>( inst );
        if ( !vtab )
            return nullptr;
        return vtab[slot];
    }
    __except ( EXCEPTION_EXECUTE_HANDLER )
    {
        return nullptr;
    }
}

bool Hooks::Init()
{
    DIAG_INFO( "Hooks::Init: begin" );
    Core::Diag::LogModuleBuild( "client.dll" );

    const uintptr_t clientBase = (uintptr_t)GetModuleHandleA( "client.dll" );
    if ( !clientBase )
    {
        DIAG_ERROR( "Hooks::Init: client.dll is not loaded" );
        return false;
    }
    DIAG_INFO( "Hooks::Init: clientBase=%p", reinterpret_cast<void*>( clientBase ) );

    // Init native CRC / verified-copy / scramble function pointers (build-specific RVAs).
    oCRC            = reinterpret_cast<CUserCmdCRC_t>( clientBase + SDK::Build::Commands::Crc );
    oKeyTranslation = reinterpret_cast<KeyTranslationCopy_t>( clientBase + SDK::Build::Commands::VerifiedCopy );
    oCrcScramble    = reinterpret_cast<CrcScramble_t>( clientBase + SDK::Build::Commands::CrcScramble );
    DIAG_INFO( "Hooks::Init: crc=%p (+0x%X) verifiedCopy=%p (+0x%X) crcScramble=%p (+0x%X) lastUserCmd=+0x%X",
               oCRC, static_cast<unsigned>( SDK::Build::Commands::Crc ),
               oKeyTranslation, static_cast<unsigned>( SDK::Build::Commands::VerifiedCopy ),
               oCrcScramble, static_cast<unsigned>( SDK::Build::Commands::CrcScramble ),
               static_cast<unsigned>( SDK::Build::Commands::LastUserCmd ) );

    // Hook CInput virtuals / engine helpers by reversed client.dll RVAs.
    // CInput vtable (off_1807DB798): slot 3 CreateMove = 0x264570,
    // slot 2 GetButtonBits/KeyButtons = 0x264D00.
    // CPrediction vtable[17] is the current RunCommand implementation.
    void* createMove  = (void*)( clientBase + 0x264570 );
    void* keyButtons  = (void*)( clientBase + 0x264D00 );
    void* runCommand  = (void*)( clientBase + SDK::Build::Prediction::RunCommand );

    // Prologue fingerprints from this exact client build. If the game was
    // updated again, fail closed instead of patching an unrelated function.
    static constexpr uint8_t kCreateMovePrologue[] = {
        0x48,0x8B,0xC4,0x48,0x89,0x58,0x18,0x89,0x50,0x10,0x55,0x56,0x57,0x41,0x54,0x41
    };
    static constexpr uint8_t kKeyButtonsPrologue[] = {
        0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20,0x44,0x8B,0x15
    };
    static constexpr uint8_t kForwardWriterPrologue[] = {
        0x48,0x89,0x74,0x24,0x18,0x57,0x48,0x83,0xEC,0x60,0x48,0x8B,0x01,0x48,0x8B,0xFA
    };
    static constexpr uint8_t kSideWriterPrologue[] = {
        0x48,0x89,0x74,0x24,0x18,0x57,0x48,0x83,0xEC,0x60,0x48,0x8B,0x01,0x48,0x8B,0xF2
    };
    static constexpr uint8_t kUpWriterPrologue[] = {
        0x48,0x89,0x5C,0x24,0x10,0x48,0x89,0x74,0x24,0x18,0x57,0x48,0x83,0xEC,0x20,0x48
    };
    static constexpr uint8_t kRunCommandPrologue[] = {
        0x48,0x8B,0xC4,0x56,0x48,0x81,0xEC,0x90,
        0x00,0x00,0x00,0x48,0x89,0x58,0x08,0x48
    };

    oWriteForwardMove = MatchesBytes( (void*)( clientBase + 0x263D90 ),
        kForwardWriterPrologue, sizeof( kForwardWriterPrologue ) )
        ? reinterpret_cast<MoveWriterFn>( clientBase + 0x263D90 ) : nullptr;
    oWriteSideMove = MatchesBytes( (void*)( clientBase + 0x263A40 ),
        kSideWriterPrologue, sizeof( kSideWriterPrologue ) )
        ? reinterpret_cast<MoveWriterFn>( clientBase + 0x263A40 ) : nullptr;
    oWriteUpMove = MatchesBytes( (void*)( clientBase + 0x263CE0 ),
        kUpWriterPrologue, sizeof( kUpWriterPrologue ) )
        ? reinterpret_cast<MoveWriterFn>( clientBase + 0x263CE0 ) : nullptr;
    DIAG_INFO( "native move writers: forward=%p side=%p up=%p",
               reinterpret_cast<void*>( oWriteForwardMove ),
               reinterpret_cast<void*>( oWriteSideMove ),
               reinterpret_cast<void*>( oWriteUpMove ) );

    bool criticalOk = true;

    if ( !MatchesBytes( createMove, kCreateMovePrologue, sizeof( kCreateMovePrologue ) ) )
    {
        DIAG_ERROR( "Hooks::Init: CreateMove prologue mismatch at client+0x264570 - refusing to hook" );
        criticalOk = false;
    }
    else if ( !InstallTrackedHook( "CInput::CreateMove", createMove,
                                   &CreateMoveDetour, (void**)&oCreateMove, true ) )
    {
        DIAG_ERROR( "Hooks::Init: CreateMove hook failed (hardcoded RVA likely outdated after update)" );
        criticalOk = false;
    }
    if ( !MatchesBytes( keyButtons, kKeyButtonsPrologue, sizeof( kKeyButtonsPrologue ) ) )
    {
        DIAG_ERROR( "Hooks::Init: KeyButtons prologue mismatch at client+0x264D00 - refusing to hook" );
        criticalOk = false;
    }
    else if ( !InstallTrackedHook( "CInput::KeyButtons", keyButtons,
                                   &KeyButtonsDetour, (void**)&oKeyButtons, true ) )
    {
        DIAG_ERROR( "Hooks::Init: KeyButtons hook failed (hardcoded RVA likely outdated after update)" );
        criticalOk = false;
    }

    if ( !MatchesBytes( runCommand, kRunCommandPrologue, sizeof( kRunCommandPrologue ) ) )
    {
        DIAG_ERROR( "hook CPrediction::RunCommand: prologue mismatch at client+0x%X",
                    static_cast<unsigned>( SDK::Build::Prediction::RunCommand ) );
    }
    else if ( InstallTrackedHook( "CPrediction::RunCommand", runCommand,
                                  &RunCommandDetour, (void**)&oRunCommand, false ) )
    {
        s_runCommandTarget = runCommand;
    }

    // Verified engine+0x90F20 uses slot 35, not the old slot 36. Resolve
    // the same interface instance the engine invokes, not a donor layout.
    DIAG_STAGE( "hook:FrameStageNotify" );
    s_frameStageTarget = LagCompensation::FrameStageTarget();
    if ( !s_frameStageTarget && SDK::g_pClient )
    {
        s_frameStageTarget = ResolveClientVtableSlot( SDK::g_pClient, 35 );
        if ( s_frameStageTarget )
            DIAG_INFO( "hook FrameStageNotify: resolved via IBaseClientDLL vtable[35]=%p", s_frameStageTarget );
    }
    if ( s_frameStageTarget )
    {
        if ( !InstallTrackedHook( "IBaseClientDLL::FrameStageNotify", s_frameStageTarget,
                                  &FrameStageNotifyDetour, (void**)&oFrameStageNotify, false ) )
        {
            oFrameStageNotify = nullptr;
            s_frameStageTarget = nullptr;
        }
    }
    else
    {
        DIAG_ERROR( "hook FrameStageNotify: target could not be resolved" );
    }

    // Hook the routine that actually decides the local model's yaw/pitch.
    // The old client+0x30FD60 mirror aimed at m_angRotation, which C_BasePlayer
    // does not use for render angles; client+0x34BE20 is the single point where
    // eye yaw/pitch enter the animation state for every player.
    void* animStateUpdate = (void*)( clientBase + 0x34BE20 );
    static constexpr uint8_t kAnimStateUpdatePrologue[] = {
        0x44,0x88,0x4C,0x24,0x20,0x57,0x48,0x83,
        0xEC,0x60,0x0F,0x29,0x74,0x24,0x50,0x48
    };
    if ( !MatchesBytes( animStateUpdate, kAnimStateUpdatePrologue,
                        sizeof( kAnimStateUpdatePrologue ) ) )
    {
        DIAG_ERROR( "hook CCSPlayerAnimState::Update: prologue mismatch at client+0x34BE20 - refusing to hook" );
    }
    else if ( InstallTrackedHook( "CCSPlayerAnimState::Update", animStateUpdate,
                                   &AnimStateUpdateDetour,
                                   (void**)&oAnimStateUpdate, false ) )
    {
        s_animStateUpdateTarget = animStateUpdate;
    }

    // Hook CHudScope::Paint (sub_180383380, CHudScope vtable slot 132).
    // The old 0x382FC0/0x2C9C80 RVAs are unrelated functions in this build.
    void* hudScopePaint = (void*)( clientBase + 0x383380 );
    static constexpr uint8_t kHudScopePaintPrologue[] = {
        0x40,0x55,0x57,0x41,0x56,0x48,0x8D,0x6C,0x24,0xB9,
        0x48,0x81,0xEC,0xF0,0x00,0x00,0x00
    };
    if ( !MatchesBytes( hudScopePaint, kHudScopePaintPrologue,
                        sizeof( kHudScopePaintPrologue ) ) )
    {
        DIAG_ERROR( "hook CHudScope::Paint: prologue mismatch at client+0x383380 - refusing to hook" );
    }
    else
    {
        InstallTrackedHook( "CHudScope::Paint", hudScopePaint,
                            &HudScopePaintDetour, (void**)&oHudScopePaint, false );
    }

    // Hook C_BasePlayer::GetFOV (sub_1801ADDA0, vtable slot 283).
    // The old 0x1ADB60/0x12AD60 RVAs are unrelated helpers in this build.
    void* getFOV = (void*)( clientBase + 0x1ADDA0 );
    static constexpr uint8_t kGetFOVPrologue[] = {
        0x40,0x53,0x48,0x83,0xEC,0x40,0x48,0x8B,0xD9,
        0x0F,0x29,0x7C,0x24,0x20,0x48,0x8B,0x0D,0x23,0x85,0xBD,0x06
    };
    if ( !MatchesBytes( getFOV, kGetFOVPrologue, sizeof( kGetFOVPrologue ) ) )
    {
        DIAG_ERROR( "hook C_BasePlayer::GetFOV: prologue mismatch at client+0x1ADDA0 - refusing to hook" );
    }
    else
    {
        InstallTrackedHook( "C_BasePlayer::GetFOV", getFOV,
                            &GetFOVDetour, (void**)&oGetFOV, false );
    }

    {
        DIAG_STAGE( "init:Chams" );
        Chams::Init();
    }
    {
        DIAG_STAGE( "init:FakeLag" );
        FakeLag::HookClMove();
    }
    {
        DIAG_STAGE( "init:DoubleTap" );
        DoubleTap::Init();
    }

    // Verify/patch the registered thirdperson command flags. Runtime camera
    // transitions use the verified native thirdperson/firstperson callbacks;
    // no guessed camera RVA is called here.
    {
        DIAG_STAGE( "init:ThirdPerson" );
        ThirdPerson::Init();
    }
    {
        DIAG_STAGE( "init:KillSay" );
        KillSay::Init();
    }
    {
        DIAG_STAGE( "init:EventLog" );
        EventLog::Init();
    }
    {
        DIAG_STAGE( "init:VoiceKill" );
        VoiceKill::Init();
    }
    {
        DIAG_STAGE( "init:NoSmoke" );
        NoSmoke::Init();
    }

    // Native VGUI test hook. A failure is non-fatal: all existing hooks stay
    // active and the console explains whether the verified panel was found.
    {
        DIAG_STAGE( "init:SurfaceRenderer" );
        SurfaceRenderer::Init();
    }

    if ( !criticalOk )
        DIAG_WARN( "Hooks::Init: completed with critical hook failures (game update likely changed RVAs; see csso_diag.log)" );
    else
        DIAG_INFO( "Hooks::Init: complete" );
    return criticalOk;
}

void Hooks::Shutdown()
{
    // Remove the vgui2 hook before the global MinHook teardown in EntryPoint.
    SurfaceRenderer::Shutdown();
    FakeLag::UnhookClMove();
    DoubleTap::Shutdown();
    ThirdPerson::Shutdown();
    ClanTag::Shutdown();
    VoiceKill::Shutdown();
    NoSmoke::Shutdown();
    KillSay::Shutdown();
    EventLog::Shutdown();
    Chams::Shutdown();

    const uintptr_t clientBase = (uintptr_t)GetModuleHandleA( "client.dll" );

    if (s_frameStageTarget)
    {
        MH_DisableHook(s_frameStageTarget);
        MH_RemoveHook(s_frameStageTarget);
        s_frameStageTarget = nullptr;
        oFrameStageNotify = nullptr;
    }
    LagCompensation::Reset();

    if ( s_animStateUpdateTarget )
    {
        MH_DisableHook( s_animStateUpdateTarget );
        MH_RemoveHook( s_animStateUpdateTarget );
        s_animStateUpdateTarget = nullptr;
        oAnimStateUpdate = nullptr;
    }

    if ( oHudScopePaint )
    {
        MH_DisableHook( (void*)( clientBase + 0x383380 ) );
        MH_RemoveHook ( (void*)( clientBase + 0x383380 ) );
        oHudScopePaint = nullptr;
    }

    if ( oGetFOV )
    {
        MH_DisableHook( (void*)( clientBase + 0x1ADDA0 ) );
        MH_RemoveHook ( (void*)( clientBase + 0x1ADDA0 ) );
        oGetFOV = nullptr;
    }

    if ( oCreateMove )
    {
        MH_DisableHook( (void*)( clientBase + 0x264570 ) );
        MH_RemoveHook ( (void*)( clientBase + 0x264570 ) );
        oCreateMove = nullptr;
    }

    if ( oKeyButtons )
    {
        MH_DisableHook( (void*)( clientBase + 0x264D00 ) );
        MH_RemoveHook ( (void*)( clientBase + 0x264D00 ) );
        oKeyButtons = nullptr;
    }

    if ( s_runCommandTarget )
    {
        MH_DisableHook( s_runCommandTarget );
        MH_RemoveHook( s_runCommandTarget );
        s_runCommandTarget = nullptr;
        oRunCommand = nullptr;
    }
}
