#pragma once
#include <cstdint>

// Addresses belong to the supplied CSSO x64 binaries, not to the donor SDK.
// A new game build requires new reverse evidence and native prediction tests.
namespace SDK::Build
{
    struct ModuleIdentity { uint32_t timestamp; uint32_t imageSize; };
    // Read from the PE headers of the binaries that are actually loaded.
    // client.dll was replaced again (2026-11-15): 0x6AFA4B5D -> 0x6AFA3D49.
    //   client.dll  timestamp 0x6AFA3D49, SizeOfImage 0x6E87000
    //   engine.dll  timestamp 0x6AF83F15, SizeOfImage 0x6E3B000
    inline constexpr ModuleIdentity Client{0x6AFA3D49, 0x6E87000};
    inline constexpr ModuleIdentity Engine{0x6AF83F15, 0x6E3B000};

    namespace Commands
    {
        // New client.dll RVAs (recovered by pattern scan from the loaded binary).
        // CRC32 of a CUserCmd; called by CreateMove before verified sync.
        inline constexpr uintptr_t Crc = 0x2BFF80;
        // Field-wise copy (dest, src) into the verified ring / last-usercmd buffer.
        inline constexpr uintptr_t VerifiedCopy = 0x2BFE90;
        // Encodes one CRC byte into a ScrambledByte field; 4 calls after CRC.
        inline constexpr uintptr_t CrcScramble = 0x265700;
        // Global last-user command buffer (.data address is unchanged by the update).
        inline constexpr uintptr_t LastUserCmd = 0x9A0570;
    }
    namespace LagCompensation
    {
        // NET_Tick -> CClientState::ProcessTick (engine+0x21D380) ->
        // CClockDriftMgr::SetServerTick (engine+0x18B7D0).
        // engine+0x90F20 forwards stages 0..6 through [client vtable+0x118].
        inline constexpr uintptr_t ClientInterface = 0x6DA52F8;
        inline constexpr int FrameStageSlot = 35;
        inline constexpr uintptr_t ServerTick = 0x6AE1300;
        inline constexpr uintptr_t NetChannel = 0x6AE1170;
        inline constexpr uintptr_t NetChannelVtable = 0x55C828;
        inline constexpr uintptr_t Latency = 0x24E6E0;
        inline constexpr uintptr_t Interpolation = 0xFAF70;
        // Defaults in the supplied server.dll. These are NOT advertised by
        // remote servers; a locally registered server ConVar overrides them.
        inline constexpr float DefaultMaxUnlag = 1.f;
        inline constexpr float DefaultTeleportDistance = 64.f;
        inline constexpr float ServerTolerance = .2f;
    }
    namespace Weapons
    {
        // client RecvProp registration +0x306695 and primary fire +0x30CB26.
        inline constexpr uintptr_t RecoilIndex = 0xE24;
    }
    namespace Animation
    {
        // client+0x311D10 = C_CSPlayer::UpdateClientAnimState (vtable 265).
        // Its local branch feeds live view angles into the animation state;
        // the remote branch uses m_angEye (+0x8614/0x8618) + aim punch.
        // client+0x34BE20 = CCSPlayerAnimState::Update(animstate, yaw, pitch, a4)
        // is the single call both branches share. animstate+0x58 = owner.
        inline constexpr uintptr_t UpdateClientAnimState = 0x311D10;
        inline constexpr uintptr_t AnimStateUpdate       = 0x34BE20;
        inline constexpr uintptr_t PlayerAnimState       = 0x8450;   // C_CSPlayer::m_pAnimState
        inline constexpr uintptr_t EyeAngles             = 0x8614;   // m_angEye[0],[1] (floats)
        inline constexpr uintptr_t AnimStateOwner        = 0x58;
        // CCSPlayerAnimState::Update stores its normalized arguments here.
        // At +0x34C2CF it passes the QAngle at state+0x84 to SetAbsAngles;
        // the middle component (+0x88) is the rendered feet/body yaw.
        inline constexpr uintptr_t AnimStateEyeYaw       = 0x7C;
        inline constexpr uintptr_t AnimStateEyePitch     = 0x80;
        inline constexpr uintptr_t AnimStateRenderYaw    = 0x88;
        // C_BaseEntity::SetAbsAngles stores QAngle yaw at entity+0x414.
        inline constexpr uintptr_t AbsAnglesYaw          = 0x414;
    }
    namespace Camera
    {
        // CInput::CAM_Think (client+0x25D4E0) sv_cheats gate at client+0x25D59B:
        // 75 35 = jnz (native), EB 35 = jmp (always skip the forced firstperson).
        inline constexpr uintptr_t CheatGate = 0x25D59B;
        inline constexpr uint8_t   CheatGateNative  = 0x75;
        inline constexpr uint8_t   CheatGatePatched = 0xEB;
        inline constexpr uintptr_t ThirdPersonFlag = 0x6CCDA84; // word_186CCDA84
    }
    namespace Prediction
    {
        // Re-reversed for client 0x6AFA3D49 / engine 0x6AF83F15.
        inline constexpr uintptr_t Object = 0x9A1100;
        inline constexpr uintptr_t Vtable = 0x811300;
        inline constexpr uintptr_t Update = 0x29B040;
        // CPrediction vtable[17]. ABI: (prediction, player, cmd, moveHelper).
        inline constexpr uintptr_t RunCommand = 0x299DA0;
        inline constexpr uintptr_t LastFrame = 0x10;      // verified unchanged
        inline constexpr uintptr_t PredictedCount = 0x14; // verified unchanged
        inline constexpr uintptr_t EngineInterface = 0x6DA52D8;
        inline constexpr uintptr_t Signon = 0x6AE129C;
        inline constexpr uintptr_t DeltaTick = 0x6AE1308;
        inline constexpr uintptr_t LastOutgoing = 0x6AE9E64;
        inline constexpr uintptr_t Choked = 0x6AE9E68;
        inline constexpr uintptr_t Acknowledged = 0x6AE9E6C;
        inline constexpr uintptr_t Input = 0x82EC90;      // unused: verified via CInput vtable instead
        // client+0x81CC50 was a code-pointer table; the real gpGlobals pointer
        // is written by client Init() at client+0x95F6A8 and points to
        // engine+0x681EC0. Field offsets +0xC/+0x10/+0x1C confirmed unchanged.
        inline constexpr uintptr_t Globals = 0x95F6A8;
    }
    namespace Networking
    {
        // Reversed from the supplied engine.dll (timestamp 0x6AF83F15).
        // CL_Move(float accumulatedExtraSamples, bool finalTick) uses XMM0/DL,
        // reads Signon/NetChannel, and owns LastOutgoing/Choked above.
        inline constexpr uintptr_t ClMove = 0x0E2AB0;
        // `test bl, bl` at engine+0x0E2C90 guards CL_Move's state-6 send path.
        // Patched to `xor bl, bl` to force the choked-command branch.
        inline constexpr uintptr_t ClMoveChokeTest = 0x0E2C90;
        // CNetChan::SendDatagram is the only function referencing both
        // "CNetChan::SendDatagram:" overflow strings and writing the packet
        // header from +0x10 (in seq) / +0x1C (in reliable state).
        inline constexpr uintptr_t SendDatagram = 0x24BCD0;
    }
}
