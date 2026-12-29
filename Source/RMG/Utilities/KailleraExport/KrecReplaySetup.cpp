#include "KrecReplaySetup.hpp"

#include "PifReplay.hpp"
#include "n02_client.h"

#include <RMG-Core/Compression.hpp>
#include <RMG-Core/Directories.hpp>
#include <RMG-Core/Error.hpp>
#include <RMG-Core/NetplayControllers.hpp>
#include <RMG-Core/NetplaySave.hpp>
#include <RMG-Core/RomSettings.hpp>

#include <algorithm>
#include <map>

namespace KailleraExport
{

std::filesystem::path KrecReplayPluginPath(const char* category, const char* fileName)
{
    std::filesystem::path pluginDirectory = CoreGetPluginDirectory();
    pluginDirectory /= category;
    pluginDirectory /= fileName;
    return pluginDirectory;
}

bool RequireReplayFile(const std::filesystem::path& path,
                                const char* label,
                                std::string* errorMessage)
{
    std::error_code errorCode;
    if (std::filesystem::exists(path, errorCode))
    {
        return true;
    }

    if (errorMessage != nullptr)
    {
        *errorMessage = std::string("Missing ") + label + ": " + path.string();
    }
    return false;
}

bool CopyReplayFileIfPresent(const std::filesystem::path& source, const std::filesystem::path& target)
{
    std::error_code errorCode;
    if (!std::filesystem::exists(source, errorCode))
    {
        return false;
    }

    std::filesystem::create_directories(target.parent_path(), errorCode);
    std::filesystem::copy_file(
        source,
        target,
        std::filesystem::copy_options::overwrite_existing,
        errorCode);
    return !errorCode;
}

bool SetUpKrecReplay(EmulatorProxy& emulator, KrecData& krecData, const std::filesystem::path& romPath,
                     KrecReplaySetup& setup, std::string* errorMessage)
{
    // A match that started from save data has to replay from it too.
    {
        CoreNetplaySaveData saveData;
        if (!krecData.saveData.empty() &&
            !CoreDeserializeNetplaySaveData(krecData.saveData, saveData))
        {
            if (errorMessage != nullptr)
            {
                *errorMessage = "The replay's save data is damaged";
            }
            return false;
        }
        std::vector<std::vector<uint8_t>> kinds(saveData.Kinds.begin(), saveData.Kinds.end());
        if (!emulator.setSaveData(kinds))
        {
            if (errorMessage != nullptr)
            {
                *errorMessage = "Failed to set the replay's save data";
            }
            return false;
        }
    }

    // On the host's per-game ROM settings, when the match ran on those.
    if (!krecData.romSettings.empty())
    {
        CoreNetplayRomSettings romSettings;
        if (!CoreDeserializeNetplayRomSettings(krecData.romSettings, romSettings) ||
            !emulator.setRomSettings(romSettings.SaveType, romSettings.DisableExtraMem, romSettings.TransferPak,
                                     romSettings.CountPerOp, romSettings.SiDMADuration))
        {
            if (errorMessage != nullptr)
            {
                *errorMessage = "Failed to set the replay's ROM settings";
            }
            return false;
        }
    }

    // On its own controllers, when the match had them: its ports with their
    // paks, or without any when the file has no record.
    if (krecData.sessionControllers)
    {
        CoreNetplayControllers controllers;
        if (!krecData.controllers.empty() &&
            !CoreDeserializeNetplayControllers(krecData.controllers, controllers))
        {
            if (errorMessage != nullptr)
            {
                *errorMessage = "The replay's controllers are damaged";
            }
            return false;
        }
        unsigned char paks[4] = {};
        for (size_t i = 0; i < controllers.Paks.size(); i++)
        {
            paks[i] = static_cast<unsigned char>(controllers.Paks[i]);
        }
        if (!emulator.setSessionControllers(std::clamp(krecData.header.numPlayers, 1, 4), paks))
        {
            if (errorMessage != nullptr)
            {
                *errorMessage = "Failed to set the replay's controllers";
            }
            return false;
        }
    }

    // And with the game options it was played with: by id, made from this
    // client's pack for this ROM.
    {
        CoreNetplayGameOptions gameOptions;
        std::string romMd5;
        if ((!krecData.gameOptions.empty() &&
             !CoreDeserializeNetplayGameOptions(krecData.gameOptions, gameOptions, true)) ||
            (!gameOptions.IsEmpty() &&
             (!emulator.romMd5(romMd5) || !CoreResolveNetplayGameOptions(romMd5, gameOptions, true))))
        {
            const std::string error = !gameOptions.IsEmpty() && romMd5.empty()
                ? "Failed to read the ROM's MD5 for the replay's game options" : CoreGetError();
            if (errorMessage != nullptr)
            {
                *errorMessage = error;
            }
            return false;
        }
        std::vector<CoreGameOptionPatch> patches;
        for (const CoreNetplayGameOption& option : gameOptions.Options)
        {
            patches.insert(patches.end(), option.Patches.begin(), option.Patches.end());
        }
        if (!emulator.patchRom(patches))
        {
            if (errorMessage != nullptr)
            {
                *errorMessage = "The replay's game options don't fit this ROM";
            }
            return false;
        }
        if (!emulator.setExtraRam(gameOptions.ExtraRam))
        {
            if (errorMessage != nullptr)
            {
                *errorMessage = "Failed to set the replay's extra RAM";
            }
            return false;
        }
        setup.gameOptions = std::move(gameOptions.Options);
    }

    // Then its game fixes, as CoreApplyGameFixes does: each where this ROM
    // still has the code it fixes.
    {
        uint32_t gameFixes = 0;
        if (!krecData.gameFixes.empty() && !CoreDeserializeNetplayGameFixes(krecData.gameFixes, gameFixes, true))
        {
            const std::string error = CoreGetError();
            if (errorMessage != nullptr)
            {
                *errorMessage = error;
            }
            return false;
        }
        if (gameFixes != 0)
        {
            // by fix, as CoreApplyGameFixes hashes them: a ROM may have the code more than once
            std::map<uint32_t, std::vector<CoreGameOptionPatch>> applied;
            for (const CoreGameFix& fix : CoreFindGameFixes(romPath, gameFixes))
            {
                if (emulator.patchRom(fix.Patches))
                {
                    auto& patches = applied[fix.Id];
                    patches.insert(patches.end(), fix.Patches.begin(), fix.Patches.end());
                }
            }
            for (const auto& [id, patches] : applied)
            {
                setup.gameFixes.push_back({ id, CoreHashGameOptionPatches(patches, 0) });
            }
        }
    }

    // And its host's cheats, as CoreApplyNetplayCheats does: one whose option
    // is missing is left out, as it was in the match.
    {
        std::vector<CoreCheat> cheats;
        std::string error;
        if (!krecData.cheats.empty() && !CoreDeserializeReplayCheats(krecData.cheats, cheats))
        {
            error = CoreGetError();
        }
        // with the limits a match and its playback have
        else if (!CoreSetNetplayCheats(cheats))
        {
            error = CoreGetError();
        }
        std::vector<CoreCheatCode> codes;
        uint32_t cheatIndex = 0;
        for (const CoreCheat& cheat : cheats)
        {
            if (!error.empty() || !CoreGetNetplayCheatCodes(cheat, codes))
            {
                continue;
            }
            if (!emulator.addCheat(cheat.Name, codes))
            {
                error = "Failed to set the replay's cheats";
                break;
            }
            for (const CoreCheatCode& code : codes)
            {
                setup.cheats.push_back({ cheatIndex, code.Address, static_cast<uint32_t>(code.Value) });
            }
            cheatIndex++;
        }
        if (!error.empty())
        {
            if (errorMessage != nullptr)
            {
                *errorMessage = error;
            }
            return false;
        }
    }

    // A late joiner's replay starts from the state they joined from. From
    // the file, so bounded before anything is allocated for it.
    std::vector<unsigned char>& joinState = setup.joinState;
    joinState.clear();
    if (!krecData.joinState.empty())
    {
        uint32_t stateSize = 0;
        if (n02::krecJoinStateSize(krecData.joinState, stateSize))
        {
            joinState.resize(stateSize);
            if (!CoreZlibInflateExact(krecData.joinState.data() + 4, krecData.joinState.size() - 4,
                                      joinState.data(), joinState.size()))
            {
                joinState.clear();
            }
        }
        if (joinState.empty())
        {
            if (errorMessage != nullptr)
            {
                *errorMessage = "The replay's game state is damaged";
            }
            return false;
        }
        std::string().swap(krecData.joinState);
    }

    // A lobby match's replay needs the interrupt timing the match had.
    if (!emulator.setRollbackMatchTiming(krecData.lobbyMatch))
    {
        if (errorMessage != nullptr)
        {
            *errorMessage = "The core can't play the replay with its match's timing";
        }
        return false;
    }

    InitializePifReplay(&krecData);
    if (!joinState.empty())
    {
        SetPifReplayJoinState(emulator.coreDoCommand, &joinState);
    }
    emulator.setPifCallback(PifReplayCallback);
    return true;
}

} // namespace KailleraExport
