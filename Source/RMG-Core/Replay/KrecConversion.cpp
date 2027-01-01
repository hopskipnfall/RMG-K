#define CORE_INTERNAL
#include "Replay/KrecConversion.hpp"

#include "Library.hpp"
#include "Replay/ReplaySession.hpp"
#include "m64p/Api.hpp"

#include <utility>

CORE_EXPORT bool CoreCanRecordRomMatches(const std::string& md5)
{
    return rmgk::replay::LookupSupportedRomGoodNameByMd5(md5).has_value();
}

CORE_EXPORT std::string CoreGetRecordableRomName(const std::string& md5)
{
    return std::string(rmgk::replay::LookupSupportedRomGoodNameByMd5(md5).value_or(""));
}

CORE_EXPORT bool CoreHookKrecConversion(void* coreLibraryHandle)
{
    const auto handle = static_cast<m64p_dynlib_handle>(coreLibraryHandle);
    return m64p::Core.Hook(handle) && m64p::Config.Hook(handle);
}

CORE_EXPORT bool CoreStartKrecConversion(CoreKrecConversion conversion)
{
    rmgk::replay::SessionRomPatches patches;
    for (const CoreAppliedGameFix& fix : conversion.gameFixes)
    {
        patches.gameFixes.push_back({fix.Id, fix.Hash});
    }
    for (const CoreNetplayGameOption& option : conversion.gameOptions)
    {
        patches.options.push_back({option.Id, option.Param, option.Hash});
    }
    rmgk::replay::ConvertedSession session;
    session.startedAtEpochMillis = conversion.startedAtEpochMillis;
    session.cheats = std::move(conversion.cheats);
    session.gfxPluginFile = std::move(conversion.gfxPluginFile);
    session.rspPluginFile = std::move(conversion.rspPluginFile);
    session.recordedStarts = std::move(conversion.recordedStarts);
    rmgk::replay::OnEmulationStart(
        true, std::move(conversion.outputDirectory), true, std::move(patches), std::move(session));
    return rmgk::replay::IsReplayArmed();
}

CORE_EXPORT void CoreKrecConversionFrame(std::uint64_t epochMillis,
                                         const std::array<std::array<char, 32>, 4>& playerNames,
                                         int inputRecord)
{
    rmgk::replay::OnConvertedFrame(epochMillis, playerNames, inputRecord);
}

CORE_EXPORT void CoreKrecConversionStateLoaded(void)
{
    // a late joiner's state has the save memory in it
    rmgk::replay::OnStateLoaded(true);
}

CORE_EXPORT CoreKrecConversionResult CoreFinishKrecConversion(std::chrono::milliseconds timeout)
{
    rmgk::replay::OnEmulationStop();
    rmgk::replay::FlushPendingWrites(timeout);

    CoreKrecConversionResult result;
    if (const auto files = rmgk::replay::ConvertedFiles())
    {
        std::lock_guard<std::mutex> lock(files->mutex);
        result.written = files->written;
        result.alreadyThere = files->alreadyThere;
        result.skipped = files->skipped;
        result.failed = files->queued - files->written.size() - files->alreadyThere.size();
    }
    return result;
}
