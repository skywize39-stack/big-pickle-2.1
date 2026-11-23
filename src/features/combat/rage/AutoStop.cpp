#include "features/combat/rage/AutoStop.hpp"
#include "sdk/SDK.hpp"
#include <cmath>
#include <algorithm>

using namespace SDK;

namespace AutoStop
{
    float ResolveMaxSpeed(const WeaponData* data,bool scoped)
    {
        if(!data)return 0.f;
        const float speed=scoped&&data->maxPlayerSpeedAlt>1.f ?
            data->maxPlayerSpeedAlt:data->maxPlayerSpeed;
        return std::isfinite(speed)&&speed>1.f?speed:0.f;
    }

    // Reference stop-to-speed bands, using current planar entity velocity.
    // Called before prediction; movement never probes or refreshes prediction.
    bool ApplyMovement(void* pCmd,void* pLocalPlayer,float yaw,float maxSpeed,float targetSpeed)
    {
        if(!pCmd||!pLocalPlayer||!std::isfinite(yaw)||!std::isfinite(maxSpeed)||
           !std::isfinite(targetSpeed)||maxSpeed<=1.f)return false;
        auto* cmd=reinterpret_cast<CUserCmd*>(pCmd);
        auto* local=reinterpret_cast<C_BaseEntity*>(pLocalPlayer);
        if(!(local->GetFlags()&FL_ONGROUND)||(cmd->buttons&IN_JUMP))return false;
        const float target=(std::clamp)(targetSpeed,0.f,maxSpeed);
        const Vec3 velocity = local->GetVelocity();
        const float speed=std::hypot(velocity.x,velocity.y);
        if(!std::isfinite(speed))return false;
        // Convert between native wish speed and command units only once.
        // Existing input is already in command units: compensating all input
        // after limiting it would amplify small held wishes while crouching.
        const float duck = *reinterpret_cast<const float*>(
            reinterpret_cast<uintptr_t>(local) + nDuckAmountOffset);
        const float duckFactor = std::isfinite(duck) && duck >= 0.f && duck <= 1.f
            ? 1.f - .66f*duck : 1.f;
        // Inside the band, limit held input instead of amplifying it.
        // Full stop removes held input even when already stationary.
        if(speed>target+.001f)
        {
            const float velocityYaw=std::atan2(velocity.y,velocity.x);
            const float angle=yaw*(3.14159265359f/180.f)-velocityYaw;
            // Full opposite wish is needed for a pistol to enter its accuracy
            // band over the short weapon-ready window. The engine performs the
            // actual movement clamp/acceleration.
            const float amount=450.f/duckFactor;
            cmd->forwardmove.Encode(-std::cos(angle)*amount);
            cmd->sidemove.Encode(-std::sin(angle)*amount);
            cmd->upmove.Encode(0.f);
        }
        else
        {
            // Current velocity is inside the band; limit held wish movement.
            const float forward=cmd->forwardmove.Decode(),side=cmd->sidemove.Decode();
            const float wishLength=std::sqrt(forward*forward+side*side);
            if(!std::isfinite(wishLength)||wishLength<=.0001f)
            { return true; }
            const float rad=yaw*(3.14159265359f/180.f),cs=std::cos(rad),sn=std::sin(rad);
            const float wishX=(cs*forward+sn*side)/wishLength;
            const float wishY=(sn*forward-cs*side)/wishLength;
            const float current=velocity.x*wishX+velocity.y*wishY;
            const float limit=(std::clamp)(current+(target-speed),0.f,maxSpeed);
            const float ratio=(std::min)(1.f,limit/(wishLength*duckFactor));
            cmd->forwardmove.Encode(forward*ratio);
            cmd->sidemove.Encode(side*ratio);
            cmd->upmove.Encode(0.f);
        }
        return true;
    }
}
