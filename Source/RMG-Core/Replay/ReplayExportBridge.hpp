#ifndef CORE_REPLAY_REPLAYEXPORTBRIDGE_HPP
#define CORE_REPLAY_REPLAYEXPORTBRIDGE_HPP

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace rmgk::replay::export_bridge
{
bool HookCoreLibrary(void* coreLibraryHandle);
bool IsCoreLibraryHooked();

bool IsSupportedGoodName(const std::string& goodName);
void SetEnabledOverride(bool enabled);
void SetOutputPathOverride(const std::string& path);
void SetPlayerNamesOverride(const std::array<std::string, 4>& names);
void SetAppliedCheatsOverride(const std::vector<std::array<std::uint32_t, 3>>& codes);
void SetRecordedAtBaseOverride(std::uint64_t krecBaseEpochSeconds, int (*frameIndexProvider)(void));

void OnEmulationStart();
void OnFrame();
void OnEmulationStop();
void FlushPendingWrites();
} // namespace rmgk::replay::export_bridge

#endif // CORE_REPLAY_REPLAYEXPORTBRIDGE_HPP
