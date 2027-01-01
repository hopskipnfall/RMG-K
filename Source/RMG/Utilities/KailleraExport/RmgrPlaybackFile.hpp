#pragma once

#include <RMG-Core/Cheats.hpp>
#include <RMG-Core/GameOptions.hpp>
#include <RMG-Core/NetplaySave.hpp>
#include <RMG-Core/Replay/MatchPlayback.hpp>
#include <RMG-Core/RomSettings.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace KailleraExport
{

// A .rmgr file as a player of its match needs it: what the emulator is set up
// with before the ROM boots, and what MatchPlayback then plays.
struct RmgrPlaybackFile
{
    rmgk::replay::smash64::MatchPlaybackSetup setup;
    std::array<std::string, 4> playerNames;
    // "replayable", "unknown" or "unsupported"
    std::string replayability;
    std::vector<std::string> reasons;
    bool aborted = false;
    std::uint64_t recordedAtEpochMillis = 0;
    // the controllers to plug in
    int controllers = 2;

    CoreNetplayRomSettings romSettings;
    int countPerOpDenomPot = 0;
    // in the core's byte order
    CoreNetplaySaveData saveData;
    std::vector<CoreCheat> cheats;
    // CoreGameFix* bits, and each fix's hash as it was applied
    std::uint32_t gameFixes = 0;
    std::vector<std::pair<std::uint32_t, std::uint64_t>> gameFixHashes;
    // to be resolved with CoreResolveNetplayGameOptions
    CoreNetplayGameOptions gameOptions;
};

// False, saying why, for a file whose match can't be played.
bool ReadRmgrPlaybackFile(const std::filesystem::path& path, RmgrPlaybackFile& file, std::string& error);

} // namespace KailleraExport
