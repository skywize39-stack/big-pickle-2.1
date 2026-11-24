#pragma once

#include "sdk/GameTypes.hpp"

// Rage requests are matched best-effort to weapon_fire / impact / hurt.
// Endpoint-only miss labels are hypotheses, NOT authoritative resolver results.
// The CSV preserves unconfirmed requests instead of reporting them as misses.
namespace EventLog
{
    struct ShotPoseInfo
    {
        float simtime = 0.f;
        int poseTick = 0;
        int randomSeed = 0;
        int spreadSeed = 0;
        float inaccuracy = 0.f;
        float spread = 0.f;
        Vec3 velocity{};
        Vec3 renderOrigin{};
        Vec3 networkOrigin{};
        bool networkOriginValid = false;
        bool hitboxValid = false;
        int hitboxIndex = -1;
        Vec3 hitboxCenter{};
        Vec3 hitboxModelMin{};
        Vec3 hitboxModelMax{};
        Vec3 hitboxWorldMin{};
        Vec3 hitboxWorldMax{};
        float hitboxMatrix[12]{};
        float hitboxRadius = -1.f;
        bool resolverUsed = false;
        int resolverPhase = -1;
        float resolverYaw = 0.f;
        float resolverDelta = 0.f;
        uintptr_t resolverEntity = 0;
    };
    bool Init();
    void Shutdown();

    // Rage commit (CreateMove thread).
    void OnRageShot( int targetIndex, int hitgroup, float hitchance, float damage,
                     const Vec3& eye, const Vec3& aimPoint, bool fromRecord,
                     int commandNumber = 0, bool chargeCommand = false,
                     int backtrackTicks = 0,
                     const ShotPoseInfo& pose = {} );

    // Legacy API name. The counter now genuinely tracks resolved endpoint
    // "possible spread" misses per player and feeds the rage adaptive
    // hitchance streak (internal_hvh get_final_hitchance).
    int GetSpreadMisses( int index );

    // Consecutive record-driven "unknown pose/timing" misses per player.
    // Rage pauses record shots on that player while this passes a threshold
    // (hit resets the streak, like the spread counter).
    int GetPoseMisses( int index );

    // Free-form line (any feature).
    void Push( const char* fmt, ... );

    // Resolve timed-out shots + draw (render thread, inside ImGui frame).
    void Render();

    // FRAME_RENDER_END: project tracers / hitmarkers (game thread).
    void ProjectFrame();

    // Game-thread authoritative planted C4 state (also works without plant event).
    void UpdateWorldState();
}
