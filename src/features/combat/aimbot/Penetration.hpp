#pragma once

#include "sdk/SDK.hpp"
#include "features/combat/aimbot/LagRecord.hpp"

struct PenetrationResult
{
    bool   visible;
    bool   penetrate;
    float  damage;
    int    hitgroup;
    float  distance;
};

namespace Penetration
{
    PenetrationResult Calculate(
        void* localPlayer,
        void* targetEntity,
        const Vec3& eyePos,
        const Vec3& targetPos,
        const SDK::WeaponData* wepInfo,
        const HitboxInfo* expectedHitbox = nullptr,
        int expectedHitgroup = -1,
        // Historical hitboxes are absent from the live collision tree and may
        // use stored geometry. Live poses require real trace contact.
        bool allowGeometryOnly = false );

    float GetEstimatedDamage(
        void* localPlayer,
        void* targetEntity,
        const Vec3& eyePos,
        const Vec3& targetPos,
        float currentDamage,
        const SDK::WeaponData* wepInfo );

    // Pure segment-vs-capsule/oriented-box geometry, sharing the exact entry
    // calculation below. Supports recorded shapes without entity rewinds.
    bool CanHit( const Vec3& start, const Vec3& end, const HitboxInfo& hb );

    // Fraction (0..1) along start->end where the segment first enters the
    // hitbox (capsule or oriented box), -1 when it misses.
    float HitboxEntryFraction( const Vec3& start, const Vec3& end, const HitboxInfo& hb );

    // Hitchance uses the exact selected rage aimpoint for its ray direction.
    // Clear-line seeds use target hitbox geometry; wallbang seeds additionally
    // run the actual penetration path to the selected point, so an angular
    // offset that is blocked by a different wall thickness cannot be counted
    // as a hit locally and become a server miss.
    float CheckHitchance(
        void* weapon,
        void* localPlayer,
        void* targetEntity,
        const Vec3& eyePos,
        const Vec3& aimAngle,
        const Vec3& aimPoint,
        const SDK::WeaponData* wepInfo,
        float hitChanceCfg,
        const HitboxInfo* targetHitboxes,
        int numTargetHitboxes,
        const HitboxInfo* selectedHitbox,
        int selectedHitgroup,
        bool requirePenetration,
        float inaccuracyOverride = -1.f,
        float minimumDamage = 1.f );

    // Test the one spread seed carried by the current CUserCmd. Hitchance is
    // a population probability and may legitimately pass at 80% while this
    // particular command belongs to the remaining 20%. The fire path uses
    // this after HC so it waits for a seed that really reaches the selected
    // hitbox (and, for a wallbang, still has enough damage).
    bool CheckSpreadSeed(
        int randomSeed,
        void* weapon,
        void* localPlayer,
        void* targetEntity,
        const Vec3& eyePos,
        const Vec3& aimAngle,
        const SDK::WeaponData* wepInfo,
        const HitboxInfo& selectedHitbox,
        int selectedHitgroup,
        bool requirePenetration,
        bool allowGeometryOnly,
        float minimumDamage,
        PenetrationResult* result = nullptr );

    // Expose the seed-based spread simulation so other features (record-based
    // hit chance) can reuse the same per-seed offset without duplicating the
    // vstdlib RandomSeed/RandomFloat plumbing.
    bool SpreadOffset( int seed, float inaccuracy, float spread, Vec2& out, void* weapon = nullptr );

    // Real accuracy/spread sources for this client.dll build:
    //  GetInaccuracy = client.dll+0x3CFC50, float(weapon), used by the native
    //                  FX_FireBullets path (penalty + movement/stance terms).
    //  Spread        = WeaponData + 0xB38 + mode*4 (Spread/SpreadAlt), loaded
    //                  directly by the native fire path.
    //  client.dll+0x1AF4B0 reads weapon+0x1364, but is not the spread source
    //  used by FX_FireBullets in this build.
    //  UpdateAccuracy = unresolved; leave null and fail closed.
    float GetInaccuracy( void* weapon );
    float GetSpread( void* weapon );
    void  UpdateAccuracy( void* weapon );
}
