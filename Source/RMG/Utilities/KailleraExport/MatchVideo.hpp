#pragma once

#include <QFile>
#include <QString>
#include <QList>
#include <string>

namespace KailleraExport
{
struct VideoRange
{
    int number;
    int start; // zero-based input record, inclusive
    int length;
};

QString matchVideoPath(const QString& base, int number);

// One replay pass, with an encoder per output and an audio cut at every
// match boundary. Only complete, muxed videos are published.
class MatchVideo
{
public:
    MatchVideo(const QList<VideoRange>& ranges, const QString& base, bool separate,
               const QString& scratch, const QString& ffmpeg);

    static void audio(void* context, const void* samples, int bytes);
    bool capture(int inputsRead);
    bool lastFrame(int inputsRead) const;
    bool closesFile() const;
    bool finishRange(std::string& error);
    bool complete() const { return m_index == m_ranges.size(); }
    std::string videoPath() const;

private:
    bool appendAudio(std::string& error);
    bool publish(std::string& error);
    QList<VideoRange> m_ranges;
    QString m_base, m_scratch, m_ffmpeg;
    bool m_separate;
    int m_index = 0;
    int m_frames = 0;
    int m_fileFrames = 0;
    int m_lastProgress = -1;
    QByteArray m_pending;
    QFile m_audio;
    bool m_audioError = false;
};
}
