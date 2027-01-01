/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 * Copyright (C) 2020 Rosalie Wanders <rosalie@mailbox.org>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 3.
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef KAILLERAPLAYBACKDIALOG_HPP
#define KAILLERAPLAYBACKDIALOG_HPP

#ifdef NETPLAY

#include "ReplayMatchScanner.hpp"
#include "PlaybackList.hpp"
#include <optional>
#include "Utilities/KailleraExport/MatchVideo.hpp"
#include <QTemporaryDir>
#include <memory>

#include <RMG-Core/Replay/StagedMatch.hpp>

#include <QDialog>
#include <QHash>
#include <QTimer>
#include <QTreeWidget>
#include <QPushButton>
#include <QLabel>
#include <QProcess>
#include <QProgressDialog>
#include <QElapsedTimer>
#include <QComboBox>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonObject>
#include <QScrollArea>
#include <QVector>

#include <functional>

class PlaybackTimeline;
class ReplayBuildQueue;
class QAbstractButton;

namespace UserInterface
{
namespace Dialog
{
class ElidedLabel;
class GameBadge;
} // namespace Dialog
} // namespace UserInterface

class KailleraPlaybackDialog : public QDialog
{
    Q_OBJECT

public:
    explicit KailleraPlaybackDialog(QWidget* parent = nullptr);
    ~KailleraPlaybackDialog() override;

    // jumps the playback to a .krec record (starts the selected recording
    // when stopped)
    void seekTo(int record);

protected:
    void changeEvent(QEvent* event) override;

private slots:
    void onPlaybackPlay();
    void onPlaybackStop();
    void onPlaybackPause();
    void onPlaybackStepForward();
    void onPlaybackBack();
    void onPlaybackForward();
    void onPlaybackAddBookmark();
    void onPlaybackSpeedChanged(int index);
    void onPlaybackSelectionChanged();
    void onPlaybackDelete();
    void onPlaybackRefresh();
    void onPlaybackOpenFolder();
    void showSelectedFile();
    void onPlaybackExport();
    void buildReplays(QTreeWidgetItem* session);
    void onPlaybackTimer();
    void onExportProcessOutput();
    void onExportProcessFinished(int exitCode, QProcess::ExitStatus exitStatus);

private:
    struct ExportSettings
    {
        QString outputPath;
        QList<KailleraExport::VideoRange> matches;
        bool singleMatch = false;
        bool split = false;
        bool merged = false;
        int leftOut = 0; // matches with no position, not in `matches`
        int renderWidth = 960;
        int renderHeight = 720;
        bool includeChat = false;
        bool labelPorts = false;
    };

    // A match being played from its .rmgr (see ReplayMatches::ChoosePlaySource).
    // Records are counted from the file's first, the countdown's.
    struct MatchSource
    {
        QString path; // the .rmgr
        // the session's recording, when the match has a position in it: what
        // plays should the file not
        QString recording;
        int recordingStart = 0;
        int recordingLength = 0;
        CoreMatchPlayback playback;
        std::string krec; // its inputs as a recording
        QString rom;
        int first = 0; // the first record shown, with the fighters entering
        int end = 0;   // past the match's last
    };

    // a bookmark in a recording's metadata
    struct Bookmark
    {
        int record = 0;
        QString label;    // as shown
        QString kind;     // "user" for the ones added here
        int index = -1;   // in the metadata's bookmarks array
    };

    void setupUI();
    // the window's sheet for the application's light or dark (the main
    // window's design language); does nothing when that hasn't changed
    void applyPlaybackTheme();
    // replay metadata appended to the .krec (bookmarks; ranked replays add
    // their module and write journal). False when the recording has none.
    static bool loadReplayMetadata(const QString& krecPath, QJsonObject& metadata);
    // changes a recording's bookmarks; false (after telling the user) when
    // they can't be saved
    bool editBookmarks(const QString& krecPath, const std::function<void(QJsonArray&)>& edit);
    void renameBookmark(const Bookmark& bookmark);
    void deleteBookmark(const Bookmark& bookmark);
    // the recording the bookmarks and timeline belong to: the one playing,
    // else the selected one
    QString timelineRecordingPath() const;
    int selectedRecordingFrames() const;
    void refreshBookmarks();
    // path: a recording, or the file of m_matchSource
    void startPlayback(const QString& path);
    // plays the selected entry's recording from record `start`; length: of
    // the match to stop after, -1 for the whole recording
    void playRecording(const QString& krecPath, int start, int length);
    void playMatchFile(const QTreeWidgetItem* item);
    // false, saying why, when the match's file can't be played. Fills in the
    // recording to fall back on either way.
    bool loadMatch(const QTreeWidgetItem* item, MatchSource& source, QString& error);
    // the file couldn't be played: the recording instead, or why not
    void matchFailed(const QString& error);
    // whether what's playing (or restarting) is a match's file
    bool playingMatchFile() const;
    bool isMatchStarting() const;
    // whether a game is still open, closing ones included: none can start yet
    bool isGameOpen() const;
    // the file Play would play the selected match from, empty when it wouldn't
    QString selectedMatchFile() const;
    QTreeWidgetItem* itemForMatch(const QString& path) const;
    // the record the timeline starts at
    int timelineBase() const;
    // restarting = stopping to replay from the start (a jump back)
    void stopPlayback(bool restarting);
    void finishSeek();
    void updateTimeline();
    void syncSpeedCombo();
    void updatePlaybackControls();
    // the player card's heading: the recording the timeline is for, or what
    // to do when there's none
    void updateNowShowing();
    const QTreeWidgetItem* shownMatch() const;
    static QString matchKey(const QTreeWidgetItem* match);
    // the list's count and its empty note, and the buttons that need a
    // recording selected
    void updateListState();
    // the list's row for a recording's file, null for none
    QTreeWidgetItem* itemForRecording(const QString& krecPath) const;
    void populatePlaybackList();
    // finds a recording's ROM for its game's name, once per refresh
    void resolveRom(const QString& game);
    // the ROM a match file needs, empty when not listed; recordingGame: the
    // session's recording's game, empty without one
    QString matchRom(const std::string& game, const QString& recordingGame);
    // what a match is played from, why it can't be and what Play Match says
    void setPlaySource(QTreeWidgetItem* item, const ReplayMatches::Match& match, bool inRecording,
                       const QString& rom);
    // looks for the listed recordings' match replays in the background
    void startMatchScan();
    // shows what the search has found so far
    void takeMatchResults();
    // a recording's row, with its matches under it
    void setMatches(QTreeWidgetItem* recording, const std::vector<ReplayMatches::Match>& matches);
    // the input records the recording's listed matches start at
    QList<qint64> matchStarts(const QString& krecPath) const;
    QString getSelectedRecordingPath() const;
    QString getSelectedRecordingGameName(QString* recordingPath = nullptr, int* totalFrames = nullptr) const;
    // recordingTitle: the players and the game, for the window's heading
    bool promptForExportSettings(const QString& defaultOutputPath, const QString& recordingTitle,
                                 const QString& gameName, ExportSettings& settings);
    QString resolveExportFfmpegPath();
    QString promptForFfmpegPath();
    QString downloadManagedFfmpeg();
    // incomplete: why the video is shorter than the replay, or empty
    void showExportFinishedDialog(const QString& outputPath, const QString& incomplete);
    void resetExportUi();
    void startExportProcess(const QString& recordingPath,
                            const QString& romPath,
                            const ExportSettings& settings,
                            const QString& ffmpegPath,
                            int totalFrames);
    void processExportOutputText(const QString& text, bool finalizePartialLine = false);
    void processExportOutputLine(const QString& line);
    void updateExportProgressDialog();
    QString buildExportProgressSummary() const;
    double estimateExportFinalizeSeconds() const;
    bool isExportCaptureComplete() const;
    bool isExportFinalizing() const;
    double exportProgressFraction() const;

    int m_styledDark = -1;
    PlaybackList* m_playbackList = nullptr;
    ReplayMatchScanner m_matchScanner;
    bool m_scanPending = false;
    std::optional<PlaybackList::ViewState> m_refreshView;
    QHash<QString, QList<qint64>> m_matchStarts; // by recording
    // the match being played: playback stops at m_matchStop unless the user
    // jumps outside it, -1 when a whole recording plays
    int m_matchStart = -1;
    QString m_shownMatchKey; // of the match the panel names
    int m_matchStop = -1;
    QPushButton* m_btnPlay = nullptr;
    QPushButton* m_btnPause = nullptr;
    QPushButton* m_btnStepForward = nullptr;
    QPushButton* m_btnBack = nullptr;
    QPushButton* m_btnForward = nullptr;
    QPushButton* m_btnAddBookmark = nullptr;
    QPushButton* m_btnStop = nullptr;
    QLabel* m_speedLabel = nullptr;
    QComboBox* m_speedCombo = nullptr;
    PlaybackTimeline* m_timeline = nullptr;
    QScrollArea* m_bookmarkScroll = nullptr;
    QWidget* m_bookmarkRow = nullptr;      // one button per bookmark
    QHBoxLayout* m_bookmarkLayout = nullptr;
    QVector<Bookmark> m_bookmarks;         // of timelineRecordingPath()
    QString m_bookmarksPath;
    // recording being played, or the match file
    QString m_activeRecordingPath;
    std::optional<MatchSource> m_matchSource; // the last match file played
    QString m_playbackNote;                   // said while it plays
    QHash<QString, QString> m_matchRoms;      // by game, once per refresh
    int m_seekTarget = -1;           // fast-forwarding to this record
    int m_seekFrom = 0;              // the record that jump started from
    int m_restartSeekTarget = -1;    // seek after restarting the playback
    bool m_seekPause = false;        // pause when the jump lands
    int m_speed = 100;               // playback speed picked here, in percent
    bool m_speedApplied = false;     // m_speed set on the running emulation
    int m_playbackTotal = 0;         // records in the recording being played
    bool m_stepping = false;         // a frame step's resume/pause is running
    QPushButton* m_btnPBDelete = nullptr;
    QAbstractButton* m_btnPBRefresh = nullptr;
    QPushButton* m_btnExport = nullptr;
    void updateBuildAction(QTreeWidgetItem* session);
    // by game name: the ROM that builds its replays (null when there's none,
    // empty when it can't), and that ROM's name as .rmgr files give it
    QHash<QString, QString> m_buildRoms;
    QHash<QString, QString> m_recordableNames;
    ReplayBuildQueue* m_replayExports = nullptr;
    QPushButton* m_btnShowFile = nullptr;
    QLabel* m_frameLabel = nullptr;
    QLabel* m_countLabel = nullptr;        // the list heading's count
    QWidget* m_emptyNote = nullptr;        // over the list while it has no rows
    UserInterface::Dialog::GameBadge* m_gameBadge = nullptr;
    UserInterface::Dialog::ElidedLabel* m_titleLabel = nullptr;     // the players
    UserInterface::Dialog::ElidedLabel* m_subtitleLabel = nullptr;  // the game
    bool m_playbackWasActive = false;
    bool m_isPaused = false;
    bool m_exportCanceled = false;
    QString m_exportOutputPath;
    std::unique_ptr<QTemporaryDir> m_matchScratch;
    QString m_matchExportPhase;
    int m_exportVideoCount = 1;
    QString m_exportLog;
    QString m_exportPendingOutput;
    QString m_exportStatusLine;
    QString m_exportVideoEncoder;
    QString m_exportIncomplete; // see showExportFinishedDialog
    int m_exportCapturedFrames = 0;
    int m_exportTotalFrames = 0;
    qint64 m_exportCaptureCompleteElapsedMs = -1;
    QElapsedTimer m_exportElapsedTimer;

    QTimer* m_playbackTimer = nullptr;
    QProcess* m_exportProcess = nullptr;
    QProgressDialog* m_exportProgressDialog = nullptr;
};

#endif // NETPLAY
#endif // KAILLERAPLAYBACKDIALOG_HPP
