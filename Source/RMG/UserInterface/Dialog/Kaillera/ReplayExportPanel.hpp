/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 * Copyright (C) 2020 Rosalie Wanders <rosalie@mailbox.org>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 3.
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef REPLAYEXPORTPANEL_HPP
#define REPLAYEXPORTPANEL_HPP

#ifdef NETPLAY

#include <QFrame>
#include <QList>
#include <QProcess>
#include <QString>

#include <functional>

class QLabel;
class QListWidget;
class QProgressBar;

namespace UserInterface
{
namespace Dialog
{
class ElidedLabel;
class LobbyButton;
} // namespace Dialog
} // namespace UserInterface

// The program to start for a replay export's process.
QString replayExportProgram();

// Export Replays: turns recordings (.krec) into match replays (.rmgr), one at
// a time in a process of its own, while the Replays window stays usable. Hidden
// until the first one. Its exports end with it.
class ReplayExportPanel : public QFrame
{
    Q_OBJECT

public:
    explicit ReplayExportPanel(QWidget* parent = nullptr);
    ~ReplayExportPanel() override;

    // Starts now, or after the ones ahead of it.
    void add(const QString& krecPath, const QString& romPath);

    // Asked as an export starts: the input records where the recording's
    // matches that already have a replay start, which aren't exported again.
    void setRecordedStarts(std::function<QList<qint64>(const QString&)> starts);

signals:
    // an export ended, and may have written match replays
    void exported();

private:
    struct Export
    {
        QString krecPath;
        QString romPath;
    };

    void startNext();
    void cancelAll();
    void onOutput();
    void readLine(const QString& line);
    // problem: why it failed, empty when it didn't
    void finish(const QString& problem);
    void log(const char* icon, const QString& krecPath, const QString& text);
    void updateLabels();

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

    UserInterface::Dialog::ElidedLabel* m_statusLabel = nullptr;
    QLabel* m_queueLabel = nullptr;
    QProgressBar* m_progressBar = nullptr;
    UserInterface::Dialog::LobbyButton* m_cancelButton = nullptr;
    QListWidget* m_history = nullptr;
};

#endif // NETPLAY
#endif // REPLAYEXPORTPANEL_HPP
