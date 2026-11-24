#pragma once

// ============================================================
//  AntiAim.hpp — anti-aim, runs in game thread (CreateMove)
//
//  Reversed from client.dll (CSSO):
//    - CInput::CreateMove is already hooked (CreateMoveHook)
//    - cmd->viewangles are ScrambledFloat9 (SetYaw/SetPitch)
//    - bSendPacket is not exposed in this CreateMove signature;
//      real/fake split uses FakeLag::s_shouldChoke instead.
//
//  The resolved real/fake pair is published atomically. The animation hook
//  uses the real side for the local third-person model; fake chams consume the
//  same snapshot to build a second bone buffer.
// ============================================================

namespace AntiAim
{
    struct PoseSnapshot
    {
        float realYaw   = 0.f;
        float realPitch = 0.f;
        float fakeYaw   = 0.f;
        float fakePitch = 0.f;
        bool  fakeValid = false;
    };

    // 0 = none, 1 = left, 2 = right, 3 = back
    extern int manualSide;
    // 0 = inactive, 1 = head left, 2 = head right (last freestand decision)
    extern int freestandSide;

    void Run( void* pCInput, int seq, void* pLocalPlayer );

    // Safe to read from the animation/render thread. False means anti-aim is
    // currently standing down (use, grenade, ladder, disconnected, etc.).
    bool GetPoseSnapshot( PoseSnapshot& out );

    // Crosshair arrows + FS label (render thread)
    void DrawIndicator();
}
