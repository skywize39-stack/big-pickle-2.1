#include "sdk/Interfaces.hpp"
#include "sdk/SDK.hpp"
#include "core/diagnostics/Diagnostics.hpp"
#include <cstring>

// ============================================================
//  Interfaces.cpp — engine interface resolution
// ============================================================

namespace SDK
{
    namespace
    {
        bool PrologueMatches( uintptr_t base, uintptr_t rva,
                              const uint8_t* expected, size_t count )
        {
            return std::memcmp( reinterpret_cast<const void*>( base + rva ),
                                expected, count ) == 0;
        }
    }

void ScanScreenTransform( HMODULE hEngine )
{
    DIAG_STAGE( "sdk:ScanScreenTransform" );
    // Byte pattern for the ScreenTransform function body
    const uint8_t pattern[] = {
        0xF3, 0x0F, 0x10, 0x02,
        0xF3, 0x41, 0x0F, 0x59, 0x00,
        0xF3, 0x0F, 0x10, 0x4A, 0x08,
        0xF3, 0x41, 0x0F, 0x59, 0x48, 0x08,
        0xF3, 0x0F, 0x10, 0x52, 0x04,
        0xF3, 0x41, 0x0F, 0x59, 0x50, 0x04,
    };

    auto* pDos = reinterpret_cast<IMAGE_DOS_HEADER*>( hEngine );
    auto* pNt  = reinterpret_cast<IMAGE_NT_HEADERS*>( (uintptr_t)hEngine + pDos->e_lfanew );
    auto* pSec = IMAGE_FIRST_SECTION( pNt );

    for ( int i = 0; i < pNt->FileHeader.NumberOfSections; ++i, ++pSec )
    {
        char szName[9] = {};
        memcpy( szName, pSec->Name, 8 );
        if ( strcmp( szName, ".text" ) != 0 )
            continue;

        auto* pStart = reinterpret_cast<uint8_t*>( hEngine ) + pSec->VirtualAddress;
        auto* pEnd   = pStart + pSec->Misc.VirtualSize;

        for ( auto* p = pStart; p < pEnd - sizeof( pattern ); ++p )
        {
            if ( memcmp( p, pattern, sizeof( pattern ) ) == 0 )
            {
                g_ScreenTransform = reinterpret_cast<ScreenTransformFn>( p );
                // Current engine: ScreenTransform = engine+0x134440, and the
                // real InternalW2S (sub_180134510) is at ScreenTransform+0xD0.
                // The old `p - 0xF0` landed inside EndUpdateLightmaps and
                // faulted at engine+0x134356.
                g_InternalW2S     = reinterpret_cast<InternalW2SFn>( (uint8_t*)p + 0xD0 );
                DIAG_INFO( "sdk signature: ScreenTransform=%p InternalW2S=%p (engine+0x%llX)",
                           g_ScreenTransform, g_InternalW2S,
                           static_cast<unsigned long long>(
                               reinterpret_cast<uintptr_t>( p ) - reinterpret_cast<uintptr_t>( hEngine ) ) );
                return;
            }
        }
    }
    DIAG_WARN( "sdk signature: ScreenTransform NOT FOUND (engine update changed the pattern)" );
}

void FindOffsets()
{
    HMODULE hEngine         = GetModuleHandleA( "engine.dll" );
    HMODULE hClient         = GetModuleHandleA( "client.dll" );
    HMODULE hMaterialSystem = GetModuleHandleA( "materialsystem.dll" );
    HMODULE hStudioRender   = GetModuleHandleA( "studiorender.dll" );
    if ( !hStudioRender )
        hStudioRender = LoadLibraryA( "studiorender.dll" );

    g_uEngineBase  = (uintptr_t)hEngine;
    g_uClientBase  = (uintptr_t)hClient;

    // Game build fingerprint: after an update these change, and every RVA
    // below becomes suspect. This is the first thing to check in the log.
    Core::Diag::LogModuleBuild( "engine.dll" );
    Core::Diag::LogModuleBuild( "client.dll" );
    Core::Diag::LogModuleBuild( "materialsystem.dll" );
    Core::Diag::LogModuleBuild( "studiorender.dll" );
    Core::Diag::LogModuleBuild( "vgui2.dll" );

    DIAG_INFO( "sdk bases: engine=%p client=%p materialsystem=%p studiorender=%p",
               hEngine, hClient, hMaterialSystem, hStudioRender );
    if ( !hEngine )         DIAG_ERROR( "sdk: engine.dll not loaded" );
    if ( !hClient )         DIAG_ERROR( "sdk: client.dll not loaded" );
    if ( !hMaterialSystem ) DIAG_ERROR( "sdk: materialsystem.dll not loaded" );
    if ( !hStudioRender )   DIAG_WARN(  "sdk: studiorender.dll not loaded" );

    DIAG_STAGE( "sdk: interfaces" );
    g_pEngine       = reinterpret_cast<IVEngineClient*>   ( GetInterface( hEngine,  "VEngineClient016" ) );
    g_pGameEventManager = reinterpret_cast<IGameEventManager2*>( GetInterface( hEngine,  "GameEventManager003" ) );
    g_pEntityList   = reinterpret_cast<IClientEntityList*>( GetInterface( hClient,  "ClientEntityList004" ) );
    g_pClient       = reinterpret_cast<IBaseClientDLL*>   ( GetInterface( hClient,  "BaseClientDLL023" ) );
    // Try multiple interface versions: after a game update the numeric suffix
    // often changes while the implementation remains compatible for our use.
    auto resolveInterface = []( HMODULE module, const char* const* versions, int count, void*& out, const char* label ) -> const char*
    {
        out = nullptr;
        if ( !module )
        {
            DIAG_ERROR( "sdk: %s module not loaded", label );
            return nullptr;
        }
        for ( int i = 0; i < count; ++i )
        {
            out = GetInterface( module, versions[i] );
            if ( out )
                return versions[i];
        }
        DIAG_ERROR( "sdk: %s interface not found (tried %d version(s))", label, count );
        return nullptr;
    };

    {
        const char* versions[] = {
            "VEngineModel017", "VEngineModel016", "VEngineModel015", "VEngineModel014",
            "VModelRender017", "VModelRender016"
        };
        void* ptr = nullptr;
        const char* ver = resolveInterface( hEngine, versions, 6, ptr, "IVModelRender" );
        g_pModelRender = reinterpret_cast<IVModelRender*>( ptr );
        if ( ver ) DIAG_INFO( "sdk: IVModelRender resolved as %s -> %p", ver, ptr );
    }

    // Try multiple VModelInfoClient versions
    const char* modelInfoVersions[] = {
        "VModelInfoClient008", "VModelInfoClient006", "VModelInfoClient005",
        "VModelInfoClient004", "VModelInfoClient003", "VModelInfoClient002",
        "VModelInfoClient001", "VModelInfoClient000"
    };
    const char* modelInfoVer = nullptr;
    for ( const char* ver : modelInfoVersions )
    {
        g_pModelInfo = reinterpret_cast<IVModelInfoClient*>( GetInterface( hEngine, ver ) );
        if ( g_pModelInfo ) { modelInfoVer = ver; break; }
    }
    if ( modelInfoVer )
        DIAG_INFO( "sdk: IVModelInfoClient resolved as %s -> %p", modelInfoVer, g_pModelInfo );
    else
        DIAG_ERROR( "sdk: all VModelInfoClient versions failed" );

    {
        const char* versions[] = {
            "VMaterialSystem084", "VMaterialSystem083", "VMaterialSystem082",
            "VMaterialSystem081", "VMaterialSystem080", "MaterialSystem084",
            "MaterialSystem083", "MaterialSystem082"
        };
        void* ptr = nullptr;
        const char* ver = resolveInterface( hMaterialSystem, versions, 8, ptr, "IMaterialSystem" );
        g_pMaterialSystem = reinterpret_cast<IMaterialSystem*>( ptr );
        if ( ver ) DIAG_INFO( "sdk: IMaterialSystem resolved as %s -> %p", ver, ptr );
    }

    {
        const char* versions[] = {
            "VStudioRender026", "VStudioRender025", "VStudioRender024",
            "StudioRender026", "StudioRender025", "StudioRender024"
        };
        void* ptr = nullptr;
        const char* ver = resolveInterface( hStudioRender, versions, 6, ptr, "IStudioRender" );
        g_pStudioRender = reinterpret_cast<IStudioRender*>( ptr );
        if ( ver ) DIAG_INFO( "sdk: IStudioRender resolved as %s -> %p", ver, ptr );
    }

    DIAG_INFO( "sdk interfaces: engine=%p client=%p entityList=%p events=%p modelRender=%p modelInfo=%p materialSystem=%p studioRender=%p",
               g_pEngine, g_pClient, g_pEntityList, g_pGameEventManager,
               g_pModelRender, g_pModelInfo, g_pMaterialSystem, g_pStudioRender );
    if ( !g_pEngine || !g_pClient || !g_pEntityList || !g_pGameEventManager )
        DIAG_ERROR( "sdk: a critical interface is null (createMove/ESP will be inert)" );

    // IEngineTrace — resolved via global ptr in engine.dll
    g_pEngineTrace = IEngineTrace::Get();
    DIAG_INFO( "sdk interfaces: engineTrace=%p", g_pEngineTrace );

    // KeyValues function pointers from materialsystem.dll
    if ( hMaterialSystem )
    {
        g_uMaterialSystemBase = (uintptr_t)hMaterialSystem;
        fnKeyValues_Allocate  = reinterpret_cast<KeyValues_AllocateFn> ( g_uMaterialSystemBase + 0x111D50 );
        fnKeyValues_SetName   = reinterpret_cast<KeyValues_SetNameFn>  ( g_uMaterialSystemBase + 0x111D00 );
        fnKeyValues_SetInt    = reinterpret_cast<KeyValues_SetIntFn>   ( g_uMaterialSystemBase + 0x114F30 );
        fnKeyValues_SetString = reinterpret_cast<KeyValues_SetStringFn>( g_uMaterialSystemBase + 0x114FB0 );
    }

    // Weapon data function pointers from client.dll
    if ( hClient )
    {
        auto clientBase = (uintptr_t)hClient;
        // Re-reversed weapon-data API (client.dll 0x6AFA3D49). Alias API:
        // NameToIndex returns 0 on failure, IndexToPtr(0) is null.
        // The old 0x25E6F0/0x25E6C0 RVAs pointed into a key-state helper.
        static constexpr uint8_t kNameToIdxPrologue[] = {
            0x40,0x53,0x48,0x83,0xEC,0x20,0x48,0x8B,0xD9,0x48,0x85,0xC9,0x0F,0x84,0x9D,0x00
        };
        static constexpr uint8_t kIdxToPtrPrologue[] = {
            0x48,0x83,0xEC,0x68,0x85,0xC9,0x0F,0x84,0xA4,0x00,0x00,0x00,0x8D,0x41,0xFF,0x83
        };
        static constexpr uint8_t kInvalidIdxPrologue[] = {
            0xB8,0xFF,0xFF,0x00,0x00,0xC3,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC
        };

        fnWeaponDataNameToIndex = PrologueMatches( clientBase, 0x356620,
            kNameToIdxPrologue, sizeof( kNameToIdxPrologue ) )
            ? reinterpret_cast<WeaponDataNameToIndexFn>( clientBase + 0x356620 ) : nullptr;
        fnWeaponDataIndexToPtr = PrologueMatches( clientBase, 0x356560,
            kIdxToPtrPrologue, sizeof( kIdxToPtrPrologue ) )
            ? reinterpret_cast<WeaponDataIndexToPtrFn>( clientBase + 0x356560 ) : nullptr;
        fnWeaponDataInvalidIdx = PrologueMatches( clientBase, 0x217960,
            kInvalidIdxPrologue, sizeof( kInvalidIdxPrologue ) )
            ? reinterpret_cast<WeaponDataInvalidIdxFn>( clientBase + 0x217960 ) : nullptr;
        fnIsBreakableEntity     = reinterpret_cast<IsBreakableEntityFn>( clientBase + 0x2742E0 );
        DIAG_INFO( "sdk functions: weaponNameToIdx=%p idxToPtr=%p invalidIdx=%p isBreakable=%p",
                   fnWeaponDataNameToIndex, fnWeaponDataIndexToPtr,
                   fnWeaponDataInvalidIdx, fnIsBreakableEntity );
    }

    ScanScreenTransform( hEngine );
    DIAG_INFO( "BUILD: hc-log v3 (max-fix + hc diagnostics)" );
    DIAG_INFO( "sdk: FindOffsets complete" );
}

} // namespace SDK
