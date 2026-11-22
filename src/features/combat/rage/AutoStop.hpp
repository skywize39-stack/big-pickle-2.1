#pragma once

namespace SDK { struct WeaponData; }

namespace AutoStop
{
    float ResolveMaxSpeed(const SDK::WeaponData* weaponData, bool scoped);

    // Apply a finite current-velocity correction in command-yaw coordinates.
    // Returns false for invalid input or a movement guard; never predicts.
    bool ApplyMovement(void* pCmd, void* pLocalPlayer, float viewYaw,
        float maxSpeed, bool forceAccuracy);
}
