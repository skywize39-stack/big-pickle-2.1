#include "platform/windows/Platform.hpp"
#include "core/GlobalVars.hpp"
#include "core/hooks/D3DHook.hpp"
#include "core/hooks/CreateMoveHook.hpp"
#include "sdk/SDK.hpp"
#include "sdk/Interfaces.hpp"
#include "core/runtime/FeatureDispatcher.hpp"
#include "core/diagnostics/Diagnostics.hpp"
#include "config/Config.hpp"
#include <imgui.h>
#include <backends/imgui_impl_dx9.h>

// ============================================================
//  EntryPoint.cpp — DLL entry point, main and unload threads
// ============================================================

DWORD WINAPI MainThread( PVOID pModule )
{
    DIAG_INFO( "MainThread: starting (module=%p, pid=%lu)", pModule, GetCurrentProcessId() );

    {
        DIAG_STAGE( "startup:MH_Initialize" );
        if ( MH_Initialize() != MH_OK )
        {
            DIAG_ERROR( "startup: MH_Initialize FAILED" );
            return 0ul;
        }
    }

    // Release builds stay silent by design: no console window is created.
    // Diagnostics always go to csso_diag.log regardless of this switch.
    // Define CSSO_DEBUG_LOG=1 to additionally bring the console back.
#if CSSO_DEBUG_LOG
    AllocConsole();

    FILE* fDummy;
    freopen_s( &fDummy, "conin$",  "r", stdin  );
    freopen_s( &fDummy, "conout$", "w", stdout );
    freopen_s( &fDummy, "conout$", "w", stderr );
    setvbuf( stdout, nullptr, _IONBF, 0 );
    setvbuf( stderr, nullptr, _IONBF, 0 );

    SetConsoleTitleA( "CSSO" );

    DBGLOG( "loaded\n" );
#endif

    {
        DIAG_STAGE( "startup:D3D::AttachHooks" );
        if ( !D3D::AttachHooks() )
        {
            DIAG_ERROR( "startup: D3D::AttachHooks FAILED" );
            return 0ul;
        }
        DIAG_INFO( "startup: D3D bootstrap hooks installed" );
    }

    {
        DIAG_STAGE( "startup:SDK::FindOffsets" );
        SDK::FindOffsets();
        DIAG_INFO( "startup: interface scan complete" );
    }

    {
        DIAG_STAGE( "startup:Hooks::Init" );
        if ( !Hooks::Init() )
        {
            DIAG_WARN( "startup: Hooks::Init completed with failures (some features may be unavailable; see csso_diag.log)" );
        }
        else
        {
            DIAG_INFO( "startup: all hooks installed OK" );
        }
    }

    return 1ul;
}

DWORD WINAPI UnloadThread( PVOID pModule )
{
    DIAG_INFO( "UnloadThread: waiting for VK_END" );
    while ( !GetAsyncKeyState( VK_END ) && !g_sdk.unhook )
        std::this_thread::sleep_for( 1s );

    std::this_thread::sleep_for( 1s );

    g_bUnloading = true;
    DIAG_INFO( "unload: g_bUnloading set" );

    // Restore the game window procedure before the ImGui context disappears.
    // This prevents the window from retaining a callback inside our DLL.
    {
        DIAG_STAGE( "unload:D3D::Shutdown" );
        D3D::Shutdown();
    }
    {
        DIAG_STAGE( "unload:ImGui shutdown" );
        ImGui_ImplDX9_Shutdown();
        ImGui::DestroyContext();
    }
    {
        DIAG_STAGE( "unload:Hooks::Shutdown" );
        Hooks::Shutdown();
    }
    {
        DIAG_STAGE( "unload:MinHook teardown" );
        MH_DisableHook( MH_ALL_HOOKS );
        MH_RemoveHook ( MH_ALL_HOOKS );
        MH_Uninitialize();
    }

#if CSSO_DEBUG_LOG
    FreeConsole();
    fclose( stdin  );
    fclose( stdout );
    fclose( stderr );
#endif

    DIAG_INFO( "unload: complete" );
    Core::Diag::Shutdown();

    Beep( 200, 200 );
    FreeLibraryAndExitThread( (HMODULE)pModule, 1ul );
    return 1ul;
}

BOOL APIENTRY DllMain( HMODULE hModule, DWORD dwReason, LPVOID )
{
    if ( dwReason == DLL_PROCESS_ATTACH )
    {
        g_hModule = hModule;

        // Install before any hook or static registrar runs: a crash during
        // startup then still produces a dump + the last stage.
        Core::Diag::Init();
        Core::Diag::InstallCrashHandler();

        Beep( 200, 200 );
        DisableThreadLibraryCalls( hModule );

        HANDLE hMain = CreateThread( nullptr, 0, MainThread,   hModule, 0, nullptr );
        if ( hMain ) CloseHandle( hMain );

        HANDLE hUnload = CreateThread( nullptr, 0, UnloadThread, hModule, 0, nullptr );
        if ( hUnload ) CloseHandle( hUnload );
    }
    return TRUE;
}
