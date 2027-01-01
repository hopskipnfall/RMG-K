#include "KrecRmgrExport.hpp"

#include "EmulatorProxy.hpp"
#include "KrecParser.hpp"
#include "KrecReplaySetup.hpp"
#include "PifReplay.hpp"
#include "RmgrRecording.hpp"

#include <QCommandLineParser>

#include <RMG-Core/Replay/KrecConversion.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <utility>

namespace KailleraExport
{

namespace
{

// Writing the last match takes well under a second; this is for a stuck disk.
static constexpr std::chrono::seconds kWriteTimeout{30};

static EmulatorProxy* s_Emulator = nullptr;
static const KrecData* s_KrecData = nullptr;
static int s_Frames = 0;

// Who holds each port as the game reads the next input.
static std::array<std::array<char, 32>, 4> portNames()
{
    std::array<std::string, 4> names = s_KrecData->header.playerNames;
    for (const KrecPortChange& change : s_KrecData->portChanges)
    {
        if (change.record <= GetPifReplayFrameIndex() && change.slot >= 1 && change.slot <= 4)
        {
            names[static_cast<size_t>(change.slot - 1)] = change.name;
        }
    }

    std::array<std::array<char, 32>, 4> fields{};
    for (size_t i = 0; i < names.size(); ++i)
    {
        size_t length = std::min(names[i].size(), fields[i].size() - 1);
        // don't cut a UTF-8 character in half
        while (length > 0 && length < names[i].size() &&
               (static_cast<unsigned char>(names[i][length]) & 0xC0) == 0x80)
        {
            --length;
        }
        memcpy(fields[i].data(), names[i].data(), length);
    }
    return fields;
}

static void frameCallback(unsigned int)
{
    ResetPifReplayFrameSync();
    if (IsPifReplayFinished())
    {
        s_Emulator->stop();
        return;
    }

    // a port swap moves the paks before the frame it takes effect on
    if (const int pakMap = GetPifReplayPakMapAtFrameEnd(); pakMap >= 0)
    {
        s_Emulator->setSessionPakMap(pakMap);
    }

    if (s_Frames == 0)
    {
        int limiter = 0;
        s_Emulator->coreDoCommand(M64CMD_CORE_STATE_SET, M64CORE_SPEED_LIMITER, &limiter);
    }

    // the time the frame was played, not the time it's converted
    const std::uint64_t epochMillis =
        std::uint64_t{s_KrecData->header.timestamp} * 1000 + static_cast<std::uint64_t>(s_Frames) * 1000 / 60;
    CoreKrecConversionFrame(epochMillis, portNames(), GetPifReplayFrameIndex());
    s_Frames++;

    // the progress line the Replays window reads, as the MP4 export's
    if ((s_Frames % 600) == 0)
    {
        const int inputsLeft = std::max(0, s_KrecData->totalInputFrames - GetPifReplayFrameIndex());
        fprintf(stderr, "Captured %d / %d frames...\n", s_Frames, s_Frames + inputsLeft);
    }

    if (HasPifReplayStalled())
    {
        s_Emulator->stop();
    }
}

static bool runExport(const QCommandLineParser& parser, std::string& error)
{
    const std::filesystem::path krecPath = PathOption(parser, "export-krec");
    if (krecPath.empty())
    {
        error = "Missing replay export arguments";
        return false;
    }

    KrecData krecData;
    if (!ParseKrecFile(krecPath, krecData, &error))
    {
        return false;
    }

    RmgrRecording recording;
    if (!recording.open(parser, krecData.header.numPlayers, 0, error))
    {
        return false;
    }
    EmulatorProxy& emulator = recording.emulator;
    CoreKrecConversion& conversion = recording.conversion;
    const std::filesystem::path& romPath = recording.romPath;

    KrecReplaySetup setup;
    if (!SetUpKrecReplay(emulator, krecData, romPath, setup, &error))
    {
        return false;
    }

    conversion.startedAtEpochMillis = std::uint64_t{krecData.header.timestamp} * 1000;
    conversion.gameOptions = setup.gameOptions;
    conversion.gameFixes = setup.gameFixes;
    conversion.cheats = setup.cheats;
    for (const QString& start : parser.values("export-rmgr-skip"))
    {
        conversion.recordedStarts.push_back(start.toInt());
    }
    if (!CoreStartKrecConversion(std::move(conversion)))
    {
        error = "This replay's matches can't be recorded";
        return false;
    }

    s_Emulator = &emulator;
    s_KrecData = &krecData;
    s_Frames = 0;
    SetPifReplayStateLoadedCallback(CoreKrecConversionStateLoaded);
    emulator.setFrameCallback(frameCallback);
    const m64p_error executeResult = emulator.execute();
    const CoreKrecConversionResult result = CoreFinishKrecConversion(kWriteTimeout);

    if (PifReplayJoinStateFailed())
    {
        error = "Couldn't load the game state this replay starts from. "
                "The ROM or RMG-K version is probably different from the players'";
        return false;
    }
    // what was done is reported even when the emulation then failed; the
    // Replays window tells the user (ReplayExportPanel)
    if (GetPifReplayFrameIndex() < krecData.totalInputFrames)
    {
        fprintf(stderr, "Replay export incomplete: %d of %d inputs\n",
                GetPifReplayFrameIndex(), krecData.totalInputFrames);
    }
    return ReportRmgrRecording(result, executeResult != M64ERR_SUCCESS, error);
}

} // namespace

int RunRmgrExportFromCommandLine(const QCommandLineParser& parser)
{
    return RunRmgrRecording(parser, runExport);
}

} // namespace KailleraExport
