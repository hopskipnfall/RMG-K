#include "MatchVideo.hpp"
#include "FfmpegEncoder.hpp"

#include <cstdio>
#include <QDir>
#include <QFileInfo>
#include <QProcess>
#include <QSaveFile>

namespace KailleraExport
{
QString matchVideoPath(const QString& base, int number)
{
    const QFileInfo file(base);
    return file.absoluteDir().filePath(file.completeBaseName() + QStringLiteral(" - %1.mp4").arg(number, 2, 10, QLatin1Char('0')));
}

MatchVideo::MatchVideo(const QList<VideoRange>& ranges, const QString& base, bool separate,
                       const QString& scratch, const QString& ffmpeg)
    : m_ranges(ranges), m_base(base), m_scratch(scratch), m_ffmpeg(ffmpeg), m_separate(separate),
      m_audio(scratch + QStringLiteral("/match.raw"))
{
}

void MatchVideo::audio(void* context, const void* samples, int bytes)
{
    static_cast<MatchVideo*>(context)->m_pending.append(static_cast<const char*>(samples), bytes);
}

std::string MatchVideo::videoPath() const
{
    return (m_scratch + QStringLiteral("/frames.mp4")).toStdString();
}

bool MatchVideo::capture(int inputsRead)
{
    const auto& range = m_ranges.at(m_index);
    // The callback runs after the input was consumed. Keep all rendered
    // frames between reads, including pauses, on the same source clock.
    const bool writing = inputsRead > range.start && inputsRead <= range.start + range.length;
    if (m_lastProgress < 0 || inputsRead - m_lastProgress >= 60 || (writing && (!m_frames || lastFrame(inputsRead))))
    {
        fprintf(stderr, "Match progress: %d %d %d %d %d %d\n", range.number, m_index + 1,
                int(m_ranges.size()), int(writing), inputsRead, m_ranges.last().start + m_ranges.last().length);
        m_lastProgress = inputsRead;
    }
    if (writing)
    {
        if (!m_frames && !m_audio.open(QIODevice::WriteOnly | QIODevice::Truncate))
            m_audioError = true;
        if (!m_audioError && m_audio.write(m_pending) != m_pending.size())
            m_audioError = true;
        ++m_frames;
    }
    m_pending.clear();
    return writing;
}

bool MatchVideo::lastFrame(int inputsRead) const
{
    const auto& range = m_ranges.at(m_index);
    return inputsRead >= range.start + range.length;
}

bool MatchVideo::closesFile() const
{
    return m_separate || m_index + 1 == m_ranges.size();
}

bool MatchVideo::appendAudio(std::string& error)
{
    // Fit each clip independently to exactly 800 stereo samples per video
    // frame at 48 kHz. The N64 audio clock and the 60 fps video clock can
    // differ slightly. A single correction over the whole file would allow
    // those differences to accumulate at the joins.
    if (m_audioError || !m_frames || !m_audio.flush() || !m_audio.size())
    {
        error = "Missing or incomplete audio while recording a match";
        return false;
    }
    const qint64 rate = (m_audio.size() / 4 * 60 + m_frames / 2) / m_frames;
    m_audio.close();
    const qint64 samples = 800LL * m_frames;
    const QString filter = QStringLiteral("aresample=48000,apad=whole_len=%1,atrim=end_sample=%1,"
                                          "afade=t=in:ss=0:ns=240,afade=t=out:ss=%2:ns=240")
                               .arg(samples).arg(samples - 240);
    QProcess convert;
    convert.setStandardOutputFile(m_scratch + QStringLiteral("/audio.raw"),
                                  m_fileFrames ? QIODevice::Append : QIODevice::Truncate);
    convert.start(m_ffmpeg, {"-nostdin", "-v", "error", "-f", "s16le", "-ar", QString::number(rate),
                              "-ac", "2", "-i", m_audio.fileName(), "-af", filter, "-f", "s16le", "pipe:1"});
    if (!convert.waitForStarted() || !convert.waitForFinished(-1) ||
        convert.exitStatus() != QProcess::NormalExit || convert.exitCode() != 0)
    {
        error = "Failed to align match audio: " + convert.readAllStandardError().toStdString();
        return false;
    }
    m_fileFrames += m_frames;
    return true;
}

bool MatchVideo::publish(std::string& error)
{
    const QString output = m_separate ? matchVideoPath(m_base, m_ranges.at(m_index).number) : m_base;
    const QString muxed = m_scratch + QStringLiteral("/complete.mp4");
    const QString audioPath = m_scratch + QStringLiteral("/audio.raw");
    const qint64 bytes = m_fileFrames * 800LL * 4;
    if (QFileInfo(audioPath).size() != bytes)
    {
        error = "Incomplete match soundtrack";
        return false;
    }
    if (!MuxVideoAndAudio(m_ffmpeg.toStdString(), videoPath(), audioPath.toStdString(), 48000,
                          bytes, m_fileFrames, 60.0, muxed.toStdString(), &error))
        return false;

    // The FFmpeg process never writes to the requested destination. A crash
    // or cancellation must leave an existing video and earlier matches intact.
    QFile source(muxed);
    QSaveFile target(output);
    if (!source.open(QIODevice::ReadOnly) || !source.size() || !target.open(QIODevice::WriteOnly))
    {
        error = "Cannot save the match video";
        return false;
    }
    QByteArray buffer(256 * 1024, Qt::Uninitialized);
    for (;;)
    {
        const qint64 n = source.read(buffer.data(), buffer.size());
        if (n < 0 || (n && target.write(buffer.constData(), n) != n))
        {
            error = "Failed to copy the completed video";
            return false;
        }
        if (!n)
            break;
    }
    if (!target.commit())
    {
        error = target.errorString().toStdString();
        return false;
    }
    m_fileFrames = 0;
    return true;
}

bool MatchVideo::finishRange(std::string& error)
{
    if (!appendAudio(error) || (closesFile() && !publish(error)))
        return false;
    m_lastProgress = -1;
    m_frames = 0;
    ++m_index;
    return true;
}
}
