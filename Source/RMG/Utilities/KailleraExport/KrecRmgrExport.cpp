#include "KrecRmgrExport.hpp"

#include "EmulatorProxy.hpp"
#include "KrecParser.hpp"
#include "KrecReplaySetup.hpp"
#include "PifReplay.hpp"

#include <QCommandLineParser>
#include <QTemporaryDir>

#include <RMG-Core/Callback.hpp>
#include <RMG-Core/Directories.hpp>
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

static std::filesystem::path pathOption(const QCommandLineParser& parser, const char* name)
{
    return std::filesystem::path(parser.value(name).toStdU16String());
}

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
    const std::filesystem::path krecPath = pathOption(parser, "export-krec");
    const std::filesystem::path romPath = pathOption(parser, "export-rom");

    std::error_code pathError;
    CoreKrecConversion conversion;
    conversion.outputDirectory = std::filesystem::absolute(pathOption(parser, "export-rmgr"), pathError);
    if (krecPath.empty() || romPath.empty() || pathError || conversion.outputDirectory.empty())
    {
        error = "Missing replay export arguments";
        return false;
    }

    KrecData krecData;
    if (!ParseKrecFile(krecPath, krecData, &error))
    {
        return false;
    }

    QTemporaryDir temporaryConfigDirectory;
    if (!temporaryConfigDirectory.isValid())
    {
        error = "Failed to create temporary export config directory";
        return false;
    }
    const std::filesystem::path configDirectory(temporaryConfigDirectory.path().toStdU16String());
    CopyReplayFileIfPresent(CoreGetSharedDataDirectory() / "mupen64plus.ini", configDirectory / "mupen64plus.ini");

#ifdef _WIN32
    const std::string corePrefix = "";
    const std::string fileExt = ".dll";
#else
    const std::string corePrefix = "lib";
    const std::string fileExt = ".so";
#endif
    conversion.gfxPluginFile = "RMG-Video-Null" + fileExt;
    conversion.rspPluginFile = "mupen64plus-rsp-hle" + fileExt;

    const std::filesystem::path corePath = CoreGetCoreDirectory() / (corePrefix + "mupen64plus" + fileExt);
    const std::filesystem::path inputPluginPath = KrecReplayPluginPath("Input", ("RMG-Input" + fileExt).c_str());
    const std::filesystem::path rspPluginPath = KrecReplayPluginPath("RSP", conversion.rspPluginFile.c_str());
    const std::filesystem::path gfxPluginPath = KrecReplayPluginPath("GFX", conversion.gfxPluginFile.c_str());
    const std::filesystem::path audioPluginPath = KrecReplayPluginPath("Audio", ("RMG-Audio-Capture" + fileExt).c_str());
    if (!RequireReplayFile(romPath, "ROM", &error) ||
        !RequireReplayFile(corePath, "core DLL/lib", &error) ||
        !RequireReplayFile(inputPluginPath, "input plugin", &error) ||
        !RequireReplayFile(rspPluginPath, "RSP plugin", &error) ||
        !RequireReplayFile(gfxPluginPath, "graphics plugin", &error) ||
        !RequireReplayFile(audioPluginPath, "audio capture plugin", &error))
    {
        return false;
    }

    EmulatorConfig emulatorConfig;
    emulatorConfig.corePath = corePath.string();
    emulatorConfig.configDir = temporaryConfigDirectory.path().toStdString();
    emulatorConfig.dataDir = CoreGetSharedDataDirectory().string();
    emulatorConfig.gfxPluginPath = gfxPluginPath.string();
    emulatorConfig.rspPluginPath = rspPluginPath.string();
    emulatorConfig.inputPluginPath = inputPluginPath.string();
    emulatorConfig.audioPluginPath = audioPluginPath.string();
    emulatorConfig.verbose = parser.isSet("export-verbose");

    EmulatorProxy emulator;
    if (!emulator.init(emulatorConfig) ||
        !CoreHookKrecConversion(reinterpret_cast<void*>(emulator.getCoreHandle())))
    {
        error = "Failed to initialize replay export emulator";
        return false;
    }
    struct ShutdownGuard
    {
        EmulatorProxy& emulator;
        ~ShutdownGuard() { emulator.shutdown(); }
    } shutdownGuard{emulator};

    std::string romMd5;
    if (!emulator.openRom(romPath) || !emulator.romMd5(romMd5))
    {
        error = "Failed to open ROM for replay export";
        return false;
    }
    if (!CoreCanRecordRomMatches(romMd5))
    {
        error = "Match replays can't be made from this game";
        return false;
    }

    emulator.configureControllersForReplay(krecData.header.numPlayers);
    if (!emulator.attachPlugins())
    {
        error = "Failed to attach replay export plugins";
        return false;
    }
    emulator.applyDeterministicSettings();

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
    for (const std::filesystem::path& path : result.written)
    {
        fprintf(stderr, "Wrote %s\n", reinterpret_cast<const char*>(path.u8string().c_str()));
    }
    fprintf(stderr, "Replay export matches: %zu new, %zu already there\n",
            result.written.size(), result.alreadyThere.size() + result.skipped);
    if (executeResult != M64ERR_SUCCESS)
    {
        error = "Replay export emulation failed";
        return false;
    }
    if (result.failed > 0)
    {
        error = "Couldn't write " + std::to_string(result.failed) + (result.failed == 1 ? " match" : " matches");
        return false;
    }
    return true;
}

} // namespace

int RunRmgrExportFromCommandLine(const QCommandLineParser& parser)
{
    // prints what the recorder has to say, which nothing else here shows
    CoreSetupCallbacks([](CoreDebugMessageType, std::string, std::string) {}, [](CoreStateCallbackType, int) {});
    CoreSetPrintDebugCallback(true);

    std::string error;
    if (!runExport(parser, error))
    {
        fprintf(stderr, "Replay export failed: %s\n", error.c_str());
        return 1;
    }
    return 0;
}

} // namespace KailleraExport
