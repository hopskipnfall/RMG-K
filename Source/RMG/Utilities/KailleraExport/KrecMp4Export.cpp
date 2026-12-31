#include "KrecMp4Export.hpp"

#include "ChatOverlay.hpp"
#include "EmulatorProxy.hpp"
#include "FfmpegEncoder.hpp"
#include "FrameCapture.hpp"
#include "MatchVideo.hpp"
#include "KrecParser.hpp"
#include "KrecReplaySetup.hpp"
#include "PifReplay.hpp"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QStorageInfo>

#include <RMG-Core/Directories.hpp>
#include <RMG-Core/Settings.hpp>

#include <algorithm>
#include <climits>
#include <memory>
#include <cstdio>
#include <filesystem>
#include <string>

#ifdef _WIN32
#include <windows.h>
#define GET_PROC(handle, name) GetProcAddress((HMODULE)(handle), name)
#else
#include <signal.h>
#include <dlfcn.h>
#define GET_PROC(handle, name) dlsym(handle, name)
#endif

namespace KailleraExport
{

namespace
{

struct ReplayExportOptions
{
    std::filesystem::path krecPath;
    std::filesystem::path romPath;
    QList<VideoRange> ranges;
    bool separate = false;
    std::filesystem::path outputPath;
    std::filesystem::path ffmpegPath;
    int renderWidth = 640;
    int renderHeight = 480;
    int crf = 23;
    double fps = 60.0;
    bool includeChat = false;
    bool labelPorts = false;
    bool verbose = false;
};

using AudioCaptureSetOutputFn = void (*)(const char*);
using AudioCaptureGetFrequencyFn = unsigned int (*)(void);
using AudioCaptureGetBytesWrittenFn = unsigned long long (*)(void);

static constexpr const char* kExportKrecOption = "export-krec";
static constexpr const char* kExportRomOption = "export-rom";
static constexpr const char* kExportOutputOption = "export-output";
static constexpr const char* kExportFfmpegOption = "export-ffmpeg";
static constexpr const char* kExportWidthOption = "export-width";
static constexpr const char* kExportHeightOption = "export-height";
static constexpr const char* kExportChatOption = "export-chat";
static constexpr const char* kExportLabelPortsOption = "export-label-ports";
static constexpr const char* kExportVerboseOption = "export-verbose";

static void printExportError(const std::string& message)
{
    fprintf(stderr, "Replay export failed: %s\n", message.c_str());
}

static void prepareConfigDirectory(const std::filesystem::path& configDirectory)
{
    const std::filesystem::path userConfigDirectory = CoreGetUserConfigDirectory();
    const std::filesystem::path sharedDataDirectory = CoreGetSharedDataDirectory();

    CopyReplayFileIfPresent(sharedDataDirectory / "mupen64plus.ini", configDirectory / "mupen64plus.ini");

    const bool copiedPrimary =
        CopyReplayFileIfPresent(userConfigDirectory / "GLideN64.ini", configDirectory / "GLideN64.ini") ||
        CopyReplayFileIfPresent(sharedDataDirectory / "GLideN64.ini", configDirectory / "GLideN64.ini");

    const bool copiedCustom =
        CopyReplayFileIfPresent(userConfigDirectory / "GLideN64.custom.ini", configDirectory / "GLideN64.custom.ini") ||
        CopyReplayFileIfPresent(sharedDataDirectory / "GLideN64.custom.ini", configDirectory / "GLideN64.custom.ini");

    if (!copiedPrimary && copiedCustom)
    {
        CopyReplayFileIfPresent(configDirectory / "GLideN64.custom.ini", configDirectory / "GLideN64.ini");
    }
    if (!copiedCustom && copiedPrimary)
    {
        CopyReplayFileIfPresent(configDirectory / "GLideN64.ini", configDirectory / "GLideN64.custom.ini");
    }
}

static std::filesystem::path resolveFfmpegPath(const QCommandLineParser& parser)
{
    if (parser.isSet(kExportFfmpegOption))
    {
        return std::filesystem::path(parser.value(kExportFfmpegOption).toStdString());
    }

#ifdef _WIN32
    const QString applicationDirectory = QCoreApplication::applicationDirPath();
    const QString localFfmpeg = QDir(applicationDirectory).filePath("ffmpeg.exe");
    if (QFileInfo::exists(localFfmpeg))
    {
        return std::filesystem::path(localFfmpeg.toStdString());
    }

    const QString savedFfmpeg =
        QString::fromStdString(CoreSettingsGetStringValue(SettingsID::Kaillera_FfmpegPath));
    if (!savedFfmpeg.isEmpty() && QFileInfo::exists(savedFfmpeg))
    {
        return std::filesystem::path(savedFfmpeg.toStdString());
    }
#endif

    const QString foundExecutable = QStandardPaths::findExecutable("ffmpeg");
    if (!foundExecutable.isEmpty())
    {
        return std::filesystem::path(foundExecutable.toStdString());
    }

#ifdef _WIN32
    const QString foundExecutableExe = QStandardPaths::findExecutable("ffmpeg.exe");
    if (!foundExecutableExe.isEmpty())
    {
        return std::filesystem::path(foundExecutableExe.toStdString());
    }
#endif

    return {};
}

static bool parseOptions(const QCommandLineParser& parser,
                         ReplayExportOptions& outOptions,
                         std::string* errorMessage)
{
    const QString krecValue = parser.value(kExportKrecOption);
    const QString romValue = parser.value(kExportRomOption);
    const QString outputValue = parser.value(kExportOutputOption);

    if (krecValue.isEmpty() || romValue.isEmpty() || outputValue.isEmpty())
    {
        if (errorMessage != nullptr)
        {
            *errorMessage = "Missing replay export arguments";
        }
        return false;
    }

    outOptions.krecPath = std::filesystem::path(krecValue.toStdString());
    outOptions.romPath = std::filesystem::path(romValue.toStdString());
    outOptions.outputPath = std::filesystem::path(outputValue.toStdString());
    outOptions.separate = parser.isSet("export-split");
    const auto ranges = parser.values("export-match");
    if (outOptions.separate && ranges.isEmpty())
    {
        if (errorMessage)
            *errorMessage = "No matches specified";
        return false;
    }
    for (const auto& value : ranges)
    {
        const auto parts = value.split(':');
        bool numberOk, startOk, lengthOk;
        VideoRange range{parts.value(0).toInt(&numberOk), parts.value(1).toInt(&startOk),
                         parts.value(2).toInt(&lengthOk)};
        if (parts.size() != 3 || !numberOk || !startOk || !lengthOk ||
            range.number <= 0 || range.start < 0 || range.length <= 0 ||
            range.start > INT_MAX - range.length ||
            (!outOptions.ranges.isEmpty() &&
             (range.number <= outOptions.ranges.last().number ||
              range.start < outOptions.ranges.last().start + outOptions.ranges.last().length)))
        {
            if (errorMessage)
                *errorMessage = "Invalid or overlapping match ranges";
            return false;
        }
        outOptions.ranges.append(range);
    }
    outOptions.ffmpegPath = resolveFfmpegPath(parser);
    outOptions.includeChat = parser.isSet(kExportChatOption);
    outOptions.labelPorts = parser.isSet(kExportLabelPortsOption);
    outOptions.verbose = parser.isSet(kExportVerboseOption);

    bool widthOk = true;
    bool heightOk = true;
    if (parser.isSet(kExportWidthOption))
    {
        outOptions.renderWidth = parser.value(kExportWidthOption).toInt(&widthOk);
    }
    if (parser.isSet(kExportHeightOption))
    {
        outOptions.renderHeight = parser.value(kExportHeightOption).toInt(&heightOk);
    }
    if (!widthOk || !heightOk ||
        outOptions.renderWidth < 320 || outOptions.renderHeight < 240 ||
        (outOptions.renderWidth % 2) != 0 || (outOptions.renderHeight % 2) != 0)
    {
        if (errorMessage != nullptr)
        {
            *errorMessage = "Invalid replay export resolution";
        }
        return false;
    }

    if (outOptions.ffmpegPath.empty())
    {
        if (errorMessage != nullptr)
        {
#ifdef _WIN32
            *errorMessage = "FFmpeg was not found. Install FFmpeg or place ffmpeg.exe next to RMG-K.exe.";
#else
            *errorMessage = "ffmpeg was not found. Install ffmpeg in your distribution packages.";
#endif
        }
        return false;
    }

    return true;
}

static void removeFileIfPresent(const std::filesystem::path& path)
{
    std::error_code errorCode;
    std::filesystem::remove(path, errorCode);
}

static bool runReplayExport(const ReplayExportOptions& options, std::string* errorMessage)
{
    const std::filesystem::path outputDirectory = options.outputPath.parent_path();
    if (!outputDirectory.empty())
    {
        std::error_code errorCode;
        std::filesystem::create_directories(outputDirectory, errorCode);
    }

    std::string ffmpegError;
    if (!CheckFfmpegExecutable(options.ffmpegPath.string(), &ffmpegError))
    {
        if (errorMessage != nullptr)
        {
            *errorMessage = ffmpegError;
        }
        return false;
    }

    KrecData krecData;
    if (!ParseKrecFile(options.krecPath, krecData, errorMessage))
    {
        return false;
    }

    if (!options.ranges.isEmpty() &&
        options.ranges.last().start + options.ranges.last().length > krecData.totalInputFrames)
    {
        if (errorMessage)
            *errorMessage = "Match extends beyond the recording";
        return false;
    }

    // The GUI supplies an outer directory it can remove if this process
    // is killed. Direct CLI exports use the destination volume as well.
    QString scratchTemplate;
    if (!options.ranges.isEmpty())
    {
        const QDir destination = QFileInfo(QString::fromStdString(options.outputPath.string())).absoluteDir();
        const QString parent = qEnvironmentVariable("RMGK_MATCH_SCRATCH", destination.absolutePath());
        scratchTemplate = QDir(parent).filePath(".rmgk-match-XXXXXX");
    }
    QTemporaryDir temporaryConfigDirectory(scratchTemplate);
    if (!temporaryConfigDirectory.isValid())
    {
        if (errorMessage != nullptr)
        {
            *errorMessage = "Failed to create temporary export config directory";
        }
        return false;
    }

    prepareConfigDirectory(std::filesystem::path(temporaryConfigDirectory.path().toStdString()));

#ifdef _WIN32
    const std::string coreLibFileName = "mupen64plus";
    const std::string fileExt = ".dll";
#else
    const std::string coreLibFileName = "libmupen64plus";
    const std::string fileExt = ".so";
#endif

    const std::filesystem::path corePath = CoreGetCoreDirectory() / (coreLibFileName + fileExt);
    const std::filesystem::path inputPluginPath = KrecReplayPluginPath("Input", ("RMG-Input" + fileExt).c_str());
    const std::filesystem::path rspPluginPath = KrecReplayPluginPath("RSP", ("mupen64plus-rsp-hle" + fileExt).c_str());
    const std::filesystem::path gfxPluginPath = KrecReplayPluginPath("GFX", ("mupen64plus-video-GLideN64" + fileExt).c_str());
    const std::filesystem::path audioPluginPath = KrecReplayPluginPath("Audio", ("RMG-Audio-Capture" + fileExt).c_str());

    const std::filesystem::path dataDirectory = CoreGetSharedDataDirectory();

    if (!RequireReplayFile(options.krecPath, "recording", errorMessage) ||
        !RequireReplayFile(options.romPath, "ROM", errorMessage) ||
        !RequireReplayFile(corePath, "core DLL/lib", errorMessage) ||
        !RequireReplayFile(inputPluginPath, "input plugin", errorMessage) ||
        !RequireReplayFile(rspPluginPath, "RSP plugin", errorMessage) ||
        !RequireReplayFile(gfxPluginPath, "graphics plugin", errorMessage) ||
        !RequireReplayFile(audioPluginPath, "audio capture plugin", errorMessage))
    {
        return false;
    }

    EmulatorConfig emulatorConfig;
    emulatorConfig.corePath = corePath.string();
    emulatorConfig.configDir = temporaryConfigDirectory.path().toStdString();
    emulatorConfig.dataDir = dataDirectory.string();
    emulatorConfig.gfxPluginPath = gfxPluginPath.string();
    emulatorConfig.rspPluginPath = rspPluginPath.string();
    emulatorConfig.inputPluginPath = inputPluginPath.string();
    emulatorConfig.audioPluginPath = audioPluginPath.string();
    emulatorConfig.renderWidth = options.renderWidth;
    emulatorConfig.renderHeight = options.renderHeight;
    emulatorConfig.verbose = options.verbose;

    EmulatorProxy emulator;
    if (!emulator.init(emulatorConfig))
    {
        if (errorMessage != nullptr)
        {
            *errorMessage = "Failed to initialize replay export emulator";
        }
        return false;
    }

    auto shutdownGuard = [&emulator]() { emulator.shutdown(); };

    AudioCaptureSetOutputFn setOutputFn = nullptr;
    AudioCaptureGetFrequencyFn getFrequencyFn = nullptr;
    AudioCaptureGetBytesWrittenFn getBytesWrittenFn = nullptr;

    m64p_dynlib_handle audioHandle = emulator.getAudioPluginHandle();
    if (audioHandle != nullptr)
    {
        setOutputFn = reinterpret_cast<AudioCaptureSetOutputFn>(GET_PROC(audioHandle, "audio_capture_set_output"));
        getFrequencyFn = reinterpret_cast<AudioCaptureGetFrequencyFn>(GET_PROC(audioHandle, "audio_capture_get_frequency"));
        getBytesWrittenFn = reinterpret_cast<AudioCaptureGetBytesWrittenFn>(GET_PROC(audioHandle, "audio_capture_get_bytes_written"));
    }

    if (!emulator.openRom(options.romPath))
    {
        shutdownGuard();
        if (errorMessage != nullptr)
        {
            *errorMessage = "Failed to open ROM for replay export";
        }
        return false;
    }

    emulator.configureControllersForReplay(krecData.header.numPlayers);
    if (!emulator.attachPlugins())
    {
        shutdownGuard();
        if (errorMessage != nullptr)
        {
            *errorMessage = "Failed to attach replay export plugins";
        }
        return false;
    }

    emulator.applyDeterministicSettings();

    KrecReplaySetup replaySetup;
    if (!SetUpKrecReplay(emulator, krecData, options.romPath, replaySetup, errorMessage))
    {
        shutdownGuard();
        return false;
    }

    std::unique_ptr<MatchVideo> matches;
    const QString scratch = temporaryConfigDirectory.path();
    if (!options.ranges.isEmpty())
    {
        using SetSink = void (*)(decltype(&MatchVideo::audio), void*);
        auto setSink = audioHandle ? reinterpret_cast<SetSink>(GET_PROC(audioHandle, "audio_capture_set_sink")) : nullptr;
        if (!setSink)
        {
            shutdownGuard();
            if (errorMessage)
                *errorMessage = "Match export requires an updated audio capture plugin";
            return false;
        }
        matches = std::make_unique<MatchVideo>(options.ranges, QString::fromStdString(options.outputPath.string()),
                                               options.separate, scratch, QString::fromStdString(options.ffmpegPath.string()));
        setSink(MatchVideo::audio, matches.get());
    }
    const std::filesystem::path tempVideoPath = matches ? matches->videoPath() : options.outputPath.string() + ".tmp_v.mp4";
    const std::filesystem::path tempAudioPath = matches ? scratch.toStdString() + "/audio.raw" : options.outputPath.string() + ".tmp_a.raw";

    if (!matches && setOutputFn != nullptr)
    {
        setOutputFn(tempAudioPath.string().c_str());
    }

    FfmpegEncoder encoder;
    FfmpegEncoderConfig encoderConfig;
    encoderConfig.ffmpegPath = options.ffmpegPath.string();
    encoderConfig.outputPath = tempVideoPath.string();
    encoderConfig.videoEncoder.clear();
    encoderConfig.width = options.renderWidth;
    encoderConfig.height = options.renderHeight;
    encoderConfig.fps = options.fps;
    encoderConfig.crf = options.crf;

    PortLabelConfig portLabelConfig;
    portLabelConfig.enabled = options.labelPorts;
    portLabelConfig.playerCount = krecData.header.numPlayers;
    portLabelConfig.playerNames = krecData.header.playerNames;
    portLabelConfig.changes = krecData.portChanges;

    const bool chatOverlay = options.includeChat && !krecData.chat.empty();
    if (chatOverlay)
    {
        InitializeChatOverlay(krecData.chat, options.fps, portLabelConfig.enabled && portLabelConfig.playerCount > 0);
        fprintf(stderr, "Showing %zu chat lines\n", krecData.chat.size());
    }

    InitializeFrameCapture(&emulator, &encoder, encoderConfig, krecData.totalInputFrames, portLabelConfig, chatOverlay, matches.get());
    emulator.setFrameCallback(FrameCaptureCallback);

    const m64p_error executeResult = emulator.execute();
    FlushFrameCapture();
    ShutdownChatOverlay();
    encoder.closeEncoder();

    std::string frameCaptureError;
    if (GetFrameCaptureError(&frameCaptureError))
    {
        shutdownGuard();
        if (errorMessage != nullptr)
        {
            // Check before the scratch directory is removed and frees space.
            const QStorageInfo drive(QFileInfo(QString::fromStdString(options.outputPath.string())).absolutePath());
            *errorMessage = drive.isReady() && drive.bytesAvailable() == 0
                ? "No space left on device. Free space on the export drive or choose a different drive."
                : frameCaptureError;
        }
        removeFileIfPresent(tempVideoPath);
        removeFileIfPresent(tempAudioPath);
        return false;
    }

    unsigned int audioFrequency = 33600;
    unsigned long long audioBytes = 0;
    if (getFrequencyFn != nullptr)
    {
        audioFrequency = getFrequencyFn();
    }
    if (getBytesWrittenFn != nullptr)
    {
        audioBytes = getBytesWrittenFn();
    }

    shutdownGuard();

    if (executeResult != M64ERR_SUCCESS || PifReplayJoinStateFailed())
    {
        if (errorMessage != nullptr)
        {
            *errorMessage = PifReplayJoinStateFailed() ? "Couldn't load the game state this replay starts from. "
                                                         "The ROM or RMG-K version is probably different from the players'"
                                                       : "Replay export emulation failed";
        }
        removeFileIfPresent(tempVideoPath);
        removeFileIfPresent(tempAudioPath);
        return false;
    }

    if (matches)
    {
        if (!matches->complete() && errorMessage)
            *errorMessage = "Playback ended before all requested matches could be exported";
        return matches->complete();
    }

    const int capturedFrames = GetCapturedFrameCount();
    if (capturedFrames <= 0)
    {
        if (errorMessage != nullptr)
        {
            *errorMessage = "Replay export did not capture any frames";
        }
        removeFileIfPresent(tempVideoPath);
        removeFileIfPresent(tempAudioPath);
        return false;
    }

    std::error_code errorCode;
    std::filesystem::remove(options.outputPath, errorCode);
    errorCode.clear();

    if (audioBytes > 0)
    {
        std::string muxError;
        if (!MuxVideoAndAudio(options.ffmpegPath.string(),
                              tempVideoPath.string(),
                              tempAudioPath.string(),
                              audioFrequency,
                              audioBytes,
                              capturedFrames,
                              options.fps,
                              options.outputPath.string(),
                              &muxError))
        {
            fprintf(stderr,
                    "Audio mux failed, falling back to video-only MP4: %s\n",
                    muxError.c_str());

            std::filesystem::remove(options.outputPath, errorCode);
            errorCode.clear();
            std::filesystem::rename(tempVideoPath, options.outputPath, errorCode);
            if (errorCode)
            {
                if (errorMessage != nullptr)
                {
                    *errorMessage = "Audio mux failed and video-only fallback could not be saved";
                }
                removeFileIfPresent(tempVideoPath);
                removeFileIfPresent(tempAudioPath);
                return false;
            }
        }
    }
    else
    {
        std::filesystem::rename(tempVideoPath, options.outputPath, errorCode);
        if (errorCode)
        {
            if (errorMessage != nullptr)
            {
                *errorMessage = "Failed to move exported video into place";
            }
            removeFileIfPresent(tempVideoPath);
            removeFileIfPresent(tempAudioPath);
            return false;
        }
    }

    removeFileIfPresent(tempVideoPath);
    removeFileIfPresent(tempAudioPath);

    // the export window tells the user (KailleraPlaybackDialog)
    if (GetPifReplayFrameIndex() < krecData.totalInputFrames)
    {
        fprintf(stderr, "Replay export incomplete: %d of %d inputs\n",
                GetPifReplayFrameIndex(), krecData.totalInputFrames);
    }
    return true;
}

} // namespace

bool IsReplayExportRequested(const QCommandLineParser& parser)
{
    return parser.isSet(kExportKrecOption);
}

int RunReplayExportFromCommandLine(const QCommandLineParser& parser)
{
#ifndef _WIN32
    //Ignore SIGPIPE in export mode to handle errors if the export process fails
    signal(SIGPIPE, SIG_IGN);
#endif

    ReplayExportOptions options;
    std::string errorMessage;
    if (!parseOptions(parser, options, &errorMessage))
    {
        printExportError(errorMessage);
        return 1;
    }

    if (!runReplayExport(options, &errorMessage))
    {
        printExportError(errorMessage);
        return 1;
    }

    if (options.separate)
        fprintf(stderr, "Exported %d match videos\n", int(options.ranges.size()));
    else
        fprintf(stderr, "Replay export finished: %s\n", options.outputPath.string().c_str());
    return 0;
}

} // namespace KailleraExport
