#include "RmgrRecording.hpp"

#include "KrecReplaySetup.hpp"

#include <QCommandLineParser>

#include <RMG-Core/Callback.hpp>
#include <RMG-Core/Directories.hpp>

#include <cstdio>

namespace KailleraExport
{

std::filesystem::path PathOption(const QCommandLineParser& parser, const char* name)
{
    return std::filesystem::path(parser.value(name).toStdU16String());
}

RmgrRecording::~RmgrRecording()
{
    if (m_Initialized)
    {
        emulator.shutdown();
    }
}

bool RmgrRecording::open(const QCommandLineParser& parser, int numPlayers, int countPerOpDenomPot,
                         std::string& error)
{
    romPath = PathOption(parser, "export-rom");
    std::error_code pathError;
    conversion.outputDirectory = std::filesystem::absolute(PathOption(parser, "export-rmgr"), pathError);
    if (romPath.empty() || pathError || conversion.outputDirectory.empty())
    {
        error = "Missing replay export arguments";
        return false;
    }

    m_ConfigDirectory.emplace();
    if (!m_ConfigDirectory->isValid())
    {
        error = "Failed to create temporary export config directory";
        return false;
    }
    const std::filesystem::path configDirectory(m_ConfigDirectory->path().toStdU16String());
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
    emulatorConfig.configDir = m_ConfigDirectory->path().toStdString();
    emulatorConfig.dataDir = CoreGetSharedDataDirectory().string();
    emulatorConfig.gfxPluginPath = gfxPluginPath.string();
    emulatorConfig.rspPluginPath = rspPluginPath.string();
    emulatorConfig.inputPluginPath = inputPluginPath.string();
    emulatorConfig.audioPluginPath = audioPluginPath.string();
    emulatorConfig.verbose = parser.isSet("export-verbose");

    if (!emulator.init(emulatorConfig) ||
        !CoreHookKrecConversion(reinterpret_cast<void*>(emulator.getCoreHandle())))
    {
        error = "Failed to initialize replay export emulator";
        return false;
    }
    m_Initialized = true;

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

    emulator.configureControllersForReplay(numPlayers);
    if (!emulator.attachPlugins())
    {
        error = "Failed to attach replay export plugins";
        return false;
    }
    emulator.applyDeterministicSettings(countPerOpDenomPot);
    return true;
}

bool ReportRmgrRecording(const CoreKrecConversionResult& result, bool emulationFailed, std::string& error)
{
    for (const std::filesystem::path& path : result.written)
    {
        fprintf(stderr, "Wrote %s\n", reinterpret_cast<const char*>(path.u8string().c_str()));
    }
    fprintf(stderr, "Replay export matches: %zu new, %zu already there\n",
            result.written.size(), result.alreadyThere.size() + result.skipped);
    if (emulationFailed)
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

int RunRmgrRecording(const QCommandLineParser& parser,
                     bool (*run)(const QCommandLineParser&, std::string&))
{
    // prints what the recorder has to say, which nothing else here shows
    CoreSetupCallbacks([](CoreDebugMessageType, std::string, std::string) {}, [](CoreStateCallbackType, int) {});
    CoreSetPrintDebugCallback(true);

    std::string error;
    if (!run(parser, error))
    {
        fprintf(stderr, "Replay export failed: %s\n", error.c_str());
        return 1;
    }
    return 0;
}

} // namespace KailleraExport
