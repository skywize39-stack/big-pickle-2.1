#include "sdk/Interfaces.hpp"
#include "sdk/SDK.hpp"
#include "core/diagnostics/Diagnostics.hpp"
#include <cstring>
#include <cstdio>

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
        using CreateInterfaceFn = void* ( __stdcall* )( const char*, int* );

        // A name that really resolved must return an object with a vtable in
        // some loaded module. Guards against CreateInterface implementations
        // that return a non-null fallback object for unknown names.
        static bool PlausibleInterface( void* object )
        {
            if ( !object ) return false;
            __try
            {
                void** vtable = *reinterpret_cast<void***>( object );
                if ( !vtable ) return false;
                HMODULE module = nullptr;
                if ( !GetModuleHandleExA( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                          GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                          reinterpret_cast<LPCSTR>( vtable ), &module ) )
                    return false;
                int codeEntries = 0;
                for ( int i = 0; i < 8; ++i )
                {
                    if ( !vtable[ i ] ) continue;
                    HMODULE fnModule = nullptr;
                    if ( GetModuleHandleExA( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                             GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                             reinterpret_cast<LPCSTR>( vtable[ i ] ), &fnModule ) )
                        ++codeEntries;
                }
                return codeEntries >= 3;
            }
            __except ( EXCEPTION_EXECUTE_HANDLER ) { return false; }
        }

        // The current nova-engine build does not use the familiar hardcoded
        // interface version strings anymore (only VModelInfoClient008 still
        // matched). Enumerate every 3-digit suffix for each plausible prefix
        // instead of maintaining a brittle version list: at startup this is
        // only ~12k hash lookups, i.e. a few milliseconds.
        static void* FindInterfaceVersioned( HMODULE module,
                                             const char* const* prefixes, int prefixCount,
                                             char* foundName, size_t foundSize )
        {
            foundName[ 0 ] = '\0';
            if ( !module )
            {
                DIAG_ERROR( "sdk: interface scan: module handle is null" );
                return nullptr;
            }
            auto createInterface = reinterpret_cast<CreateInterfaceFn>(
                GetProcAddress( module, "CreateInterface" ) );
            if ( !createInterface )
            {
                DIAG_ERROR( "sdk: interface scan: no CreateInterface export" );
                return nullptr;
            }

            char name[ 64 ];
            int  probes = 0;
            for ( int p = 0; p < prefixCount; ++p )
            {
                for ( int v = 0; v <= 999; ++v )
                {
                    // Classic Source uses 3 digits, but this custom engine may
                    // use short or underscore-separated versions.
                    const char* formats[] = { "%s%03d", "%s%d", "%s_%03d", "%s%02d" };
                    for ( const char* format : formats )
                    {
                        _snprintf_s( name, sizeof( name ), _TRUNCATE, format, prefixes[ p ], v );
                        ++probes;
                        void* object = createInterface( name, nullptr );
                        if ( object && PlausibleInterface( object ) )
                        {
                            strncpy_s( foundName, foundSize, name, _TRUNCATE );
                            DIAG_INFO( "sdk: interface found: %s -> %p (after %d probes)",
                                       name, object, probes );
                            return object;
                        }
                    }
                }
            }
            DIAG_ERROR( "sdk: interface not found after %d probes (first prefix: %s)",
                        probes, prefixes[ 0 ] );
            return nullptr;
        }

        // ------------------------------------------------------------------
        // KeyValues without hardcoded RVAs.
        //
        // The old addresses (materialsystem+0x111D50 etc.) landed in the
        // middle of unrelated functions in this build and crashed as soon as
        // ChamsMaterials::Build() created its first material.
        //
        // Verified in materialsystem.dll sub_1800223B0 (builds the ___error
        // material): it obtains IKeyValuesSystem via the exported
        // KeyValuesSystem() from vstdlib.dll, allocates 0x40 bytes through
        // vtable[1], stores GetSymbolForString(name, true) from vtable[3],
        // and creates/sets subkeys with materialsystem+0x87180 (FindKey).
        // Subkey value layout: +8 = string ptr, +0x18 = int, +0x20 = type
        // (1 = string, 2 = int).
        // ------------------------------------------------------------------
        using KeyValuesSystemFn = void* ( __cdecl* )();
        using KvAllocMemFn      = void* ( __fastcall* )( void*, int );
        using KvSymbolFn        = int   ( __fastcall* )( void*, const char*, bool );
        using KvFindKeyFn       = void* ( __fastcall* )( void*, const char*, bool );

        static KeyValuesSystemFn s_keyValuesSystem = nullptr;
        static KvFindKeyFn       s_kvFindKey       = nullptr;

        static void* KvAllocate( int size )
        {
            if ( !s_keyValuesSystem ) return nullptr;
            void* sys = s_keyValuesSystem();
            if ( !sys ) return nullptr;
            void** vt = *reinterpret_cast<void***>( sys );
            return reinterpret_cast<KvAllocMemFn>( vt[ 1 ] )( sys, size );
        }

        static void* KvSetName( void* kv, const char* name )
        {
            if ( !kv || !s_keyValuesSystem ) return kv;
            void* sys = s_keyValuesSystem();
            void** vt = *reinterpret_cast<void***>( sys );
            const int symbol = reinterpret_cast<KvSymbolFn>( vt[ 3 ] )( sys, name, true );
            std::memset( kv, 0, 0x40 );
            *reinterpret_cast<int*>( kv ) = symbol;
            reinterpret_cast<unsigned char*>( kv )[ 0x22 ] = 1;
            return kv;
        }

        static void* KvFind( void* kv, const char* key )
        {
            return s_kvFindKey ? s_kvFindKey( kv, key, true ) : nullptr;
        }

        static void KvSetInt( void* kv, const char* key, int value )
        {
            unsigned char* sub = static_cast<unsigned char*>( KvFind( kv, key ) );
            if ( !sub ) return;
            *reinterpret_cast<int*>( sub + 0x18 ) = value;
            sub[ 0x20 ] = 2; // TYPE_INT
        }

        static void KvSetString( void* kv, const char* key, const char* value )
        {
            unsigned char* sub = static_cast<unsigned char*>( KvFind( kv, key ) );
            if ( !sub || !value ) return;
            const size_t len = std::strlen( value ) + 1;
            char* copy = static_cast<char*>( KvAllocate( static_cast<int>( len ) ) );
            if ( !copy ) return;
            std::memcpy( copy, value, len );
            *reinterpret_cast<char**>( sub + 8 )  = copy;
            *reinterpret_cast<char**>( sub + 0x10 ) = nullptr;
            *reinterpret_cast<int*>( sub + 0x18 ) = 0;
            sub[ 0x20 ] = 1; // TYPE_STRING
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
    // Interface versions are discovered by FindInterfaceVersioned() below:
    // the current build no longer advertises the classic version strings.

    {
        // Confirmed in the current build: VModelRender018 (engine+0x14A680
        // is its DrawModelExecute, vtable[20]).
        const char* prefixes[] = { "VModelRender", "VEngineModel", "IVModelRender", "ModelRender" };
        char found[ 64 ];
        g_pModelRender = reinterpret_cast<IVModelRender*>( GetInterface( hEngine, "VModelRender018" ) );
        strncpy_s( found, sizeof( found ), "VModelRender018", _TRUNCATE );
        if ( !g_pModelRender )
            g_pModelRender = reinterpret_cast<IVModelRender*>(
                FindInterfaceVersioned( hEngine, prefixes, 4, found, sizeof( found ) ) );
        if ( !g_pModelRender )
            g_pModelRender = reinterpret_cast<IVModelRender*>(
                FindInterfaceVersioned( hClient, prefixes, 4, found, sizeof( found ) ) );
        DIAG_INFO( "sdk: IVModelRender resolved as %s -> %p", found, g_pModelRender );
    }

    {
        const char* prefixes[] = { "VModelInfoClient", "VModelInfo", "ModelInfoClient" };
        char found[ 64 ];
        g_pModelInfo = reinterpret_cast<IVModelInfoClient*>( GetInterface( hEngine, "VModelInfoClient008" ) );
        strncpy_s( found, sizeof( found ), "VModelInfoClient008", _TRUNCATE );
        if ( !g_pModelInfo )
            g_pModelInfo = reinterpret_cast<IVModelInfoClient*>(
                FindInterfaceVersioned( hEngine, prefixes, 3, found, sizeof( found ) ) );
        if ( !g_pModelInfo )
            g_pModelInfo = reinterpret_cast<IVModelInfoClient*>(
                FindInterfaceVersioned( hClient, prefixes, 3, found, sizeof( found ) ) );
        DIAG_INFO( "sdk: IVModelInfoClient resolved as %s -> %p", found, g_pModelInfo );
    }

    {
        const char* prefixes[] = { "VMaterialSystem", "MaterialSystem", "IVMaterialSystem" };
        char found[ 64 ];
        g_pMaterialSystem = reinterpret_cast<IMaterialSystem*>( GetInterface( hMaterialSystem, "MaterialSystem085" ) );
        strncpy_s( found, sizeof( found ), "MaterialSystem085", _TRUNCATE );
        if ( !g_pMaterialSystem )
            g_pMaterialSystem = reinterpret_cast<IMaterialSystem*>(
                FindInterfaceVersioned( hMaterialSystem, prefixes, 3, found, sizeof( found ) ) );
        if ( !g_pMaterialSystem )
            g_pMaterialSystem = reinterpret_cast<IMaterialSystem*>(
                FindInterfaceVersioned( hEngine, prefixes, 3, found, sizeof( found ) ) );
        DIAG_INFO( "sdk: IMaterialSystem resolved as %s -> %p", found, g_pMaterialSystem );
    }

    {
        const char* prefixes[] = { "VStudioRender", "StudioRender", "IVStudioRender" };
        char found[ 64 ];
        g_pStudioRender = reinterpret_cast<IStudioRender*>( GetInterface( hStudioRender, "StudioRender027" ) );
        strncpy_s( found, sizeof( found ), "StudioRender027", _TRUNCATE );
        if ( !g_pStudioRender )
            g_pStudioRender = reinterpret_cast<IStudioRender*>(
                FindInterfaceVersioned( hStudioRender, prefixes, 3, found, sizeof( found ) ) );
        if ( !g_pStudioRender )
            g_pStudioRender = reinterpret_cast<IStudioRender*>(
                FindInterfaceVersioned( hEngine, prefixes, 3, found, sizeof( found ) ) );
        DIAG_INFO( "sdk: IStudioRender resolved as %s -> %p", found, g_pStudioRender );
    }

    DIAG_INFO( "sdk interfaces: engine=%p client=%p entityList=%p events=%p modelRender=%p modelInfo=%p materialSystem=%p studioRender=%p",
               g_pEngine, g_pClient, g_pEntityList, g_pGameEventManager,
               g_pModelRender, g_pModelInfo, g_pMaterialSystem, g_pStudioRender );
    if ( !g_pEngine || !g_pClient || !g_pEntityList || !g_pGameEventManager )
        DIAG_ERROR( "sdk: a critical interface is null (createMove/ESP will be inert)" );

    // IEngineTrace — resolved via global ptr in engine.dll
    g_pEngineTrace = IEngineTrace::Get();
    DIAG_INFO( "sdk interfaces: engineTrace=%p", g_pEngineTrace );

    // KeyValues via the exported KeyValuesSystem() (vstdlib.dll) instead of
    // stale hardcoded RVAs. See helper implementations above for the reversed
    // details (materialsystem.dll sub_1800223B0 / sub_180087180).
    if ( hMaterialSystem )
    {
        g_uMaterialSystemBase = (uintptr_t)hMaterialSystem;
        HMODULE vstdlib = GetModuleHandleA( "vstdlib.dll" );
        s_keyValuesSystem = vstdlib
            ? reinterpret_cast<KeyValuesSystemFn>( GetProcAddress( vstdlib, "KeyValuesSystem" ) )
            : nullptr;
        s_kvFindKey = reinterpret_cast<KvFindKeyFn>( g_uMaterialSystemBase + 0x87180 );
        fnKeyValues_Allocate  = &KvAllocate;
        fnKeyValues_SetName   = &KvSetName;
        fnKeyValues_SetInt    = &KvSetInt;
        fnKeyValues_SetString = &KvSetString;
        DIAG_INFO( "sdk KeyValues: KeyValuesSystem=%p FindKey=%p",
                   reinterpret_cast<void*>( s_keyValuesSystem ),
                   reinterpret_cast<void*>( s_kvFindKey ) );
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
