#pragma once

class QCommandLineParser;

namespace KailleraExport
{

// Plays the match of --export-play-rmgr from that .rmgr alone on --export-rom,
// without video or sound, and records it again under the --export-rmgr folder.
int RunRmgrPlaybackFromCommandLine(const QCommandLineParser& parser);

} // namespace KailleraExport
