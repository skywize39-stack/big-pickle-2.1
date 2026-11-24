#include "ui/binds/KeyBinds.hpp"
#include "features/combat/antiaim/AntiAim.hpp"
#include "sdk/SDK.hpp"
#include "config/Config.hpp"
#include "features/networking/fakelag/FakeLag.hpp"
#include "features/networking/fakeduck/FakeDuck.hpp"
#include "features/networking/doubletap/DoubleTap.hpp"
#include "render/surface/SurfaceRenderer.hpp"

#include <imgui.h>
#include <Windows.h>
#include <atomic>
#include <cmath>
#include <cstring>

using namespace SDK;

// ============================================================
//  AntiAim.cpp
//
//  Runs after Aimbot, before the CRC sync, so the server-side
//  verified cmd carries the anti-aim angles.
//
//  Real/fake split:
//    - real yaw is written to commands held by CL_Move
//    - fake yaw is written to the command that releases the batch
//    - normal FakeLag/FakeDuck cadence is reused when available
//    - otherwise FakeLag supplies a minimal one-command choke cadence
//
//  Yaw (Menu::Combo zero-based): 0=backward, 1=left, 2=right,
//  3=jitter, 4=spin, 5=backward-jitter.
//  Pitch (Menu::Combo zero-based): 0=down 89, 1=up 89, 2=zero.
// ============================================================

namespace
{
    static bool s_freestandToggleActive = false;
    static bool s_freestandKeyWasDown = false;
    static int  s_freestandBoundKey = 0;
    static int  s_freestandBoundMode = -1;

    // Jitter phase counter — counts APPLIED send ticks only (choked ticks
    // never advance it), so the alternation the enemy server observes stays
    // strict regardless of the fakelag pattern.
    static unsigned s_jitterAppliedTicks = 0;
    static bool     s_fakeJitterRight    = false;

    // CreateMove writes these while the animation/model-render paths can read
    // them on another engine thread. Atomic fields plus a small sequence lock
    // keep one coherent real/fake pair without taking a render-thread mutex.
    static std::atomic<unsigned> s_poseSequence{ 0 };
    static std::atomic<float>    s_poseRealYaw{ 0.f };
    static std::atomic<float>    s_poseRealPitch{ 0.f };
    static std::atomic<float>    s_poseFakeYaw{ 0.f };
    static std::atomic<float>    s_poseFakePitch{ 0.f };
    static std::atomic<bool>     s_poseFakeValid{ false };
    static std::atomic<bool>     s_poseActive{ false };

    static void PublishPose( float realYaw, float realPitch,
                             float fakeYaw, float fakePitch, bool fakeValid )
    {
        s_poseSequence.fetch_add( 1, std::memory_order_acq_rel ); // odd: writer active
        s_poseRealYaw.store( realYaw, std::memory_order_relaxed );
        s_poseRealPitch.store( realPitch, std::memory_order_relaxed );
        s_poseFakeYaw.store( fakeYaw, std::memory_order_relaxed );
        s_poseFakePitch.store( fakePitch, std::memory_order_relaxed );
        s_poseFakeValid.store( fakeValid, std::memory_order_relaxed );
        s_poseActive.store( true, std::memory_order_relaxed );
        s_poseSequence.fetch_add( 1, std::memory_order_release ); // even: published
    }

    static void InvalidatePose()
    {
        s_poseSequence.fetch_add( 1, std::memory_order_acq_rel );
        s_poseActive.store( false, std::memory_order_relaxed );
        s_poseFakeValid.store( false, std::memory_order_relaxed );
        s_poseSequence.fetch_add( 1, std::memory_order_release );
    }

    // Deterministic per-phase hash -> uniform float in [-1, +1]. The angles
    // are sent to the server anyway, so determinism is only needed to keep
    // one phase stable across its whole duration.
    static float JitterRandomPhaseFloat( unsigned phase )
    {
        uint32_t h = phase * 2654435761u + 0x9E3779B9u;
        h ^= h >> 16; h *= 2246822519u;
        h ^= h >> 13; h *= 3266489917u;
        h ^= h >> 16;
        return ( static_cast<float>( h & 0xFFFFu ) / 65535.f ) * 2.f - 1.f;
    }

    static float NormalizeYaw( float yaw )
    {
        while ( yaw > 180.f )  yaw -= 360.f;
        while ( yaw < -180.f ) yaw += 360.f;
        return yaw;
    }

    static float ResolveFakeYaw( const cfg::antiaim_t& aa, float realYaw )
    {
        const float configured = std::isfinite( aa.fake_yaw_offset )
            ? aa.fake_yaw_offset : 90.f;
        const float amount = configured < 1.f ? 1.f
                           : ( configured > 180.f ? 180.f : configured );
        switch ( aa.fake_yaw_mode )
        {
        case 1:  return NormalizeYaw( realYaw - amount );                 // Right
        case 2:  return NormalizeYaw( realYaw + ( s_fakeJitterRight
                                                   ? amount : -amount ) ); // Jitter
        case 3:  return NormalizeYaw( realYaw + 180.f );                  // Opposite
        default: return NormalizeYaw( realYaw + amount );                 // Left
        }
    }

    static void InitTraceRay( Ray_t& ray, const Vec3& start, const Vec3& end )
    {
        memset( &ray, 0, sizeof( ray ) );
        ray.m_Start = start;
        ray.m_Delta = end - start;
        ray.m_IsRay = true;
        ray.m_IsSwept = true;
    }

    static float ShoulderTraceFraction( IEngineTrace* engine, void* skipEntity,
                                        const Vec3& start, const Vec3& end )
    {
        if ( !engine )
            return 1.f;
        Ray_t ray{};
        InitTraceRay( ray, start, end );
        CGameTrace trace{};
        CTraceFilterSimple filter( skipEntity );
        engine->TraceRay( ray, MASK_SHOT_HULL, &filter, &trace );
        return trace.fraction < 0.f ? 0.f : ( trace.fraction > 1.f ? 1.f : trace.fraction );
    }

    static bool IsFreestandBindActive( const cfg::antiaim_t& aa )
    {
        return aa.freestand_on_key &&
            Binds::Active( "freestand", aa.freestand_key, aa.freestand_key_mode, "Freestanding" );
    }

    static constexpr float kPi = 3.14159265f;
    static constexpr float kDeg2Rad = kPi / 180.f;

    static Vec3 YawDir( float yawDeg )
    {
        const float r = yawDeg * kDeg2Rad;
        return { cosf( r ), sinf( r ), 0.f };
    }

    // At-targets target selection.
    //
    //  * Every live, non-dormant enemy is a candidate — all 360 degrees.
    //    (The old ">90 deg behind -> skip" rule made the base yaw fall
    //    back to the camera whenever you turned away from the enemy, so
    //    the AA suddenly showed him your head; facing away from a target
    //    behind you is exactly what "at targets" must do.)
    //  * Score = yaw FOV from the crosshair; ties are broken by distance.
    //  * Hysteresis: the current target is kept until another enemy is
    //    better by more than kSwitchFov degrees, so two enemies near the
    //    crosshair do not flip the base yaw every tick.
    static int s_atTargetIndex = 0;

    static bool IsValidAtTarget( C_BaseEntity* local, C_BaseEntity* e, int localTeam )
    {
        return e && e != local && !SurfaceRenderer::IsEntityDormant( e ) &&
               e->GetTeamNum() != localTeam && e->GetTeamNum() > 1 &&
               e->GetHealth() > 0 && e->GetLifeState() == 0;
    }

    static C_BaseEntity* FindTarget( C_BaseEntity* local, float viewYaw, float viewPitch )
    {
        ( void )viewPitch;   // yaw-only selection: pitch sign is inverted in this build
        if ( !local || !g_pEngine || !g_pEntityList )
        {
            s_atTargetIndex = 0;
            return nullptr;
        }
        constexpr float kSwitchFov = 15.f;

        const int localTeam  = local->GetTeamNum();
        const int maxClients = g_pEngine->GetMaxClients() < 65 ? g_pEngine->GetMaxClients() : 64;
        const Vec3 org = local->GetAbsOrigin();

        auto Score = [&]( C_BaseEntity* e, float& fovOut, float& distOut )
        {
            const Vec3 d = e->GetAbsOrigin() - org;
            const float yaw = atan2f( d.y, d.x ) / kDeg2Rad;
            fovOut  = fabsf( NormalizeYaw( yaw - viewYaw ) );
            distOut = sqrtf( d.x * d.x + d.y * d.y + d.z * d.z );
        };

        int   bestIdx = 0;
        float bestFov = 1e9f, bestDist = 1e9f;
        float curFov = 1e9f, curDist = 1e9f;
        bool  curValid = false;

        for ( int i = 1; i <= maxClients; ++i )
        {
            auto* e = reinterpret_cast<C_BaseEntity*>( g_pEntityList->GetClientEntity( i ) );
            if ( !IsValidAtTarget( local, e, localTeam ) )
                continue;
            float fov, dist;
            Score( e, fov, dist );
            if ( i == s_atTargetIndex )
            {
                curValid = true;
                curFov = fov;
                curDist = dist;
            }
            if ( fov < bestFov - 1.f || ( fabsf( fov - bestFov ) <= 1.f && dist < bestDist ) )
            {
                bestFov = fov;
                bestDist = dist;
                bestIdx = i;
            }
        }

        if ( curValid && bestIdx != s_atTargetIndex && curFov <= bestFov + kSwitchFov )
            bestIdx = s_atTargetIndex;   // keep the current target (hysteresis)
        ( void )curDist;

        s_atTargetIndex = bestIdx;
        return bestIdx ? reinterpret_cast<C_BaseEntity*>( g_pEntityList->GetClientEntity( bestIdx ) )
                       : nullptr;
    }

    static float AtTargetYaw( C_BaseEntity* local, C_BaseEntity* target )
    {
        const Vec3 d = target->GetAbsOrigin() - local->GetAbsOrigin();
        return atan2f( d.y, d.x ) / kDeg2Rad;
    }

    // ------------------------------------------------------------------
    //  Freestanding — "auto direction" as done in public rage bases
    //  (supremacy / onetap-style):
    //
    //   1. candidates: back (at+180), left (at+90), right (at-90)
    //   2. for each, estimate our head position: eye + dir * 32
    //   3. walk the line enemy-eye -> head and measure how many units of
    //      solid (MASK_SHOT_HULL) a bullet would have to go through.
    //      Solid close to OUR head counts more (x1.25 / x1.25 / x2),
    //      because that is the wall that actually covers the head.
    //   4. pick the candidate with the most "penetrated distance".
    //      No solid anywhere -> back.
    //
    //  The engine has no exposed GetPointContents here, so the walk is
    //  done with TraceRay: jump to the next wall with one trace, then
    //  step through it in 4u point tests (startsolid) to get thickness.
    //  ~10-30 traces per candidate instead of hundreds.
    //
    //  Hysteresis: a new side must beat the current one clearly and the
    //  choice is held >= 150 ms, so the head doesn't flicker sides.
    // ------------------------------------------------------------------
    static constexpr float kFsRange = 32.f;
    static constexpr float kFsStep  = 4.f;

    static bool PointInSolid( IEngineTrace* engine, void* skip, const Vec3& p, const Vec3& dir )
    {
        Ray_t ray{};
        InitTraceRay( ray, p, p + dir * 0.5f );
        CGameTrace tr{};
        CTraceFilterSimple filter( skip );
        engine->TraceRay( ray, MASK_SHOT_HULL, &filter, &tr );
        return tr.startsolid || tr.allsolid;
    }

    static float PenetratedDistance( IEngineTrace* engine, void* skipEnemy,
                                     const Vec3& start, const Vec3& end )
    {
        Vec3 delta = end - start;
        const float len = sqrtf( delta.x * delta.x + delta.y * delta.y + delta.z * delta.z );
        if ( len <= 1.f )
            return 0.f;
        const Vec3 dir = delta * ( 1.f / len );

        float score = 0.f;
        float pos = 0.f;
        for ( int walls = 0; walls < 8 && pos < len; ++walls )
        {
            // Jump to the next surface along the line.
            Ray_t ray{};
            InitTraceRay( ray, start + dir * pos, end );
            CGameTrace tr{};
            CTraceFilterSimple filter( skipEnemy );
            engine->TraceRay( ray, MASK_SHOT_HULL, &filter, &tr );
            if ( tr.fraction >= 1.f && !tr.startsolid )
                break;
            pos += ( len - pos ) * ( tr.fraction < 0.f ? 0.f : tr.fraction );

            // Step through the solid.
            int steps = 0;
            while ( pos < len && steps < 64 &&
                    PointInSolid( engine, skipEnemy, start + dir * pos, dir ) )
            {
                float mult = 1.f;
                if ( pos > len * 0.5f )  mult = 1.25f;
                if ( pos > len * 0.75f ) mult = 1.25f;
                if ( pos > len * 0.9f )  mult = 2.f;
                score += kFsStep * mult;
                pos += kFsStep;
                ++steps;
            }
            pos += 0.5f; // leave the exit surface
        }
        return score;
    }

    static bool ResolveFreestandYaw( C_BaseEntity* local, C_BaseEntity* target,
                                     float atTarget, float& outYaw, int& outSide )
    {
        static int       s_choice = 0;      // 0 back, 1 left, 2 right
        static ULONGLONG s_lastSwitch = 0;

        if ( !local || !target )
            return false;
        auto* engineTrace = g_pEngineTrace ? g_pEngineTrace : IEngineTrace::Get();
        if ( !engineTrace )
            return false;

        const Vec3 eye      = local->EyePosition();
        const Vec3 enemyEye = target->EyePosition();

        const float yaws[3] = { atTarget + 180.f, atTarget + 90.f, atTarget - 90.f };
        float dist[3] = { 0.f, 0.f, 0.f };
        bool  any = false;
        for ( int i = 0; i < 3; ++i )
        {
            const Vec3 head = eye + YawDir( yaws[i] ) * kFsRange;
            dist[i] = PenetratedDistance( engineTrace, target, enemyEye, head );
            if ( dist[i] > 0.f )
                any = true;
        }

        int best = 0;
        if ( any )
        {
            for ( int i = 1; i < 3; ++i )
                if ( dist[i] > dist[best] )
                    best = i;
        }

        // Hysteresis
        const ULONGLONG now = GetTickCount64();
        if ( best != s_choice )
        {
            const bool clearlyBetter = dist[best] > dist[s_choice] * 1.15f + kFsStep;
            if ( clearlyBetter && now - s_lastSwitch >= 150 )
            {
                s_choice = best;
                s_lastSwitch = now;
            }
        }

        // s_choice = the side where the HEAD must end up (most cover).
        // On this model, with the anti-aim pitch, the head ends up on the
        // side OPPOSITE to the yaw direction (the original shoulder code
        // did the same), so we face away from the covered side.
        // "Flip FS Side" in the menu restores the direct mapping.
        const bool flip = g_config.settings.misc.antiaim.freestand_flip;
        if ( s_choice == 0 )
            outYaw = yaws[0];
        else
            outYaw = flip ? yaws[s_choice] : yaws[s_choice] + 180.f;
        outSide = s_choice == 1 ? 1 : ( s_choice == 2 ? 2 : 3 );
        return true;
    }

    // Manual keys: edge-triggered. Same key again releases the manual.
    static void UpdateManualKeys( const cfg::antiaim_t& aa )
    {
        static bool s_wasLeft = false, s_wasRight = false, s_wasBack = false;
        if ( !aa.manual_enabled )
        {
            AntiAim::manualSide = 0;
            s_wasLeft = s_wasRight = s_wasBack = false;
            return;
        }
        // Don't react while the game window is not focused (alt-tab, typing elsewhere).
        DWORD fgPid = 0;
        GetWindowThreadProcessId( GetForegroundWindow(), &fgPid );
        const bool focused = fgPid == GetCurrentProcessId();
        const bool l = focused && Binds::KeyDown( aa.manual_left_key );
        const bool r = focused && Binds::KeyDown( aa.manual_right_key );
        const bool b = focused && Binds::KeyDown( aa.manual_back_key );

        auto press = [&]( bool now, bool& was, int side )
        {
            if ( now && !was )
                AntiAim::manualSide = ( AntiAim::manualSide == side ) ? 0 : side;
            was = now;
        };
        press( l, s_wasLeft, 1 );
        press( r, s_wasRight, 2 );
        press( b, s_wasBack, 3 );
    }
}

int   AntiAim::manualSide    = 0;
int   AntiAim::freestandSide = 0;

bool AntiAim::GetPoseSnapshot( PoseSnapshot& out )
{
    for ( int attempt = 0; attempt < 4; ++attempt )
    {
        const unsigned before = s_poseSequence.load( std::memory_order_acquire );
        if ( before & 1u )
            continue;

        const bool active = s_poseActive.load( std::memory_order_relaxed );
        PoseSnapshot copy{};
        copy.realYaw   = s_poseRealYaw.load( std::memory_order_relaxed );
        copy.realPitch = s_poseRealPitch.load( std::memory_order_relaxed );
        copy.fakeYaw   = s_poseFakeYaw.load( std::memory_order_relaxed );
        copy.fakePitch = s_poseFakePitch.load( std::memory_order_relaxed );
        copy.fakeValid = s_poseFakeValid.load( std::memory_order_relaxed );

        const unsigned after = s_poseSequence.load( std::memory_order_acquire );
        if ( before == after && !( after & 1u ) )
        {
            if ( !active || !std::isfinite( copy.realYaw ) ||
                 !std::isfinite( copy.realPitch ) || !std::isfinite( copy.fakeYaw ) ||
                 !std::isfinite( copy.fakePitch ) )
                return false;
            out = copy;
            return true;
        }
    }
    return false;
}

void AntiAim::Run( void* pCInput, int seq, void* pLocalPlayer )
{
    const auto& aa = g_config.settings.misc.antiaim;
    UpdateManualKeys( aa );
    if ( !aa.enabled || !pCInput || !pLocalPlayer )
    {
        freestandSide = 0;
        InvalidatePose();
        return;
    }

    auto** ppCommands = reinterpret_cast<CUserCmd**>(
        reinterpret_cast<uintptr_t>( pCInput ) + CINPUT_OFFSET_COMMANDS );
    if ( !ppCommands || !*ppCommands )
    {
        InvalidatePose();
        return;
    }

    auto* cmd = &( *ppCommands )[ seq % MULTIPLAYER_BACKUP ];
    if ( cmd->command_number != seq )
    {
        InvalidatePose();
        return;
    }

    // Grenades compute their throw arc from the command's viewangles. The
    // IN_ATTACK early-out below only protects the windup commands — the
    // release tick carries no attack button, took the fake pitch/yaw and
    // dumped every nade at the player's feet. Hold throwables out of
    // anti-aim entirely while they are the active weapon.
    auto* local = reinterpret_cast<C_BaseEntity*>( pLocalPlayer );

    // E (use): doors, buttons, hostages, defuse and ladders need the REAL
    // view angles — the server traces +use along them. Anti-aim stands down
    // for every command that carries IN_USE, and on ladders where the fake
    // pitch/yaw inverted climbing direction.
    if ( ( cmd->buttons & IN_USE ) || IsOnLadderOrNoclip( local ) )
    {
        freestandSide = 0;
        InvalidatePose();
        return;
    }

    if ( void* weapon = local->GetActiveWeapon() )
    {
        const char* cls = reinterpret_cast<const char*>(
            reinterpret_cast<uintptr_t>( weapon ) + nWeaponClassnameOffset );
        if ( cls && ( strstr( cls, "grenade" ) || strstr( cls, "flashbang" ) ||
             strstr( cls, "smoke" ) || strstr( cls, "molotov" ) ||
             strstr( cls, "incendiary" ) || strstr( cls, "decoy" ) ) )
        {
            freestandSide = 0;
            InvalidatePose();
            return;
        }
    }

    // Never alter the aimbot command while firing. Shifted commands follow the
    // same rule; their packet ownership belongs to Double Tap.
    const bool preserveShotCommand = ( cmd->buttons & ( IN_ATTACK | IN_ATTACK2 ) ) ||
                                     DoubleTap::IsShifting();

    // Do not add firing latency merely because fake angles own a one-tick
    // choke cycle. DT intentionally batches its arming shot, and FakeDuck owns
    // its own release timing, so only ordinary shots are forced out here.
    if ( preserveShotCommand && !DoubleTap::IsBurstPending() &&
         !FakeDuck::OwnsPackets() )
        FakeLag::SetCurrentMoveChoke( false );

    const bool fakeSplit = aa.fake_enabled && FakeLag::IsAngleSplitScheduled();
    const bool fakelagOn = FakeLag::IsActive() || FakeDuck::OwnsPackets() || fakeSplit;
    const bool isSendTick = !fakelagOn || !FakeLag::s_shouldChoke;
    // Legacy anti-aim only changes the packet-releasing command. Fake angles
    // deliberately write the real side to every choked command and the fake
    // side to the release command.
    const bool applyAngles = fakeSplit || isSendTick;

    const float cameraYaw = GetYaw( cmd );
    float yaw   = cameraYaw;
    float pitch = GetPitch( cmd );

    if ( applyAngles )
    {
        switch ( aa.pitch_mode )
        {
        case 0: pitch = -89.f; break;  // Down (negative pitch = down in Source)
        case 1: pitch =  89.f; break;  // Up
        case 2: pitch =   0.f; break;  // Zero
        default: break;
        }

        // ---- Base yaw: camera or at-targets ----
        C_BaseEntity* target = FindTarget( local, cameraYaw, GetPitch( cmd ) );
        const float baseYaw = ( aa.base_yaw == 1 && target ) ? AtTargetYaw( local, target ) : cameraYaw;
        yaw = baseYaw;

        switch ( aa.yaw_mode )
        {
        case 0: yaw = baseYaw + 180.f; break;                                // Backward
        case 1: yaw = baseYaw +  90.f; break;                                // Left
        case 2: yaw = baseYaw -  90.f; break;                                // Right
        case 3: yaw = baseYaw + ( ( cmd->tick_count & 1 ) ?  90.f : -90.f ); break; // Jitter L/R
        case 4: yaw = baseYaw + fmodf( (float)cmd->tick_count * aa.spin_speed, 360.f ); break; // Spin
        case 5: yaw = baseYaw + ( ( cmd->tick_count & 1 ) ? 180.f :   0.f ); break; // Backward jitter
        default: break;
        }

        // ---- Priority: manual > freestand > yaw mode ----
        bool allowJitter = true;
        freestandSide = 0;
        if ( manualSide != 0 )
        {
            // Manuals are relative to the camera so the key always means
            // "screen left / right / back", regardless of targets.
            if ( manualSide == 1 )      yaw = cameraYaw + 90.f;
            else if ( manualSide == 2 ) yaw = cameraYaw - 90.f;
            else                        yaw = cameraYaw + 180.f;
            if ( aa.manual_disable_jitter )
                allowJitter = false;
        }
        else if ( IsFreestandBindActive( aa ) && target )
        {
            float fsYaw = yaw;
            int   side  = 0;
            if ( ResolveFreestandYaw( local, target, AtTargetYaw( local, target ), fsYaw, side ) )
            {
                yaw = fsYaw;
                freestandSide = side;
                if ( aa.freestand_disable_jitter )
                    allowJitter = false;
            }
        }

        // ----------------------------------------------------------
        //  Jitter — configurable yaw oscillation on top of the final
        //  base angle (yaw mode or freestand shoulder).
        //
        //    Offset : flips +range / -range every phase
        //    Random : uniform value in [-range, +range], re-rolled
        //             once per phase
        //    Sway   : triangle wave sweeping -range..+range over two
        //             phases (smooth swing)
        //
        //  The phase counter counts applied send ticks, so a phase is
        //  exactly jitter_speed observed ticks long even when fakelag
        //  chokes commands in between.
        // ----------------------------------------------------------
        if ( allowJitter && aa.jitter_enabled && aa.jitter_range >= 0.5f )
        {
            const int ticksPerPhase = aa.jitter_speed < 1 ? 1 : aa.jitter_speed;
            const unsigned tick = s_jitterAppliedTicks;
            // Keep one jitter phase across the whole choke window. Advance it
            // only when that command batch is released to the server.
            if ( isSendTick )
                ++s_jitterAppliedTicks;

            switch ( aa.jitter_mode )
            {
            case 1: // Random
                yaw += JitterRandomPhaseFloat( tick / (unsigned)ticksPerPhase )
                     * aa.jitter_range;
                break;
            case 2: // Sway — triangle over a 2-phase window
            {
                const unsigned step = tick % (unsigned)( ticksPerPhase * 2 );
                const float t = static_cast<float>( step )
                              / static_cast<float>( ticksPerPhase ); // 0..2
                const float tri = t <= 1.f ? ( t * 2.f - 1.f )
                                           : ( 3.f - t * 2.f );       // -1..1
                yaw += tri * aa.jitter_range;
                break;
            }
            default: // 0 = Offset flip
                yaw += ( ( tick / (unsigned)ticksPerPhase ) & 1u )
                     ? aa.jitter_range : -aa.jitter_range;
                break;
            }
        }
    }

    yaw = NormalizeYaw( yaw );
    pitch = pitch > 89.f ? 89.f : ( pitch < -89.f ? -89.f : pitch );

    if ( !applyAngles )
        return;

    const float fakeYaw = fakeSplit ? ResolveFakeYaw( aa, yaw ) : yaw;
    const float commandYaw = fakeSplit && isSendTick ? fakeYaw : yaw;

    // Preserve world movement for both halves of a fake-angle packet. Without
    // correcting choked real commands as well, their movement is rotated when
    // the server later executes the accumulated CLC_Move.
    if ( !preserveShotCommand )
    {
        const float delta = ( commandYaw - cameraYaw ) * ( 3.14159265f / 180.f );
        if ( fabsf( delta ) > 0.001f )
        {
            const float fwd  = cmd->forwardmove.Decode();
            const float side = cmd->sidemove.Decode();
            cmd->forwardmove.Encode( fwd * cosf( delta ) - side * sinf( delta ) );
            cmd->sidemove.Encode(  fwd * sinf( delta ) + side * cosf( delta ) );
        }
    }

    if ( preserveShotCommand )
        return;

    SetYaw( cmd, commandYaw );
    SetPitch( cmd, pitch );

    PublishPose( yaw, pitch, fakeYaw, pitch, fakeSplit );
    if ( fakeSplit && isSendTick && aa.fake_yaw_mode == 2 )
        s_fakeJitterRight = !s_fakeJitterRight;
}

// ============================================================
//  Indicator: skeet-style arrows around the crosshair.
//  Active manual side is bright, others dim. "FS" under the
//  crosshair while freestand is actually turning the head.
// ============================================================
void AntiAim::DrawIndicator()
{
    const auto& aa = g_config.settings.misc.antiaim;
    if ( !aa.enabled || !g_pEngine || !g_pEngine->IsInGame() )
        return;

    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const ImVec2 c( ImGui::GetIO().DisplaySize.x * 0.5f, ImGui::GetIO().DisplaySize.y * 0.5f );
    const ImU32 on  = IM_COL32( 150, 200, 60, 255 );
    const ImU32 off = IM_COL32( 30, 30, 30, 140 );
    const ImU32 fs  = IM_COL32( 90, 175, 255, 255 );
    const float gap = 45.f, sz = 9.f;
    const int side = manualSide;

    if ( aa.manual_enabled && aa.manual_indicator )
    {
        // left
        dl->AddTriangleFilled( { c.x - gap - sz, c.y }, { c.x - gap, c.y - sz }, { c.x - gap, c.y + sz },
                               side == 1 ? on : ( freestandSide == 1 ? fs : off ) );
        // right
        dl->AddTriangleFilled( { c.x + gap + sz, c.y }, { c.x + gap, c.y + sz }, { c.x + gap, c.y - sz },
                               side == 2 ? on : ( freestandSide == 2 ? fs : off ) );
        // back
        dl->AddTriangleFilled( { c.x, c.y + gap + sz }, { c.x + sz, c.y + gap }, { c.x - sz, c.y + gap },
                               side == 3 ? on : off );
    }

    if ( side == 0 && freestandSide != 0 )
    {
        const char* t = "FS";
        const ImVec2 ts = ImGui::CalcTextSize( t );
        dl->AddText( { c.x - ts.x * 0.5f, c.y + 22.f }, fs, t );
    }
}
