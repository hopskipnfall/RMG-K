/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 * Copyright (C) 2020 Rosalie Wanders <rosalie@mailbox.org>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 3.
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef REPLAYBUILDQUEUE_HPP
#define REPLAYBUILDQUEUE_HPP

#ifdef NETPLAY

#include <QHash>
#include <QProcess>
#include <functional>

QString replayExportProgram();

// The dialog owns the queue. Each recording keeps its outcome across list
// refreshes, and a failed or cancelled job never blocks the next one.
class ReplayBuildQueue : public QObject
{
    Q_OBJECT
public:
    enum State { Ready, Waiting, Building, NoGames, Failed, Canceled, Finished };
    struct Status
    {
        State state = Ready;
        int percent = -1;
        QString reason;
    };

    using QObject::QObject;
    ~ReplayBuildQueue() override;
    void add(const QString& krecPath, const QString& romPath);
    void cancel(const QString& path);
    Status status(const QString& path) const { return m_status.value(path); }
    void setRecordedStarts(std::function<QList<qint64>(const QString&)> starts);

signals:
    void changed(const QString& path);
    void exported();

private:
    struct Export
    {
        QString krecPath;
        QString romPath;
    };
    void startNext();
    void onOutput();
    void readLine(const QString& line);
    void finish(const QString& problem);
    void report(const QString& path, Status status);

    QHash<QString, Status> m_status;
    std::function<QList<qint64>(const QString&)> m_recordedStarts;
    QList<Export> m_queue;
    Export m_current;
    QProcess* m_process = nullptr;

    // what the running export has said
    QString m_pendingOutput;
    QString m_error;
    bool m_incomplete = false;
    int m_written = 0;
    int m_alreadyThere = 0;

    bool m_canceling = false;
};

#endif // NETPLAY
#endif // REPLAYBUILDQUEUE_HPP
