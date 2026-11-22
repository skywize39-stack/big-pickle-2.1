#include "ui/binds/KeyBinds.hpp"
#include "features/visuals/camera/ThirdPerson.hpp"
#include "sdk/SDK.hpp"
#include "config/Config.hpp"
#include "core/diagnostics/Diagnostics.hpp"

using namespace SDK;

// ============================================================
// ThirdPerson.cpp
//
// The supplied client.dll contains the real command descriptors:
//   client+0x986C00 -> "thirdperson", callback +0x20 = client+0x25D220
//   client+0x986C50 -> "firstperson", callback +0x20 = client+0x25D2E0
// Those callbacks write the native camera state and call the camera singleton.
// They are verified command handlers, not the former stale camera RVAs.
// ============================================================
static constexpr uintptr_t kThirdPersonCommandFlagsRVA = 0x986C18;
static constexpr DWORD     kFCVAR_CHEAT = 0x4000u;
static constexpr uintptr_t kThirdPersonHandlerRVA = 0x25D220;
static constexpr uintptr_t kFirstPersonHandlerRVA  = 0x25D2E0;
using CameraCommandHandler = void ( __fastcall* )();

static DWORD* s_commandFlags = nullptr;
static DWORD  s_originalCommandFlags = 0;
static bool   s_commandFlagsPatched = false;
static bool   s_active       = false;
static bool   s_toggleState  = false;
static bool   s_keyWasDown   = false;

static bool ThirdPersonBindActive()
{
    const auto& misc = g_config.settings.misc;
    if ( !misc.thirdperson_on_key )
    {
        s_toggleState = false;
        s_keyWasDown = false;
        return true;
    }

    return Binds::Active( "thirdperson", misc.thirdperson_key,
                          misc.thirdperson_key_mode, "Thirdperson" );
}

static bool InvokeCameraHandler( uintptr_t rva )
{
    if ( !g_uClientBase )
        return false;

    // The native bodies take no explicit command argument. They read their
    // camera globals and perform the same state transition as the command
    // system, while bypassing the online sv_cheats command gate.
    auto handler = reinterpret_cast<CameraCommandHandler>( g_uClientBase + rva );
    __try
    {
        handler();
        return true;
    }
    __except ( EXCEPTION_EXECUTE_HANDLER )
    {
        DIAG_WARN( "ThirdPerson: native camera callback fault at client+0x%llX",
                   static_cast<unsigned long long>( rva ) );
        return false;
    }
}

void ThirdPerson::Init()
{
    if ( s_commandFlagsPatched || !g_uClientBase )
        return;

    auto* flags = reinterpret_cast<DWORD*>( g_uClientBase + kThirdPersonCommandFlagsRVA );
    if ( *flags != kFCVAR_CHEAT )
    {
        DIAG_WARN( "ThirdPerson: command flags mismatch at client+0x%llX (found 0x%08X), patch skipped",
                   static_cast<unsigned long long>( kThirdPersonCommandFlagsRVA ), *flags );
        return;
    }

    DWORD oldProtect = 0;
    if ( !VirtualProtect( flags, sizeof( *flags ), PAGE_READWRITE, &oldProtect ) )
        return;
    s_originalCommandFlags = *flags;
    *flags &= ~kFCVAR_CHEAT;
    FlushInstructionCache( GetCurrentProcess(), flags, sizeof( *flags ) );
    DWORD dummy = 0;
    VirtualProtect( flags, sizeof( *flags ), oldProtect, &dummy );
    s_commandFlags = flags;
    s_commandFlagsPatched = true;
    s_active = false;
}

void ThirdPerson::Shutdown()
{
    if ( s_commandFlagsPatched && s_commandFlags )
    {
        DWORD oldProtect = 0;
        if ( VirtualProtect( s_commandFlags, sizeof( *s_commandFlags ), PAGE_READWRITE, &oldProtect ) )
        {
            *s_commandFlags = s_originalCommandFlags;
            DWORD dummy = 0;
            VirtualProtect( s_commandFlags, sizeof( *s_commandFlags ), oldProtect, &dummy );
        }
        s_commandFlags = nullptr;
        s_commandFlagsPatched = false;
        s_originalCommandFlags = 0;
    }
    s_active = false;
    s_toggleState = false;
    s_keyWasDown = false;
}

bool ThirdPerson::IsActive()
{
    return s_active;
}

void ThirdPerson::Run()
{
    const bool gameReady = g_pEngine && g_pEngine->IsConnected() &&
                           g_pEngine->IsInGame();
    const bool want = g_config.settings.misc.thirdperson && gameReady &&
                      ThirdPersonBindActive();

    if ( want && !s_active )
        s_active = InvokeCameraHandler( kThirdPersonHandlerRVA );
    else if ( !want && s_active )
    {
        InvokeCameraHandler( kFirstPersonHandlerRVA );
        s_active = false;

        if ( !gameReady || !g_config.settings.misc.thirdperson )
        {
            s_toggleState = false;
            s_keyWasDown = false;
        }
    }
}
