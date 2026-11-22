#pragma once

#include "utils/Math.hpp"
#include <Windows.h>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <mutex>
#include "sdk/EngineState.hpp"
#include "core/diagnostics/Diagnostics.hpp"

namespace SDK
{
    // ------------------------------------------------------------------
    //  Weapon data access — runtime via client.dll functions
    //
    //  sub_18025E6F0(classname) → internal index (uint16)
    //  sub_18025E6C0(index)     → weapon data pointer (char*)
    //  Weapon data struct is 0xDF0 (3568) bytes per entry
    //
    //  Key combat offsets in weapon data:
    //    +0xB14: float  Penetration
    //    +0xB18: int    Damage
    //    +0xB1C: float  HeadshotMultiplier
    //    +0xB20: float  Range
    //    +0xB24: float  RangeModifier
    //    +0xB28: int    Bullets
    //    +0x788: int    WeaponType
    //    +0x794: float  WeaponArmorRatio
    //    +0x2EC: int    NumPenetrations (at +0x2EC = 748)
    // ------------------------------------------------------------------
    using WeaponDataNameToIndexFn = unsigned short ( __fastcall* )( const char* name );
    using WeaponDataIndexToPtrFn  = char* ( __fastcall* )( unsigned short index );
    using WeaponDataInvalidIdxFn  = unsigned short ( __fastcall* )();

    inline WeaponDataNameToIndexFn fnWeaponDataNameToIndex = nullptr;
    inline WeaponDataIndexToPtrFn  fnWeaponDataIndexToPtr  = nullptr;
    inline WeaponDataInvalidIdxFn  fnWeaponDataInvalidIdx  = nullptr;

    // IsBreakableEntity — client.dll sub_1801E1790 (predicate for pen exit logic)
    using IsBreakableEntityFn = bool ( __fastcall* )( void* entity );
    inline IsBreakableEntityFn fnIsBreakableEntity = nullptr;

    // New client.dll (0x6AFA3D49) weapon netprop offsets. The whole weapon
    // class block moved -8 bytes vs the old SDK (m_szClassname 0xDDC -> 0xDD4).
    inline int nWeaponClassnameOffset = 0xDD4;   // m_szClassname in weapon entity
    // DT_BaseCSGrenade RecvProps: m_fThrowTime=0xEC8, m_flThrowStrength=0xECC.
    inline constexpr int nGrenadeThrowTimeOffset = 0xEC8;
    inline constexpr int nGrenadeThrowStrengthOffset = 0xECC;

    // Weapon data struct layout — partial mirror of the native 0xDF8-byte
    // WeaponInfo record. Offsets were re-verified from sub_180356E40
    // (weapon-script parser) in the current client.dll: everything from
    // +0xB14 onward is +4 bytes vs the old donor layout.
    struct WeaponData
    {
        uint8_t _padMaxSpeed0[0x77C];
        float   maxPlayerSpeed;      // +0x77C  MaxPlayerSpeed
        float   maxPlayerSpeedAlt;   // +0x780  MaxPlayerSpeedAlt (was wrongly +0x784)
        float   attackMoveSpeedFactor; // +0x784 AttackMoveSpeedFactor
        uint8_t _pad0[0x794 - 0x788];
        float   armorRatio;          // +0x794  WeaponArmorRatio
        uint8_t _pad1[0xB14 - 0x798];
        float   heatPerShot;         // +0xB14
        float   penetration;         // +0xB18  (was +0xB14)
        int     damage;              // +0xB1C  (was +0xB18)
        float   headshotMultiplier;  // +0xB20
        float   range;               // +0xB24
        float   rangeModifier;       // +0xB28
        int     bullets;             // +0xB2C
        float   cycleTime;           // +0xB30
        float   cycleTimeAlt;        // +0xB34
        float   spread;              // +0xB38
        float   spreadAlt;           // +0xB3C
        float   inaccuracyCrouch;    // +0xB40
        float   inaccuracyCrouchAlt; // +0xB44
        float   inaccuracyStand;     // +0xB48
        float   inaccuracyStandAlt;  // +0xB4C
        float   inaccuracyJump;      // +0xB50
        float   inaccuracyJumpAlt;   // +0xB54
        float   inaccuracyJumpInitial; // +0xB58
        float   inaccuracyJumpApex;  // +0xB5C
        float   inaccuracyLand;      // +0xB60
        float   inaccuracyLandAlt;   // +0xB64
        float   inaccuracyLadder;    // +0xB68
        float   inaccuracyLadderAlt; // +0xB6C
        float   inaccuracyFire;      // +0xB70
        float   inaccuracyFireAlt;   // +0xB74
        float   inaccuracyMove;      // +0xB78
        float   inaccuracyMoveAlt;   // +0xB7C
        float   recoveryTimeCrouch;  // +0xB80
        float   recoveryTimeStand;   // +0xB84
        float   recoveryTimeCrouchFinal; // +0xB88
        float   recoveryTimeStandFinal;  // +0xB8C
        float   inaccuracyPitch;    // +0xB90
        float   inaccuracyAltSoundThreshold; // +0xB94
    };

    // Read weapon data pointer from weapon entity's classname
    // Returns nullptr on failure
    inline const WeaponData* GetWeaponDataFromEntity( void* weaponEntity )
    {
        if ( !weaponEntity || !fnWeaponDataNameToIndex || !fnWeaponDataIndexToPtr )
            return nullptr;

        // Cache by entity pointer: rage calls this several times per command.
        static void* s_cachedEntity = nullptr;
        static const WeaponData* s_cachedData = nullptr;
        if ( s_cachedEntity == weaponEntity && s_cachedData ) return s_cachedData;

        const char* classname = reinterpret_cast<const char*>(
            reinterpret_cast<uintptr_t>( weaponEntity ) + nWeaponClassnameOffset );
        if ( !classname || !classname[0] )
            return nullptr;

        const char* shortName = classname;
        if ( shortName[0] == 'w' && shortName[1] == 'e' && shortName[2] == 'a' &&
             shortName[3] == 'p' && shortName[4] == 'o' && shortName[5] == 'n' &&
             shortName[6] == '_' )
            shortName += 7; // skip "weapon_"

        // Alias API (client+0x356620) returns 0 on failure, NOT 0xFFFF.
        // 0x217960 is the separate symbol-table invalid index and must not
        // be used to validate these results.
        unsigned short idx = fnWeaponDataNameToIndex( shortName );
        if ( idx == 0 )
        {
            // The lookup accepts both forms; retry with the full classname.
            idx = fnWeaponDataNameToIndex( classname );
            if ( idx == 0 )
            {
                static char s_lastFailed[64] = {};
                if ( strncmp( s_lastFailed, classname, sizeof( s_lastFailed ) - 1 ) != 0 )
                {
                    strncpy_s( s_lastFailed, sizeof( s_lastFailed ), classname,
                               sizeof( s_lastFailed ) - 1 );
                    DIAG_WARN( "[weapondata] lookup failed: cls='%s' short='%s'",
                               classname, shortName );
                }
                return nullptr;
            }
        }

        const WeaponData* data =
            reinterpret_cast<const WeaponData*>( fnWeaponDataIndexToPtr( idx ) );
        s_cachedEntity = weaponEntity;
        s_cachedData   = data;
        return data;
    }

} // namespace SDK
