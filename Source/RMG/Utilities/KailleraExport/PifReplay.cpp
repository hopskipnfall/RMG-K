#include "PifReplay.hpp"

#include <RMG-Core/Cheats.hpp>
#include "ReplayHook.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace KailleraExport
{

enum
{
    JCMD_STATUS = 0x00,
    JCMD_CONTROLLER_READ = 0x01,
    JCMD_PAK_READ = 0x02,
    JCMD_PAK_WRITE = 0x03,
    JCMD_RESET = 0xFF
};

static const KrecData* s_KrecData = nullptr;
static int s_InputFrameIndex = 0;
static bool s_SyncedThisFrame = false;
static bool s_ReplayFinished = false;
static uint32_t s_CachedInput[4] = {};
static int s_CachedNumPlayers = 0;
static EmulatorProxy* s_Emulator = nullptr;
static size_t s_NextCheatChange = 0;
static std::vector<CoreCheat> s_ActiveCheats;
// the codes each cheat in s_ActiveCheats was last added with, by name
static std::map<std::string, std::vector<std::pair<uint32_t, int32_t>>> s_ActiveCheatCodes;

// Tells the .rmgr writer which cheats are on: they go straight to this
// export's own core, so RMG-Core's own cheat list never sees them.
static void PublishActiveCheats()
{
    std::vector<std::array<uint32_t, 3>> codes;
    uint32_t cheatIndex = 0;
    for (const CoreCheat& cheat : s_ActiveCheats)
    {
        auto it = s_ActiveCheatCodes.find(cheat.Name);
        if (it == s_ActiveCheatCodes.end())
        {
            continue;
        }
        for (const auto& [address, value] : it->second)
        {
            codes.push_back({cheatIndex, address, static_cast<uint32_t>(value)});
        }
        cheatIndex++;
    }
    ReplaySetAppliedCheatsOverride(codes);
}

static bool ExtractCheatCodes(const CoreCheat& cheat, std::vector<std::pair<uint32_t, int32_t>>& out)
{
    out.clear();
    for (const CoreCheatCode& code : cheat.CheatCodes)
    {
        int32_t value = code.Value;
        if (code.UseOptions)
        {
            if (cheat.CheatOptions.empty() ||
                !CoreCombineCheatCodeAndOption(code, cheat.CheatOptions.front(), value))
            {
                return false;
            }
        }
        out.emplace_back(code.Address, value);
    }
    return !out.empty();
}

// Switches to the cheats of every cheat record at or before input record
// `record` that hasn't been switched to yet, in order.
static void ApplyCheatChanges(int record)
{
    if (s_KrecData == nullptr || s_Emulator == nullptr)
    {
        return;
    }

    const auto& changes = s_KrecData->cheatChanges;
    while (s_NextCheatChange < changes.size() && changes[s_NextCheatChange].record <= record)
    {
        std::vector<CoreCheat> wanted;
        if (CoreDeserializeNetplayCheats(changes[s_NextCheatChange].payload, wanted))
        {
            std::vector<CoreCheat> next;
            std::vector<std::pair<uint32_t, int32_t>> codes;
            for (const CoreCheat& cheat : wanted)
            {
                if (!ExtractCheatCodes(cheat, codes))
                {
                    continue;
                }
                next.erase(
                    std::remove_if(next.begin(), next.end(),
                        [&cheat](const CoreCheat& other) { return other.Name == cheat.Name; }),
                    next.end());
                const auto onNow = std::find_if(s_ActiveCheats.begin(), s_ActiveCheats.end(),
                    [&cheat](const CoreCheat& other) { return other.Name == cheat.Name; });
                if (onNow != s_ActiveCheats.end() && *onNow == cheat)
                {
                    next.push_back(cheat);
                    continue;
                }
                if (s_Emulator->addCheat(cheat.Name, codes))
                {
                    s_ActiveCheatCodes[cheat.Name] = codes;
                    next.push_back(cheat);
                }
            }
            for (const CoreCheat& cheat : s_ActiveCheats)
            {
                const bool stays = std::any_of(next.begin(), next.end(),
                    [&cheat](const CoreCheat& other) { return other.Name == cheat.Name; });
                if (!stays)
                {
                    s_Emulator->disableCheat(cheat.Name);
                }
            }
            s_ActiveCheats = std::move(next);
        }
        s_NextCheatChange++;
        PublishActiveCheats();
    }
}

void InitializePifReplay(const KrecData* krecData, EmulatorProxy* emulator)
{
    s_KrecData = krecData;
    s_Emulator = emulator;
    s_NextCheatChange = 0;
    s_ActiveCheats.clear();
    s_ActiveCheatCodes.clear();
    ApplyCheatChanges(0);
    s_InputFrameIndex = 0;
    s_SyncedThisFrame = false;
    s_ReplayFinished = false;
    s_CachedNumPlayers = 0;
    memset(s_CachedInput, 0, sizeof(s_CachedInput));
}

void ResetPifReplayFrameSync(void)
{
    s_SyncedThisFrame = false;
}

int GetPifReplayFrameIndex(void)
{
    return s_InputFrameIndex;
}

bool IsPifReplayFinished(void)
{
    return s_ReplayFinished;
}

void PifReplayCallback(struct pif* pifState)
{
    if (s_KrecData == nullptr || pifState == nullptr || s_ReplayFinished)
    {
        return;
    }

    int numPlayers = s_KrecData->header.numPlayers;
    if (numPlayers < 1)
    {
        numPlayers = 1;
    }
    if (numPlayers > 4)
    {
        numPlayers = 4;
    }

    const bool isControllerRead =
        (pifState->channels[0].tx != nullptr &&
         pifState->channels[0].tx_buf != nullptr &&
         pifState->channels[0].tx_buf[0] == JCMD_CONTROLLER_READ &&
         pifState->channels[0].rx_buf != nullptr);

    if (isControllerRead && !s_SyncedThisFrame)
    {
        s_SyncedThisFrame = true;

        // cheats switched at this input record, before it is read
        ApplyCheatChanges(s_InputFrameIndex);

        const int bytesPerFrame = numPlayers * 4;
        const int offset = s_InputFrameIndex * bytesPerFrame;

        if (offset + bytesPerFrame <= static_cast<int>(s_KrecData->inputData.size()))
        {
            s_CachedNumPlayers = numPlayers;
            for (int i = 0; i < numPlayers; ++i)
            {
                const uint8_t* source = s_KrecData->inputData.data() + offset + i * 4;
                memcpy(&s_CachedInput[i], source, 4);
            }
            s_InputFrameIndex++;
        }
        else
        {
            s_ReplayFinished = true;
            s_CachedNumPlayers = 0;
            memset(s_CachedInput, 0, sizeof(s_CachedInput));
            return;
        }
    }

    for (int i = 0; i < numPlayers; ++i)
    {
        if (pifState->channels[i].tx == nullptr || pifState->channels[i].rx == nullptr ||
            pifState->channels[i].tx_buf == nullptr)
        {
            continue;
        }

        *pifState->channels[i].rx &= ~0xC0;

        const uint8_t command = pifState->channels[i].tx_buf[0];
        if (command == JCMD_STATUS || command == JCMD_RESET)
        {
            if (pifState->channels[i].rx_buf != nullptr)
            {
                const uint16_t type = 0x0500;
                pifState->channels[i].rx_buf[0] = static_cast<uint8_t>(type >> 0);
                pifState->channels[i].rx_buf[1] = static_cast<uint8_t>(type >> 8);
                pifState->channels[i].rx_buf[2] = 0;
            }
        }
        else if (command == JCMD_CONTROLLER_READ)
        {
            if (pifState->channels[i].rx_buf != nullptr && i < s_CachedNumPlayers)
            {
                pifState->channels[i].rx_buf[0] = static_cast<uint8_t>((s_CachedInput[i] >> 24) & 0xFF);
                pifState->channels[i].rx_buf[1] = static_cast<uint8_t>((s_CachedInput[i] >> 16) & 0xFF);
                pifState->channels[i].rx_buf[2] = static_cast<uint8_t>((s_CachedInput[i] >> 8) & 0xFF);
                pifState->channels[i].rx_buf[3] = static_cast<uint8_t>(s_CachedInput[i] & 0xFF);
            }
        }
        else if (command == JCMD_PAK_READ)
        {
            if (pifState->channels[i].rx_buf != nullptr)
            {
                pifState->channels[i].rx_buf[32] = 255;
            }
        }
        else if (command == JCMD_PAK_WRITE)
        {
            if (pifState->channels[i].rx_buf != nullptr)
            {
                pifState->channels[i].rx_buf[0] = 255;
            }
        }
    }
}

} // namespace KailleraExport
