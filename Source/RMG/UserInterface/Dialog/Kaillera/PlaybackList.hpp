/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 * Copyright (C) 2020 Rosalie Wanders <rosalie@mailbox.org>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 3.
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#pragma once

#include <QTreeWidget>
#include <QSet>
class QComboBox;

// Only the first field is visible. The others hold the recording metadata
// shared by the session renderer, sorting, transport and export dialog.
enum PlaybackColumn
{
    ColumnDate,
    ColumnPlayers,
    ColumnGame,
    ColumnResult,
    ColumnDuration,
    ColumnSize,
    ColumnFile,
    ColumnCount
};

enum PlaybackRole
{
    kEntryRole = Qt::UserRole + 1, // zero for the session, otherwise the game number
    kStartRole,
    kLengthRole,
    kTimestampRole,
    kMatchesKeyRole,
    kScanningRole,
    kScoreRole,
    kStocksRole,
    kLineupRole,
    kWinnersRole,
    kRosterRole,
    kScoreNamesRole,
    kPathRole,
    kBuildLabelRole,
    kBuildReasonRole,
    kBuildActionRole,
    kRomRole,
    kLooseRole,
    kRatingRole,
    kReasonRole,
    kDesyncRole,
    kRomNameRole,
    kCopiesRole,
    kUnreadableRole,
    kPlayProblemRole, // why a match can't be played, empty when it can
    kPlaySourceRole,  // what a match is played from (ReplayMatches::PlaySource)
    kPlayTipRole,     // Play Match's tooltip
    kMatchGameRole    // the ROM's name as the match's file gives it
};

class PlaybackItem final : public QTreeWidgetItem
{
public:
    bool operator<(const QTreeWidgetItem& other) const override;
    void updateDescription();
};

class PlaybackList final : public QTreeWidget
{
    Q_OBJECT

public:
    struct ViewState
    {
        QString selected;
        QSet<QString> expanded;
        QString top;
        int offset = 0;
        int scroll = 0;
    };
    ViewState saveView() const;
    void restoreView(const ViewState& state);
    explicit PlaybackList(QWidget* parent);
    QComboBox* makeSortBox(QWidget* parent);

signals:
    void playRequested();
    void buildRequested(QTreeWidgetItem* session);

protected:
    void mousePressEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void contextMenuEvent(QContextMenuEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

private:
    bool onBuild(const QPoint& pos) const;
    bool onDisclosure(const QPoint& pos) const;
};
