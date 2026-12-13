#include "ReplayHook.hpp"

#include <RMG-Core/Replay/ReplayExportBridge.hpp>

namespace KailleraExport
{
bool HookReplayCoreApi(void* coreLibraryHandle)
{
    return rmgk::replay::export_bridge::HookCoreLibrary(coreLibraryHandle);
}

bool IsReplayCoreApiHooked()
{
    return rmgk::replay::export_bridge::IsCoreLibraryHooked();
}

bool ReplayIsSupportedGoodName(const std::string& goodName)
{
    return rmgk::replay::export_bridge::IsSupportedGoodName(goodName);
}

void ReplaySetEnabledOverride(bool enabled)
{
    rmgk::replay::export_bridge::SetEnabledOverride(enabled);
}

void ReplaySetOutputPathOverride(const std::string& path)
{
    rmgk::replay::export_bridge::SetOutputPathOverride(path);
}

void ReplaySetPlayerNamesOverride(const std::array<std::string, 4>& names)
{
    rmgk::replay::export_bridge::SetPlayerNamesOverride(names);
}

void ReplaySetAppliedCheatsOverride(const std::vector<std::array<uint32_t, 3>>& codes)
{
    rmgk::replay::export_bridge::SetAppliedCheatsOverride(codes);
}

void ReplaySetRecordedAtBaseOverride(uint64_t krecBaseEpochSeconds, int (*frameIndexProvider)(void))
{
    rmgk::replay::export_bridge::SetRecordedAtBaseOverride(krecBaseEpochSeconds, frameIndexProvider);
}

void ReplayOnEmulationStart()
{
    rmgk::replay::export_bridge::OnEmulationStart();
}

void ReplayOnFrame()
{
    rmgk::replay::export_bridge::OnFrame();
}

void ReplayOnEmulationStop()
{
    rmgk::replay::export_bridge::OnEmulationStop();
}

void ReplayFlushPendingWrites()
{
    rmgk::replay::export_bridge::FlushPendingWrites();
}
} // namespace KailleraExport
