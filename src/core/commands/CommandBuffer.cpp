#include "core/commands/CommandBuffer.hpp"
#include "sdk/EngineState.hpp"
#include "sdk/build/CssoBuild.hpp"

using namespace SDK;

CUserCmd* Commands::CommandBuffer::Find(int sequence) const
{
    if (!m_input || sequence < 0) return nullptr;
    auto* ring = *reinterpret_cast<CUserCmd**>(
        reinterpret_cast<uintptr_t>(m_input) + CINPUT_OFFSET_COMMANDS);
    if (!ring) return nullptr;
    auto* command = &ring[sequence % MULTIPLAYER_BACKUP];
    return command->command_number == sequence ? command : nullptr;
}

CVerifiedUserCmd* Commands::CommandBuffer::Verified(int sequence) const
{
    if (!m_input || sequence < 0) return nullptr;
    auto* ring = *reinterpret_cast<CVerifiedUserCmd**>(
        reinterpret_cast<uintptr_t>(m_input) + CINPUT_OFFSET_VERIFIED);
    return ring ? &ring[sequence % MULTIPLAYER_BACKUP] : nullptr;
}

bool Commands::CommandBuffer::Synchronize(int sequence, CrcFn crc, CopyFn copy, ScrambleFn scramble) const
{
    if (!crc || !copy || !scramble || !g_uClientBase) return false;
    auto* command = Find(sequence);
    auto* verified = Verified(sequence);
    if (!command || !verified) return false;

    // Match native CInput::CreateMove finalization (client+0x2642B0):
    // 1) CRC the command
    // 2) scramble CRC bytes into command fields at +0x6D,+0x5C,+0x10,+0x00
    // 3) field-wise copy command into global last-usercmd buffer (client+0x9A0570)
    // 4) field-wise copy command into verified slot
    // 5) store CRC at verified+0x74
    const uint32_t checksum = crc(command);
    const auto* bytes = reinterpret_cast<const uint8_t*>(&checksum);

    scramble(&command->field_D, &bytes[0]);
    scramble(&command->field_C, &bytes[1]);
    scramble(&command->field_B, &bytes[2]);
    scramble(&command->field_A, &bytes[3]);

    auto* lastUserCmd = reinterpret_cast<void*>(g_uClientBase + Build::Commands::LastUserCmd);
    copy(lastUserCmd, command);
    copy(&verified->cmd, command);
    verified->crc = static_cast<int>(checksum);
    return true;
}

bool Commands::CommandBuffer::SynchronizeNative(int sequence) const
{
    if (!g_uClientBase) return false;
    return Synchronize(sequence,
        reinterpret_cast<CrcFn>(g_uClientBase + Build::Commands::Crc),
        reinterpret_cast<CopyFn>(g_uClientBase + Build::Commands::VerifiedCopy),
        reinterpret_cast<ScrambleFn>(g_uClientBase + Build::Commands::CrcScramble));
}
