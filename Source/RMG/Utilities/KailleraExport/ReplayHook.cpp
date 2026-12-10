#include "ReplayHook.hpp"

// Deliberately never includes EmulatorProxy.hpp - see ReplayHook.hpp's own
// comment for why these two header worlds can't coexist in one TU.
#ifdef RMGK_GAME_STATS
#include <RMG-Core/Replay.hpp>
#endif

namespace KailleraExport
{

#ifdef RMGK_GAME_STATS

bool HookReplayCoreApi(void* coreLibraryHandle)
{
    return Replay::HookCoreLibrary(coreLibraryHandle);
}

bool IsReplayCoreApiHooked()
{
    return Replay::IsCoreLibraryHooked();
}

bool ReplayIsSupportedGoodName(const std::string& goodName)
{
    return Replay::IsSupportedGoodName(goodName);
}

void ReplaySetEnabledOverride(bool enabled)
{
    Replay::SetEnabledOverride(enabled);
}

void ReplaySetOutputPathOverride(const std::string& path)
{
    Replay::SetOutputPathOverride(path);
}

void ReplaySetPlayerNamesOverride(const std::array<std::string, 4>& names)
{
    Replay::SetPlayerNamesOverride(names);
}

void ReplaySetAppliedCheatsOverride(const std::vector<std::array<uint32_t, 3>>& codes)
{
    std::vector<CoreAppliedCheatCode> applied;
    for (const auto& code : codes)
    {
        CoreAppliedCheatCode appliedCode;
        appliedCode.CheatIndex = code[0];
        appliedCode.Address    = code[1];
        appliedCode.Value      = code[2];
        applied.push_back(appliedCode);
    }
    Replay::SetAppliedCheatsOverride(applied);
}

void ReplaySetRecordedAtBaseOverride(uint64_t krecBaseEpochSeconds, int (*frameIndexProvider)(void))
{
    Replay::SetRecordedAtBaseOverride(krecBaseEpochSeconds, frameIndexProvider);
}

void ReplayOnEmulationStart()
{
    Replay::OnEmulationStart();
}

void ReplayOnFrame()
{
    Replay::OnFrame();
}

void ReplayOnEmulationStop()
{
    Replay::OnEmulationStop();
}

void ReplayFlushPendingWrites()
{
    Replay::FlushPendingWrites();
}

#else // !RMGK_GAME_STATS

bool HookReplayCoreApi(void*)
{
    return false;
}

bool IsReplayCoreApiHooked()
{
    return false;
}

bool ReplayIsSupportedGoodName(const std::string&)
{
    return false;
}

void ReplaySetEnabledOverride(bool) {}
void ReplaySetOutputPathOverride(const std::string&) {}
void ReplaySetPlayerNamesOverride(const std::array<std::string, 4>&) {}
void ReplaySetAppliedCheatsOverride(const std::vector<std::array<uint32_t, 3>>&) {}
void ReplaySetRecordedAtBaseOverride(uint64_t, int (*)(void)) {}
void ReplayOnEmulationStart() {}
void ReplayOnFrame() {}
void ReplayOnEmulationStop() {}
void ReplayFlushPendingWrites() {}

#endif

} // namespace KailleraExport
