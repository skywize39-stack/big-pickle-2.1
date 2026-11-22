#pragma once

// ============================================================
//  ThirdPerson.hpp — thirdperson camera, runs in game thread
//
//  Camera switching uses the verified thirdperson/firstperson command
//  callbacks stored in the supplied client.dll's command descriptors. The
//  previous camera RVAs were stale and pointed into unrelated functions.
// ============================================================

namespace ThirdPerson
{
    // Initialize state and verify the thirdperson command flags.
    void Init();
    // Reset state.
    void Shutdown();

    // Updates the camera request from the configured Always/Hold/Toggle mode.
    void Run();

    // True only after the native thirdperson handler has been enabled.
    bool IsActive();
}
