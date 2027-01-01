#pragma once

#include "EmulatorProxy.hpp"

#include <QTemporaryDir>

#include <RMG-Core/Replay/KrecConversion.hpp>

#include <filesystem>
#include <optional>
#include <string>

class QCommandLineParser;

namespace KailleraExport
{

// What the headless .rmgr exports (from a .krec, and from a .rmgr) share: an
// emulator without video or sound whose matches get recorded.
class RmgrRecording
{
public:
    ~RmgrRecording();

    // Opens the --export-rom ROM with the recorder's plugins and `numPlayers`
    // controllers, ready to be set up as the match was.
    bool open(const QCommandLineParser& parser, int numPlayers, int countPerOpDenomPot, std::string& error);

    EmulatorProxy emulator;
    // the --export-rmgr folder and the plugins are filled in by open()
    CoreKrecConversion conversion;
    std::filesystem::path romPath;

private:
    std::optional<QTemporaryDir> m_ConfigDirectory;
    bool m_Initialized = false;
};

std::filesystem::path PathOption(const QCommandLineParser& parser, const char* name);

// Says what was written; false when the emulation or a write failed.
bool ReportRmgrRecording(const CoreKrecConversionResult& result, bool emulationFailed, std::string& error);

// Runs an export with the core's messages going to stderr, and returns the
// process's exit code.
int RunRmgrRecording(const QCommandLineParser& parser,
                     bool (*run)(const QCommandLineParser&, std::string&));

} // namespace KailleraExport
