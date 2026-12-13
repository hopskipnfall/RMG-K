#define CORE_INTERNAL
#include "Replay/ReplayExportBridge.hpp"

#include "Callback.hpp"
#include "Library.hpp"
#include "NetplaySave.hpp"
#include "Replay/AsyncFileWriter.hpp"
#include "Replay/RdramView.hpp"
#include "Replay/ReplaySession.hpp"
#include "Replay/RmgrFormat.hpp"
#include "Replay/RmgrWriter.hpp"
#include "Replay/Smash64Memory.hpp"
#include "Replay/Smash64Recorder.hpp"
#include "RomSettings.hpp"
#include "Settings.hpp"
#include "Version.hpp"
#include "m64p/Api.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace rmgk::replay::export_bridge
{
namespace
{
struct ExportState
{
    std::mutex mutex;
    std::unique_ptr<smash64::Smash64Recorder> recorder;
    std::unique_ptr<AsyncFileWriter> writer;
    bool armed = false;
    bool enabledOverride = false;
    std::filesystem::path outputBasePath;
    int matchNumber = 0;
    std::array<std::string, 4> playerNames;
    std::vector<smash64::AppliedCheatView> cheats;
    bool hasTimestampBase = false;
    std::uint64_t baseEpochSeconds = 0;
    int (*frameIndexProvider)(void) = nullptr;
    CoreRomSettings romSettings{};
    CoreNetplaySaveData saveScratch{};
    std::array<RawSaveView, 3> saveViewsScratch{};
    std::size_t lastRdramBytes = 0;

    std::uint64_t NowEpochMillis() const noexcept
    {
        if (this->hasTimestampBase)
        {
            const std::uint64_t baseMs = this->baseEpochSeconds * 1000ULL;
            if (this->frameIndexProvider != nullptr)
            {
                const int frames = this->frameIndexProvider();
                if (frames > 0)
                {
                    const std::uint64_t offsetMs =
                        (static_cast<std::uint64_t>(frames) * 1000ULL + 30ULL) / 60ULL;
                    return baseMs + offsetMs;
                }
            }
            return baseMs;
        }
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
    }

    SessionSettingsData ReadExportSessionSettings() const noexcept
    {
        SessionSettingsData s{};
        try
        {
            const std::uint32_t cpo =
                static_cast<std::uint32_t>(CoreSettingsGetIntValue(SettingsID::Core_CountPerOp));
            s.countPerOp = (cpo == 0u) ? static_cast<std::uint32_t>(this->romSettings.CountPerOp) : cpo;
            s.countPerOpDenomPot = std::min<std::uint32_t>(
                static_cast<std::uint32_t>(CoreSettingsGetIntValue(SettingsID::Core_CountPerOpDenomPot)), 31u);
            const std::int32_t si = CoreSettingsGetIntValue(SettingsID::Core_SiDmaDuration);
            s.siDmaDuration = (si < 0) ? this->romSettings.SiDMADuration : si;
            const bool noExtra =
                this->romSettings.DisableExtraMem || CoreSettingsGetBoolValue(SettingsID::Core_DisableExtraMem);
            s.expansionPak = noExtra ? 0u : 1u;
            s.saveType = static_cast<std::uint8_t>(this->romSettings.SaveType);
            s.randomizeInterrupt = CoreSettingsGetBoolValue(SettingsID::Core_RandomizeInterrupt) ? 1u : 0u;
            if (s.saveType == 5u)
            {
                s.saveSource = 1u;
            }
            else
            {
                const int src = CoreGetRunningSaveSource();
                s.saveSource = (src >= 0)
                    ? static_cast<std::uint8_t>(src)
                    : (CoreSettingsGetBoolValue(SettingsID::Core_DisableSaveFileLoading) ? 1u : 0u);
            }
        }
        catch (...) {}

        // Headless export runs with RMG-Video-Null on non-Windows, GLideN64 on Windows,
        // and mupen64plus-rsp-hle everywhere.
#ifdef _WIN32
        s.gfxPlugin = MakePluginId("mupen64plus-video-GLideN64.dll");
#else
        s.gfxPlugin = MakePluginId("RMG-Video-Null.so");
#endif
        s.rspPlugin = MakePluginId("mupen64plus-rsp-hle.so");
        s.frameBufferEmulation = kFbEmulationUnknown;
        return s;
    }

    smash64::MatchOpenMetadataView BuildMetadataView() noexcept
    {
        smash64::MatchOpenMetadataView view{};
        for (std::size_t p = 0; p < 4u; ++p)
        {
            view.playerNames[p] = this->playerNames[p];
        }
        view.sessionSettings = this->ReadExportSessionSettings();
        view.cheats = this->cheats;
        std::uint32_t saveGen = 0;
        if (CoreGetRunningSaveData(this->saveScratch, saveGen))
        {
            this->saveViewsScratch[0] = {SaveKind::Eeprom, this->saveScratch.Kinds[0]};
            this->saveViewsScratch[1] = {SaveKind::Sram, this->saveScratch.Kinds[1]};
            this->saveViewsScratch[2] = {SaveKind::FlashRam, this->saveScratch.Kinds[2]};
            view.saveDataAvailable = true;
            view.saveData = this->saveViewsScratch;
        }
        return view;
    }

    std::filesystem::path NextMatchPath()
    {
        ++this->matchNumber;
        const std::filesystem::path dir = this->outputBasePath.parent_path();
        const std::string stem = this->outputBasePath.stem().string();
        std::string ext = this->outputBasePath.extension().string();
        if (ext.empty()) { ext = ".rmgr"; }
        const std::string name = stem + "-" + std::to_string(this->matchNumber) + ext;
        return dir.empty() ? std::filesystem::path(name) : (dir / name);
    }

    RdramView LiveRdram() noexcept
    {
        RdramView view = CoreGetRdramView();
        if (view.IsValid()) { this->lastRdramBytes = view.ByteSize(); }
        return view;
    }

    RdramView RdramForStop() noexcept
    {
        RdramView view = CoreGetRdramView();
        return view.IsValid() ? view : CoreGetRdramViewAfterStop(this->lastRdramBytes);
    }
};

ExportState& State() noexcept
{
    static ExportState s;
    return s;
}
} // namespace

CORE_EXPORT bool HookCoreLibrary(void* coreLibraryHandle)
{
    if (coreLibraryHandle == nullptr) { return false; }
    if (!m64p::Core.Hook(reinterpret_cast<CoreLibraryHandle>(coreLibraryHandle)))
    {
        return false;
    }
    if (!m64p::Config.Hook(reinterpret_cast<CoreLibraryHandle>(coreLibraryHandle)))
    {
        return false;
    }
    return true;
}

CORE_EXPORT bool IsCoreLibraryHooked()
{
    return m64p::Core.IsHooked();
}

CORE_EXPORT bool IsSupportedGoodName(const std::string& goodName)
{
    return smash64::ResolveRomVariant(goodName) != smash64::RomVariant::Unknown;
}

CORE_EXPORT void SetEnabledOverride(bool enabled)
{
    ExportState& s = State();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.enabledOverride = enabled;
}

CORE_EXPORT void SetOutputPathOverride(const std::string& path)
{
    ExportState& s = State();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.outputBasePath = std::filesystem::path(path);
    s.matchNumber = 0;
}

CORE_EXPORT void SetPlayerNamesOverride(const std::array<std::string, 4>& names)
{
    ExportState& s = State();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.playerNames = names;
}

CORE_EXPORT void SetAppliedCheatsOverride(const std::vector<std::array<std::uint32_t, 3>>& codes)
{
    ExportState& s = State();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.cheats.clear();
    s.cheats.reserve(codes.size());
    for (const auto& c : codes)
    {
        s.cheats.push_back({static_cast<std::uint16_t>(c[0]), c[1], static_cast<std::uint16_t>(c[2])});
    }
}

CORE_EXPORT void SetRecordedAtBaseOverride(std::uint64_t krecBaseEpochSeconds, int (*frameIndexProvider)(void))
{
    ExportState& s = State();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.hasTimestampBase = true;
    s.baseEpochSeconds = krecBaseEpochSeconds;
    s.frameIndexProvider = frameIndexProvider;
}

CORE_EXPORT void OnEmulationStart()
{
    ExportState& s = State();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.armed = false;
    s.lastRdramBytes = 0;
    if (!s.enabledOverride) { return; }

    CoreRomSettings romSettings{};
    if (!CoreGetCurrentRomSettings(romSettings)) { return; }
    const auto canonicalGoodName = LookupSupportedRomGoodNameByMd5(romSettings.MD5);
    if (!canonicalGoodName)
    {
        CoreAddCallbackMessage(
            CoreDebugMessageType::Info,
            "Replay export: unsupported ROM (" + romSettings.GoodName + ", MD5 " + romSettings.MD5 + ")");
        return;
    }

    s.romSettings = std::move(romSettings);
    if (!s.recorder) { s.recorder = std::make_unique<smash64::Smash64Recorder>(); }
    if (!s.writer) { s.writer = std::make_unique<AsyncFileWriter>(32u); }
    if (!s.writer->Start()) { return; }

    smash64::SessionConfig cfg{
        true, std::string(*canonicalGoodName), std::string("RMG-K ") + CoreGetVersion()};
    s.recorder->StartSession(
        std::move(cfg),
        [&s]() noexcept { return s.BuildMetadataView(); },
        [&s](smash64::FinishedMatch match) noexcept {
            try
            {
                WriteJob job{};
                job.targetPath = s.NextMatchPath();
                job.header = std::move(match.header);
                job.playerNames = match.playerNames;
                job.events = std::move(match.events);
                if (!s.writer || !s.writer->Enqueue(std::move(job)))
                {
                    CoreAddCallbackMessage(CoreDebugMessageType::Warning, "Replay export: failed to enqueue match write");
                }
            }
            catch (...)
            {
                CoreAddCallbackMessage(CoreDebugMessageType::Warning, "Replay export: exception queueing match write");
            }
        },
        [](std::string_view msg) noexcept {
            try { CoreAddCallbackMessage(CoreDebugMessageType::Warning, std::string(msg)); }
            catch (...) {}
        });

    if (s.recorder->CurrentPhase() == smash64::Smash64Recorder::Phase::Idle) { return; }
    s.armed = true;
}

CORE_EXPORT void OnFrame()
{
    ExportState& s = State();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.armed || !s.recorder) { return; }
    s.recorder->StepFrame(s.LiveRdram(), s.NowEpochMillis());
}

CORE_EXPORT void OnEmulationStop()
{
    ExportState& s = State();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.armed && s.recorder)
    {
        s.recorder->StopSession(s.RdramForStop());
    }
    s.armed = false;
    s.enabledOverride = false;
    s.hasTimestampBase = false;
    s.frameIndexProvider = nullptr;
    s.cheats.clear();
}

CORE_EXPORT void FlushPendingWrites()
{
    ExportState& s = State();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.writer)
    {
        s.writer->Shutdown(std::chrono::seconds(60));
        s.writer.reset();
    }
}
} // namespace rmgk::replay::export_bridge
