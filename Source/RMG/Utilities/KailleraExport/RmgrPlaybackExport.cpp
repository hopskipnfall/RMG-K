#include "RmgrPlaybackExport.hpp"

#include "KrecReplaySetup.hpp"
#include "PifReplay.hpp"
#include "RmgrPlaybackFile.hpp"
#include "RmgrRecording.hpp"

#include <QCommandLineParser>

#include <RMG-Core/GameFixes.hpp>
#include <RMG-Core/Replay/RdramView.hpp>

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstring>

namespace KailleraExport
{

namespace
{

using rmgk::replay::smash64::MatchPlayback;

static constexpr std::chrono::seconds kWriteTimeout{30};
// for the recorder to see the match end once the inputs have run out
static constexpr int kFramesAfterEnd = 120;

static EmulatorProxy* s_Emulator = nullptr;
static MatchPlayback* s_Playback = nullptr;
static const RmgrPlaybackFile* s_File = nullptr;
static std::array<std::array<char, 32>, 4> s_Names;
static int s_Frames = 0;
static int s_BattleFrame = 0;
static int s_InputsFrame = 0;
static int s_FramesAfterEnd = 0;

static void inputSource(uint32_t inputs[4])
{
    const MatchPlayback::Poll poll = s_Playback->OnPoll();
    std::copy(poll.inputs.begin(), poll.inputs.end(), inputs);
}

static void frameCallback(unsigned int)
{
    ResetPifReplayFrameSync();
    if (s_Frames == 0)
    {
        int limiter = 0;
        s_Emulator->coreDoCommand(M64CMD_CORE_STATE_SET, M64CORE_SPEED_LIMITER, &limiter);
    }
    s_Frames++;

    // before the recorder, which has to see what is written here
    s_Playback->OnFrame(rmgk::replay::CoreGetRdramWriter());
    GetPifReplayPakMapAtFrameEnd();
    if (s_Playback->Failed() || HasPifReplayStalled() ||
        // a match that was cut off ends where its inputs do
        (s_Playback->Finished() && (s_File->aborted || ++s_FramesAfterEnd > kFramesAfterEnd)))
    {
        s_Emulator->stop();
        return;
    }
    if (s_BattleFrame == 0 && s_Playback->BattleReached())
    {
        s_BattleFrame = s_Frames;
    }
    if (s_InputsFrame == 0 && s_Playback->AlignedRecord())
    {
        s_InputsFrame = s_Frames;
    }

    const std::uint64_t epochMillis =
        s_File->recordedAtEpochMillis + static_cast<std::uint64_t>(s_Frames) * 1000 / 60;
    CoreKrecConversionFrame(epochMillis, s_Names, s_Frames);
}

static bool runExport(const QCommandLineParser& parser, std::string& error)
{
    RmgrPlaybackFile file;
    if (!ReadRmgrPlaybackFile(PathOption(parser, "export-play-rmgr"), file, error))
    {
        return false;
    }

    RmgrRecording recording;
    if (!recording.open(parser, file.controllers, file.countPerOpDenomPot, error))
    {
        return false;
    }
    EmulatorProxy& emulator = recording.emulator;

    std::string romMd5;
    if (!emulator.romMd5(romMd5) || CoreGetRecordableRomName(romMd5) != file.setup.goodName)
    {
        error = "The replay is of another game: " + file.setup.goodName;
        return false;
    }

    // what a krec's replay is set up from, without its inputs
    KrecData krecData;
    krecData.header.numPlayers = file.controllers;
    krecData.totalInputFrames = INT_MAX;
    krecData.romSettings = CoreSerializeNetplayRomSettings(file.romSettings);
    if ((!file.saveData.IsEmpty() && !CoreSerializeNetplaySaveData(file.saveData, krecData.saveData)) ||
        (!file.cheats.empty() && !CoreSerializeNetplayCheats(file.cheats, krecData.cheats)) ||
        (!file.gameOptions.IsEmpty() &&
         !CoreSerializeNetplayGameOptions(file.gameOptions, krecData.gameOptions)))
    {
        error = "The replay's settings can't be used";
        return false;
    }
    if (file.gameFixes != 0)
    {
        krecData.gameFixes = CoreSerializeNetplayGameFixes(file.gameFixes);
    }

    // .rmgr files don't say which netplay mode's interrupt timing was used, so
    // lobbyMatch stays off
    KrecReplaySetup setup;
    if (!SetUpKrecReplay(emulator, krecData, recording.romPath, setup, &error))
    {
        return false;
    }
    for (const auto& [fix, hash] : file.gameFixHashes)
    {
        const auto applied = std::find_if(setup.gameFixes.begin(), setup.gameFixes.end(),
            [&](const CoreAppliedGameFix& other) { return other.Id == fix && other.Hash == hash; });
        if (applied == setup.gameFixes.end())
        {
            error = "This ROM can't be patched the way the replay's was";
            return false;
        }
    }

    MatchPlayback playback(file.setup);
    if (playback.Failed())
    {
        error = playback.Failure();
        return false;
    }

    CoreKrecConversion& conversion = recording.conversion;
    conversion.startedAtEpochMillis = file.recordedAtEpochMillis;
    conversion.gameOptions = setup.gameOptions;
    conversion.gameFixes = setup.gameFixes;
    conversion.cheats = setup.cheats;
    if (!CoreStartKrecConversion(std::move(conversion)))
    {
        error = "This replay's match can't be recorded";
        return false;
    }

    s_Names = {};
    for (std::size_t i = 0; i < s_Names.size(); i++)
    {
        strncpy(s_Names[i].data(), file.playerNames[i].c_str(), s_Names[i].size() - 1);
    }
    s_Emulator = &emulator;
    s_Playback = &playback;
    s_File = &file;
    s_Frames = s_BattleFrame = s_InputsFrame = s_FramesAfterEnd = 0;
    SetPifReplayInputSource(inputSource);
    emulator.setFrameCallback(frameCallback);

    const auto started = std::chrono::steady_clock::now();
    const m64p_error executeResult = emulator.execute();
    const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - started;
    const CoreKrecConversionResult result = CoreFinishKrecConversion(kWriteTimeout);

    fprintf(stderr, "Replayability: %s\n", file.replayability.c_str());
    fprintf(stderr, "Battle at frame %d, inputs from frame %d, %d frames in %.1f s\n",
            s_BattleFrame, s_InputsFrame, s_Frames, elapsed.count());
    if (playback.Failed())
    {
        error = playback.Failure();
        return false;
    }
    if (!playback.Finished())
    {
        error = "The match stopped before its inputs ran out";
        return false;
    }
    return ReportRmgrRecording(result, executeResult != M64ERR_SUCCESS, error);
}

} // namespace

int RunRmgrPlaybackFromCommandLine(const QCommandLineParser& parser)
{
    return RunRmgrRecording(parser, runExport);
}

} // namespace KailleraExport
