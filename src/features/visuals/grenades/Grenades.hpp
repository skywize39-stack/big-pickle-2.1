#pragma once
#include "sdk/UserCommand.hpp"
#include "sdk/Entities.hpp"

namespace Grenades
{
    // Immutable world-space data for the main-HUD Surface pass. No entity
    // pointers or ImGui coordinates cross the producer/render boundary.
    constexpr int kSurfaceWarningMax = 8, kSurfaceWarningPoints = 256;
    constexpr int kSurfaceTrajectoryPoints = 512;
    // CCSInferno: m_iFireXDelta/YDelta/ZDelta are 100-element int arrays.
    constexpr int kSurfaceFireMax = 8, kSurfaceFirePoints = 100;
    constexpr float kFireSpreadSeconds = 2.f; // C_CSInferno::ClientThink scale ramp
    constexpr float kFireLifetimeSeconds = 7.f;
    constexpr float kFireFlameSpacing = 12.f; // SynchronizeDrawables merge distance
    struct SurfaceGrenadeFire
    {
        Vec3 origin{};
        Vec3 flames[kSurfaceFirePoints]{};
        int flameCount = 0;
        float age = 0.f;    // seconds since ignition (from first network sample)
        float spread = 0.f; // 0..1, how far the fire has grown
        float life = 0.f;   // seconds left before burnout
    };
    struct SurfaceGrenadeWarning
    {
        unsigned long long identity = 0;
        Vec3 points[kSurfaceWarningPoints]{};
        int count = 0, kind = 0, damage = 0; // kind: HE, flash, smoke, fire, decoy, unknown
        float seconds = -1.f;
        bool danger = false;
        Vec2 edgeDirection{0.f,-1.f};
    };
    struct SurfaceGrenadeFrame
    {
        SurfaceGrenadeWarning warnings[kSurfaceWarningMax]{};
        int warningCount = 0;
        bool warningsEnabled = false, timers = false;
        Vec3 trajectory[kSurfaceTrajectoryPoints]{};
        bool bounced[kSurfaceTrajectoryPoints]{};
        int trajectoryCount = 0, trajectoryDamage = 0;
        bool trajectoryEnabled = false, detonates = false;
        SurfaceGrenadeFire fires[kSurfaceFireMax]{};
        int fireCount = 0;
        bool fireVisual = false;
    };
    void CopySurfaceGrenadeFrame(SurfaceGrenadeFrame& frame);

    void OnCreateMove(SDK::CUserCmd* cmd, SDK::C_BaseEntity* local);
    void UpdateThrownGrenades();
}
