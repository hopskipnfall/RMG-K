#pragma once

class QCommandLineParser;

namespace KailleraExport
{

// Plays --export-krec on --export-rom without video or sound, and records its
// matches as .rmgr files under the --export-rmgr folder.
int RunRmgrExportFromCommandLine(const QCommandLineParser& parser);

} // namespace KailleraExport
