/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 * Copyright (C) 2020 Rosalie Wanders <rosalie@mailbox.org>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 3.
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "ReplayBuildQueue.hpp"

#ifdef NETPLAY

#include <RMG-Core/Directories.hpp>

#include <QCoreApplication>
#include <QDir>
#include <QRegularExpression>
#include <algorithm>

static QString replaysDirectory()
{
    return QDir(QString::fromStdU16String(CoreGetDefaultReplayDirectory().u16string())).absolutePath();
}

QString replayExportProgram()
{
    /* Hack for AppImages - this normally runs the RMG-K binary directly, which doesn't have the environment
     * that would be set by AppRun and thus fails to load libRMG-Core
     *
     * This is also true for upstream RMG, but they don't invoke a separate process like this
     * so it's a problem only in this case
     *
     * Thus if it's the AppImage, run AppRun inside the AppImage instead of the RMG-K binary
     * The "APPIMAGE" and "APPDIR" envvars are set for app images
     */
    if (getenv("APPIMAGE"))
    {
        //APPDIR is the root directory inside the app image
        return QString(getenv("APPDIR")) + "/AppRun";
    }
    return QCoreApplication::applicationFilePath();
}

ReplayBuildQueue::~ReplayBuildQueue()
{
    if (m_process != nullptr)
    {
        m_process->disconnect(this);
        m_process->kill();
        m_process->waitForFinished(1000);
    }
}

void ReplayBuildQueue::add(const QString& krecPath, const QString& romPath)
{
    const State state = status(krecPath).state;
    if (state == Waiting || state == Building)
        return;
    m_queue.append({krecPath, romPath});
    report(krecPath, {Waiting});
    startNext();
}

void ReplayBuildQueue::report(const QString& path, Status status)
{
    m_status.insert(path, status);
    emit changed(path);
}

void ReplayBuildQueue::setRecordedStarts(std::function<QList<qint64>(const QString&)> starts)
{
    m_recordedStarts = std::move(starts);
}

void ReplayBuildQueue::startNext()
{
    if (m_process != nullptr || m_queue.isEmpty())
    {
        return;
    }

    m_current = m_queue.takeFirst();
    m_pendingOutput.clear();
    m_error.clear();
    m_incomplete = false;
    m_written = 0;
    m_alreadyThere = 0;
    m_canceling = false;

    m_process = new QProcess(this);
    m_process->setProcessChannelMode(QProcess::MergedChannels);
    m_process->setProgram(replayExportProgram());
    QStringList arguments{"--export-krec", m_current.krecPath,
                          "--export-rom", m_current.romPath,
                          "--export-rmgr", replaysDirectory()};
    if (m_recordedStarts)
    {
        for (const qint64 start : m_recordedStarts(m_current.krecPath))
        {
            arguments << "--export-rmgr-skip" << QString::number(start);
        }
    }
    m_process->setArguments(arguments);
    connect(m_process, &QProcess::readyRead, this, &ReplayBuildQueue::onOutput);
    connect(m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        // any other error is followed by finished()
        if (error == QProcess::FailedToStart)
        {
            finish(m_process->errorString());
        }
    });
    connect(m_process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this,
            [this](int exitCode, QProcess::ExitStatus status) {
                onOutput();
                if (status == QProcess::NormalExit && exitCode == 0)
                {
                    finish({});
                    return;
                }
                finish(m_error.isEmpty() ? tr("Build Replays stopped unexpectedly.") : m_error);
            });
    report(m_current.krecPath, {Building});
    m_process->start();
}

void ReplayBuildQueue::cancel(const QString& path)
{
    if (m_process && m_current.krecPath == path)
    {
        m_canceling = true;
        m_process->kill(); // finished() advances the queue once the process exits
    }
    else if (m_queue.removeIf([&](const Export& job) { return job.krecPath == path; }))
        report(path, {Canceled});
}

void ReplayBuildQueue::onOutput()
{
    m_pendingOutput += QString::fromUtf8(m_process->readAll());
    for (qsizetype end; (end = m_pendingOutput.indexOf('\n')) >= 0;)
    {
        readLine(m_pendingOutput.left(end).trimmed());
        m_pendingOutput.remove(0, end + 1);
    }
}

// What RunRmgrExportFromCommandLine prints.
void ReplayBuildQueue::readLine(const QString& line)
{
    static const QRegularExpression progress("^Captured (\\d+) / (\\d+) frames");
    static const QRegularExpression matches("^Replay export matches: (\\d+) new, (\\d+) already there$");
    static const QString failed = QStringLiteral("Replay export failed: ");

    if (const auto match = progress.match(line); match.hasMatch())
    {
        const qint64 total = std::max(1, match.captured(2).toInt());
        const int percent = std::clamp<int>(100LL * match.captured(1).toInt() / total, 0, 100);
        if (status(m_current.krecPath).percent != percent)
            report(m_current.krecPath, {Building, percent});
    }
    else if (const auto match = matches.match(line); match.hasMatch())
    {
        m_written = match.captured(1).toInt();
        m_alreadyThere = match.captured(2).toInt();
    }
    else if (line.startsWith(QStringLiteral("Wrote ")))
        ++m_written;
    else if (line.startsWith(QStringLiteral("Replay export incomplete: ")))
    {
        m_incomplete = true;
    }
    else if (line.startsWith(failed))
    {
        m_error = line.mid(failed.size());
    }
}

void ReplayBuildQueue::finish(const QString& problem)
{
    m_process->deleteLater();
    m_process = nullptr;

    const QString path = m_current.krecPath;
    if (m_canceling)
        report(path, {Canceled});
    else if (!problem.isEmpty() || m_incomplete)
    {
        const int count = m_written + m_alreadyThere;
        QString reason = !problem.isEmpty() ? problem : tr("Playback ended early.");
        if (count)
            reason.prepend(count == 1 ? tr("Found one match. ") : tr("Found %1 matches. ").arg(count));
        report(path, {Failed, -1, reason});
    }
    else
        report(path, {m_written + m_alreadyThere > 0 ? Finished : NoGames});
    // Even a failed job may have produced some files.
    emit exported();
    startNext();
}

#endif // NETPLAY
