#ifndef CORE_REPLAY_KRECCONVERSION_HPP
#define CORE_REPLAY_KRECCONVERSION_HPP

#include "../Cheats.hpp"
#include "../GameFixes.hpp"
#include "../GameOptions.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// Records .rmgr files from a .krec that a headless export (RMG's Utilities/KailleraExport)
// plays on a core it loaded itself. A live game never uses these.

struct CoreKrecConversion
{
    // Holds the year and session folders, as for live recordings.
    std::filesystem::path outputDirectory;
    std::uint64_t startedAtEpochMillis = 0;
    // What the export changed in the game, as the match had it.
    std::vector<CoreNetplayGameOption> gameOptions;
    std::vector<CoreAppliedGameFix> gameFixes;
    std::vector<CoreAppliedCheatCode> cheats;
    // The file names of the plugins the export runs on.
    std::string gfxPluginFile;
    std::string rspPluginFile;
    // The input records where matches that already have a .rmgr start (recorded live, say).
    // A match starting at one of them isn't written again.
    std::vector<int> recordedStarts;
};

struct CoreKrecConversionResult
{
    std::vector<std::filesystem::path> written;
    // Matches an earlier conversion of the same .krec wrote, which were left as they are.
    std::vector<std::filesystem::path> alreadyThere;
    // Matches left out because they start at one of recordedStarts.
    std::size_t skipped = 0;
    // Matches that were recorded but couldn't be written; the reason was logged.
    std::size_t failed = 0;
};

// Whether matches of the ROM with this MD5, as the core gives it, can be recorded.
bool CoreCanRecordRomMatches(const std::string& md5);

// That ROM's name as .rmgr files give it, or empty when matches of it can't be recorded.
std::string CoreGetRecordableRomName(const std::string& md5);

// Points RMG-Core at the export's core, before its plugins are attached, so that the recorder
// reads the game running there.
bool CoreHookKrecConversion(void* coreLibraryHandle);
// Right before the core runs. False when nothing can be recorded; the reason was logged.
bool CoreStartKrecConversion(CoreKrecConversion conversion);
// At the end of every frame: when it was played, who held each port, and how many of the
// recording's input records have been read.
void CoreKrecConversionFrame(std::uint64_t epochMillis,
                             const std::array<std::array<char, 32>, 4>& playerNames, int inputRecord);
// The state a late joiner's .krec starts from was loaded.
void CoreKrecConversionStateLoaded(void);
// After the core stopped, before it's unloaded. Waits for the files to be written.
CoreKrecConversionResult CoreFinishKrecConversion(std::chrono::milliseconds timeout);

#endif // CORE_REPLAY_KRECCONVERSION_HPP
