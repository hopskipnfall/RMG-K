#pragma once

#include "EmulatorProxy.hpp"
#include "KrecParser.hpp"

#include <RMG-Core/Cheats.hpp>
#include <RMG-Core/GameFixes.hpp>
#include <RMG-Core/GameOptions.hpp>

#include <filesystem>
#include <string>
#include <vector>

namespace KailleraExport
{

// What a krec's exports (MP4 and .rmgr) share: finding the emulator's files,
// and setting its core up as the match had it.

std::filesystem::path KrecReplayPluginPath(const char* category, const char* fileName);
bool RequireReplayFile(const std::filesystem::path& path, const char* label, std::string* errorMessage);
bool CopyReplayFileIfPresent(const std::filesystem::path& source, const std::filesystem::path& target);

// What SetUpKrecReplay changed.
struct KrecReplaySetup
{
    // The state a late joiner's replay starts from. The core reads it when the
    // game first reads a controller, so it must outlive the export.
    std::vector<unsigned char> joinState;
    std::vector<CoreNetplayGameOption> gameOptions;
    std::vector<CoreAppliedGameFix> gameFixes;
    std::vector<CoreAppliedCheatCode> cheats;
};

// Call with the ROM open and the plugins attached, before execute(): gives the
// match its save, ROM settings, controllers, game options, game fixes, cheats
// and timing, and has the krec's inputs played. krecData must stay valid until
// the export ends; its join state moves to setup.
bool SetUpKrecReplay(EmulatorProxy& emulator, KrecData& krecData, const std::filesystem::path& romPath,
                     KrecReplaySetup& setup, std::string* errorMessage);

} // namespace KailleraExport
