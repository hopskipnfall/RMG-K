/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 * Copyright (C) 2020 Rosalie Wanders <rosalie@mailbox.org>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 3.
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "KailleraPlaybackDialog.hpp"
#include "MatchKrec.hpp"
#include "PlaybackList.hpp"
#include "PlaybackTimeline.hpp"
#include "ReplayBuildQueue.hpp"
#include "UserInterface/MainWindow.hpp"
#include "Utilities/KailleraExport/FfmpegEncoder.hpp"
#include "Utilities/KailleraExport/KrecParser.hpp"
#ifdef RMGK_HAVE_REPLAY_MATCHES
#include "Utilities/KailleraExport/RmgrPlaybackFile.hpp"
#endif

#ifdef NETPLAY

#include <RMG-Core/Archive.hpp>
#include <RMG-Core/CachedRomHeaderAndSettings.hpp>
#include <RMG-Core/Directories.hpp>
#include <RMG-Core/Settings.hpp>
#include <RMG-Core/Kaillera.hpp>
#include <RMG-Core/Replay/KrecConversion.hpp>
#include <RMG-Core/Emulation.hpp>
#include <RMG-Core/Error.hpp>
#include <RMG-Core/Cheats.hpp>
#include <RMG-Core/GameOptions.hpp>
#include <RMG-Core/GameFixes.hpp>
#include <RMG-Core/NetplaySave.hpp>
#include <RMG-Core/RomSettings.hpp>
#include <RMG-Core/SpeedFactor.hpp>

#include "n02_client.h"

#include "UserInterface/Dialog/Lobby/GameSettingsDialog.hpp"
#include "UserInterface/Dialog/Lobby/LobbyTheme.hpp"
#include "UserInterface/Dialog/Lobby/LobbyWidgets.hpp"

#include <QApplication>
#include <QDateTime>
#include <QPainter>
#include <QTextDocument>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QMessageBox>
#include <QDesktopServices>
#if defined(Q_OS_LINUX)
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#endif
#include <QUrl>
#include <QDir>
#include <QFileInfo>
#include <QFileDialog>
#include <QCoreApplication>
#include <QProgressBar>
#include <QRegularExpression>
#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QNetworkReply>
#include <QEventLoop>
#include <QCryptographicHash>
#include <QFile>
#include <QStandardPaths>
#include <QLineEdit>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QFrame>
#include <QCheckBox>
#include <QRadioButton>
#include <QButtonGroup>
#include <QComboBox>
#include <QListView>
#include <QStringList>
#include <QInputDialog>
#include <QJsonDocument>
#include <QLocale>
#include <QMenu>
#include <QScrollBar>
#include <QHelpEvent>
#include <QToolTip>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>

// the playback speeds offered, in percent
static constexpr int kPlaybackSpeeds[] = {25, 50, 75, 100, 150, 200, 300, 400};
// how far the back / forward buttons jump, in records (10 s)
static constexpr int kPlaybackJumpRecords = 600;
static constexpr int kBookmarkLabelMaxLength = 60;
// how long after a match its playback goes on, so the ending is seen (3 s)
static constexpr int kMatchTailRecords = 180;

namespace LobbyTheme = UserInterface::Dialog::LobbyTheme;
using UserInterface::Dialog::CartridgeTile;
using UserInterface::Dialog::ElidedLabel;
using UserInterface::Dialog::GameBadge;
using UserInterface::Dialog::GameSettingsCatalog;
using UserInterface::Dialog::IconButton;
using UserInterface::Dialog::LobbyBand;
using UserInterface::Dialog::LobbyButton;
using UserInterface::Dialog::SectionMarker;
using UserInterface::Dialog::ToggleSwitch;

static constexpr const char* kManagedFfmpegPackageName = "ffmpeg-8.1-essentials_build";
static constexpr const char* kManagedFfmpegArchiveName = "ffmpeg-8.1-essentials_build.7z";
static constexpr const char* kManagedFfmpegUrl =
    "https://github.com/GyanD/codexffmpeg/releases/download/8.1/ffmpeg-8.1-essentials_build.7z";
static constexpr const char* kManagedFfmpegSha256 =
    "9b299a21fc1ca36ac22e4911f8958404c228e4059583c4651743122a8d0a7e56";

static bool isMatchFile(const QString& path)
{
    return path.endsWith(QLatin1String(".rmgr"), Qt::CaseInsensitive);
}

static QString getKailleraRecordsDirectory()
{
    return QString::fromStdString(CoreGetKailleraRecordsDirectory());
}

// As the user's system writes dates: a pattern of our own would put the parts
// in the wrong order in some languages.
static QString dateText(const QDateTime& when)
{
    return QLocale().toString(when, QLocale::ShortFormat);
}

// The Replays window is drawn in the main window's design language: the
// lobby's tokens, fonts and buttons, in the application's light or dark.
static const LobbyTheme::Tokens& playbackTokens()
{
    return LobbyTheme::appTokens();
}

// a medium lobby button's face: its 34 px less the 3 px lip under it
static constexpr int kPlaybackFaceHeight = 31;
// the lobby's panel headings (Open rooms, Players)
static constexpr int kPlaybackPanelHeaderHeight = 42;

// What the application's sheet (AppTheme) doesn't already draw the lobby's
// way: the two cards, the rules in them, and the recordings list, whose rows
// are painted by hand. Every window this one opens (export, message boxes,
// bookmark names) inherits it, so it styles nothing they'd want from the
// application's sheet: their buttons, fields and boxes look like every other
// window's.
static QString buildPlaybackStyleSheet()
{
    const LobbyTheme::Tokens& t = playbackTokens();
    QString qss = QStringLiteral(R"(
        QLabel#KailleraPaneMeta { color: @muted; }
        QLabel#PlaybackCaption { color: @heading; }

        QFrame#KailleraPaneGameList, QFrame#PlaybackPlayerCard {
            background-color: @panel; border: 1px solid @line; border-radius: 10px;
        }
        QFrame#FieldRule { background-color: @line; max-height: 1px; min-height: 1px; border: none; }
        QTreeWidget#KailleraSurface {
            background: transparent; border: none; border-radius: 0; outline: 0; gridline-color: transparent;
            color: @ink; selection-background-color: transparent; selection-color: @ink;
        }
    )");

    const std::pair<const char*, QColor> colors[] = {
        // Longest names first, so @panel2 isn't half-replaced by @panel.
        // small display-font captions, as the lobby's: light uses full ink
        {"@heading", t.dark ? t.ink2 : t.ink},
        {"@panel", t.panel}, {"@line", t.line},
        {"@ink2", t.ink2}, {"@ink", t.ink}, {"@muted", t.muted},
    };
    for (const auto& [name, color] : colors)
    {
        qss.replace(QLatin1String(name), LobbyTheme::css(color));
    }
    return qss;
}

// Tooltip text as it is: the names in it come from a file or another player,
// and a tooltip would show anything that looks like HTML as rich text.
static QString plainToolTip(const QString& text)
{
    return Qt::mightBeRichText(text) ? text.toHtmlEscaped().prepend(QStringLiteral("<span>")).append(QStringLiteral("</span>")) : text;
}

// An ElidedLabel's text as its tooltip, only when it's cut short.
class ElidedToolTipFilter final : public QObject
{
  public:
    using QObject::QObject;

  protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        auto* label = qobject_cast<ElidedLabel*>(watched);
        if (label == nullptr || event->type() != QEvent::ToolTip)
        {
            return QObject::eventFilter(watched, event);
        }
        const QString text = label->text();
        if (!text.isEmpty() && QFontMetrics(label->font()).horizontalAdvance(text) > label->width())
        {
            QToolTip::showText(static_cast<QHelpEvent*>(event)->globalPos(), plainToolTip(text), label);
        }
        else
        {
            QToolTip::hideText();
        }
        return true;
    }
};

// running or paused (CoreIsEmulationRunning() is false while paused)
static bool emulationAlive()
{
    return CoreIsEmulationRunning() || CoreIsEmulationPaused();
}

// the selected row, null for none: the selection, which accessibility tools
// can move without the current item
static QTreeWidgetItem* selectedPlaybackItem(const QTreeWidget* list)
{
    if (list == nullptr)
    {
        return nullptr;
    }
    const QList<QTreeWidgetItem*> selected = list->selectedItems();
    return selected.value(0);
}

// the recording's row a row is or belongs to
static QTreeWidgetItem* recordingRow(QTreeWidgetItem* item)
{
    return item != nullptr && item->parent() != nullptr ? item->parent() : item;
}

// "4:12"
static QString playbackDurationText(qint64 records)
{
    const qint64 seconds = records / 60;
    return QString("%1:%2").arg(seconds / 60).arg(seconds % 60, 2, 10, QChar('0'));
}

static QString playbackSizeText(qint64 size)
{
    if (size <= 1024)
        return QString::number(size) + " B";
    if (size < 1024 * 1000)
        return QString::number(size / 1024) + " kB";
    return QString("%1.%2 MB").arg(size / (1024 * 1000)).arg((size % (1024 * 1000)) / (1024 * 100));
}

// A button of the Replays window and the windows it opens: the lobby's raised
// button, in the application's light or dark, its label centered on its icon.
static LobbyButton* makePlaybackButton(const QString& text, LobbyButton::Kind kind, const QString& iconName,
                                       QWidget* parent, LobbyButton::Size size = LobbyButton::Size::Medium)
{
    auto* button = new LobbyButton(text, kind, parent);
    button->setAppChrome(true);
    button->setButtonSize(size);
    if (!iconName.isEmpty())
    {
        button->setIconName(iconName);
    }
    return button;
}

// A small display-font caption ("SPEED", "JUMP TO"), as the lobby labels its
// fields: as tall as the buttons beside it, its capitals on their faces'
// middle (above the lip).
static QLabel* makePlaybackCaption(const QString& text, int buttonHeight, int lip, QWidget* parent)
{
    auto* label = new QLabel(text.toUpper(), parent);
    label->setObjectName("PlaybackCaption");
    const QFont font = LobbyTheme::pixelFont(11, 0.8);
    label->setFont(font);
    label->setFixedHeight(buttonHeight);
    // the display font's capitals sit high in its line box: room on top moves
    // the centered line down by half of it
    label->setContentsMargins(0, static_cast<int>(std::lround(2 * LobbyTheme::pixelTextDrop(font))), 0, lip);
    return label;
}

// The pieces of a window opened from Replays, as the lobby's dialogs build
// theirs (Create Room, the save data windows): a band with an icon and a
// display-font title over a muted line, rules between the parts, small
// capitals over each field, and Cancel then the main action at the right.
static QWidget* makePlaybackDialogHeader(QWidget* lead, const QString& title, const QString& subtitle, QWidget* parent)
{
    auto* header = new LobbyBand(parent);
    auto* layout = new QHBoxLayout(header);
    layout->setContentsMargins(18, 12, 18, 12);
    layout->setSpacing(12);
    lead->setParent(header);
    layout->addWidget(lead);
    auto* words = new QVBoxLayout();
    words->setSpacing(1);
    auto* titleLabel = new QLabel(title.toUpper(), header);
    titleLabel->setFont(LobbyTheme::pixelFont(15, 0.5));
    words->addWidget(titleLabel);
    auto* subtitleLabel = new ElidedLabel(LobbyTheme::Role::Muted, header);
    subtitleLabel->setText(subtitle.isEmpty() ? QStringLiteral("—") : subtitle);
    subtitleLabel->setFont(LobbyTheme::uiFont(11));
    subtitleLabel->installEventFilter(new ElidedToolTipFilter(subtitleLabel));
    words->addWidget(subtitleLabel);
    layout->addLayout(words, 1);
    return header;
}

static QFrame* makePlaybackRule(QWidget* parent)
{
    auto* rule = new QFrame(parent);
    rule->setObjectName("FieldRule");
    return rule;
}

static QLabel* makePlaybackFieldLabel(const QString& text, QWidget* parent)
{
    auto* label = new QLabel(text.toUpper(), parent);
    QFont font = LobbyTheme::uiFont(10, QFont::DemiBold);
    font.setLetterSpacing(QFont::AbsoluteSpacing, 0.9);
    label->setFont(font);
    label->setProperty("role", "muted");
    return label;
}

// The badge a window's band leads with: an icon on a tint of the accent, as
// the lobby's IconBadge, in the colors of the moment (it repaints with them).
class PlaybackBadge final : public QWidget
{
  public:
    PlaybackBadge(const QString& iconName, QWidget* parent) : QWidget(parent), m_iconName(iconName)
    {
        setFixedSize(42, 42);
    }

  protected:
    void paintEvent(QPaintEvent*) override
    {
        const LobbyTheme::Tokens& t = playbackTokens();
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Qt::NoPen);
        painter.setBrush(t.accentTint);
        painter.drawRoundedRect(QRectF(rect()), 10, 10);
        constexpr int side = 22;
        painter.drawPixmap(QPointF((width() - side) / 2.0, (height() - side) / 2.0),
                           LobbyTheme::icon(m_iconName, t.accentInk, side, devicePixelRatioF()));
    }

  private:
    QString m_iconName;
};

// A message box button's look from the application's sheet (AppTheme's
// "kind"). The box has polished its buttons already, so this re-polishes.
static void setMessageBoxButtonKind(QAbstractButton* button, const char* kind)
{
    if (button == nullptr)
    {
        return;
    }
    button->setProperty("kind", QString::fromLatin1(kind));
    button->style()->unpolish(button);
    button->style()->polish(button);
}

// The combo box's list as a plain list view, so the sheet's item rules apply.
static void configurePlaybackComboPopup(QComboBox* combo)
{
    if (combo == nullptr)
    {
        return;
    }

    auto* popupView = new QListView(combo);
    popupView->setUniformItemSizes(true);
    popupView->setEditTriggers(QAbstractItemView::NoEditTriggers);
    popupView->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    combo->setView(popupView);
}

static QString ensureMp4Extension(QString path)
{
    if (!path.endsWith(".mp4", Qt::CaseInsensitive))
    {
        path += ".mp4";
    }
    return path;
}

static QString pathFromFilesystem(const std::filesystem::path& path)
{
    return QString::fromStdString(path.string());
}

static std::filesystem::path managedFfmpegRootDirectory()
{
    return CoreGetUserDataDirectory() / "Tools" / "ffmpeg";
}

static QString managedFfmpegExecutablePath()
{
    return pathFromFilesystem(
        managedFfmpegRootDirectory() / kManagedFfmpegPackageName / "bin" / "ffmpeg.exe");
}

static bool isExecutableFile(const QString& path)
{
    const QFileInfo fileInfo(path);
    return fileInfo.exists() && fileInfo.isFile() && fileInfo.isExecutable();
}

static QString findPathFfmpeg()
{
    QString executable = QStandardPaths::findExecutable("ffmpeg");
    if (!executable.isEmpty())
    {
        return executable;
    }

#ifdef _WIN32
    executable = QStandardPaths::findExecutable("ffmpeg.exe");
    if (!executable.isEmpty())
    {
        return executable;
    }
#endif

    return {};
}

static bool validateFfmpegPath(const QString& path, QString* errorMessage = nullptr)
{
    std::string error;
    if (KailleraExport::CheckFfmpegExecutable(path.toStdString(), &error))
    {
        return true;
    }

    if (errorMessage != nullptr)
    {
        *errorMessage = QString::fromStdString(error);
    }
    return false;
}

static QString formatExportDuration(double totalSeconds)
{
    if (!(totalSeconds >= 0.0))
    {
        return "--:--";
    }

    const qint64 roundedSeconds = static_cast<qint64>(std::llround(totalSeconds));
    const qint64 hours = roundedSeconds / 3600;
    const qint64 minutes = (roundedSeconds / 60) % 60;
    const qint64 seconds = roundedSeconds % 60;

    if (hours > 0)
    {
        return QString("%1:%2:%3")
            .arg(hours)
            .arg(minutes, 2, 10, QChar('0'))
            .arg(seconds, 2, 10, QChar('0'));
    }

    return QString("%1:%2")
        .arg(minutes, 2, 10, QChar('0'))
        .arg(seconds, 2, 10, QChar('0'));
}

static QString summarizeExportLog(const QString& log)
{
    QString normalizedLog = log;
    normalizedLog.replace('\r', '\n');

    const QStringList lines = normalizedLog.split('\n', Qt::SkipEmptyParts);
    if (lines.isEmpty())
    {
        return {};
    }

    QStringList summaryLines;
    const qsizetype startIndex = std::max<qsizetype>(0, lines.size() - 12);
    for (qsizetype i = startIndex; i < lines.size(); ++i)
    {
        const QString line = lines.at(i).trimmed();
        if (!line.isEmpty())
        {
            summaryLines.append(line);
        }
    }

    return summaryLines.join('\n');
}

// The export's progress lines laid out as the lobby shows stats (Lag Stats):
// the first line as the heading, then each "Name: value" as a muted name
// beside its value. In the colors of the moment: it's rebuilt as it updates.
static QString exportSummaryHtml(const QString& summary)
{
    const LobbyTheme::Tokens& t = playbackTokens();
    QStringList lines = summary.split('\n');
    const QString heading = lines.isEmpty() ? QString() : lines.takeFirst();
    QString html = QStringLiteral("<div style=\"font-size:13px; font-weight:600; color:%1;\">%2</div>")
                       .arg(t.ink.name(), heading.toHtmlEscaped());
    html += QStringLiteral("<table cellspacing=\"0\" cellpadding=\"0\" style=\"margin-top:8px;\">");
    for (const QString& line : lines)
    {
        if (line.trimmed().isEmpty())
        {
            continue;
        }
        const int colon = line.indexOf(QStringLiteral(": "));
        const QString name = colon > 0 ? line.left(colon) : QString();
        const QString value = colon > 0 ? line.mid(colon + 2) : line;
        html += QStringLiteral("<tr><td style=\"color:%1; padding:0 16px 3px 0;\">%2</td>"
                               "<td style=\"color:%3; padding:0 0 3px 0;\">%4</td></tr>")
                    .arg(t.muted.name(), name.toHtmlEscaped(), t.ink.name(), value.toHtmlEscaped());
    }
    html += QStringLiteral("</table>");
    return html;
}

static bool isExportNoiseLine(const QString& line)
{
    return line.startsWith("[m64p] No version number") ||
           line == "[m64p] Input plugin does not contain VRU support.";
}

static QString normalizeStatusLine(QString line)
{
    line = line.trimmed();
    if (line.length() > 140)
    {
        line = line.left(137) + "...";
    }
    return line;
}

static constexpr double kExportCapturePhaseFraction = 0.95;
static constexpr double kExportFinalizingMaxFraction = 0.99;
static constexpr double kExportFinalizeEstimateRatio = 0.015;
static constexpr double kExportMinFinalizeSeconds = 1.5;
static constexpr double kExportMaxFinalizeSeconds = 5.0;

KailleraPlaybackDialog::KailleraPlaybackDialog(QWidget* parent)
    : QDialog(parent)
{
    setWindowIcon(QIcon(":Resource/Kaillera.svg"));
    setupUI();

    // Timer to detect playback ending naturally
    m_playbackTimer = new QTimer(this);
    connect(m_playbackTimer, &QTimer::timeout, this, &KailleraPlaybackDialog::onPlaybackTimer);
    m_playbackTimer->start(50);
}

KailleraPlaybackDialog::~KailleraPlaybackDialog()
{
    if (m_playbackTimer)
    {
        m_playbackTimer->stop();
    }

    if (m_exportProcess != nullptr)
    {
        m_exportProcess->disconnect(this);
        m_exportProcess->kill();
        m_exportProcess->waitForFinished(1000);
    }
}

void KailleraPlaybackDialog::setupUI()
{
    setWindowTitle(tr("Replays"));
    setMinimumSize(560, 460);
    // wider where there's a column of results
    resize(ReplayMatchScanner::isAvailable() ? 1060 : 860, 600);
    setObjectName("KailleraPlaybackDialog");
    applyPlaybackTheme();

    auto* mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(14, 14, 14, 14);
    mainLayout->setSpacing(12);

    // The recordings, on a card headed as the lobby's lists are (Open rooms):
    // a marker, the name in the display font, the count, the tools at the right
    auto* tablePane = new QFrame(this);
    tablePane->setObjectName("KailleraPaneGameList");
    auto* tablePaneLayout = new QVBoxLayout(tablePane);
    tablePaneLayout->setContentsMargins(1, 1, 1, 1);
    tablePaneLayout->setSpacing(0);

    auto* listHeader = new QWidget(tablePane);
    listHeader->setFixedHeight(kPlaybackPanelHeaderHeight);
    auto* listHead = new QHBoxLayout(listHeader);
    listHead->setContentsMargins(12, 0, 8, 0);
    listHead->setSpacing(6);
    listHead->addWidget(new SectionMarker(SectionMarker::Kind::Plain, listHeader));
    listHead->addWidget(UserInterface::Dialog::makeSectionLabel(tr("Replays"), listHeader));
    m_countLabel = new QLabel(listHeader);
    m_countLabel->setFont(LobbyTheme::uiFont(11, QFont::Bold));
    m_countLabel->setProperty("role", "muted");
    listHead->addWidget(m_countLabel);
    listHead->addStretch(1);
    m_playbackList = new PlaybackList(tablePane);
    listHead->addWidget(m_playbackList->makeSortBox(listHeader));
    auto* refreshButton = new IconButton(QStringLiteral(":/icons/white/svg/refresh-line.svg"), 26, listHeader);
    refreshButton->setFocusPolicy(Qt::StrongFocus);
    refreshButton->setToolTip(tr("Refresh"));
    refreshButton->setAccessibleName(tr("Refresh"));
    m_btnPBRefresh = refreshButton;
    listHead->addWidget(refreshButton);
    tablePaneLayout->addWidget(listHeader);
    tablePaneLayout->addWidget(makePlaybackRule(tablePane));

    connect(m_playbackList, &PlaybackList::playRequested, this, &KailleraPlaybackDialog::onPlaybackPlay);
    connect(m_playbackList, &QTreeWidget::itemSelectionChanged, this, &KailleraPlaybackDialog::onPlaybackSelectionChanged);
    // A user's new selection supersedes a pending refresh.
    connect(m_playbackList, &QTreeWidget::itemSelectionChanged, this, [this]() { m_refreshView.reset(); });
    connect(m_playbackList, &QTreeWidget::itemExpanded, this, [this]() { m_refreshView.reset(); });
    connect(m_playbackList, &QTreeWidget::itemCollapsed, this, [this]() { m_refreshView.reset(); });
    // a selected entry that's folded away hands the selection to its recording
    connect(m_playbackList, &QTreeWidget::itemCollapsed, this, [this](QTreeWidgetItem* recording) {
        QTreeWidgetItem* selected = selectedPlaybackItem(m_playbackList);
        if (selected != nullptr && selected->parent() == recording)
        {
            m_playbackList->setCurrentItem(recording);
        }
    });
    tablePaneLayout->addWidget(m_playbackList);
    mainLayout->addWidget(tablePane, 1);

    // What an empty list says, as the lobby's empty lists do: a heading in
    // the display font and a muted line under it, near the top
    m_emptyNote = new QWidget(m_playbackList->viewport());
    m_emptyNote->setAttribute(Qt::WA_TransparentForMouseEvents);
    auto* noteLayout = new QVBoxLayout(m_emptyNote);
    noteLayout->setContentsMargins(16, 28, 16, 16);
    noteLayout->setSpacing(5);
    auto* noteTitle = new QLabel(tr("No replays yet").toUpper(), m_emptyNote);
    noteTitle->setFont(LobbyTheme::pixelFont(11, 0.6));
    noteTitle->setAlignment(Qt::AlignCenter);
    noteTitle->setWordWrap(true);
    noteTitle->setProperty("role", "heading");
    noteLayout->addWidget(noteTitle);
    auto* noteBody = new QLabel(tr("Netplay matches you play with Record session on show up here."), m_emptyNote);
    noteBody->setFont(LobbyTheme::uiFont(12));
    noteBody->setAlignment(Qt::AlignCenter);
    noteBody->setWordWrap(true);
    noteBody->setProperty("role", "muted");
    noteLayout->addWidget(noteBody);
    auto* viewportLayout = new QVBoxLayout(m_playbackList->viewport());
    viewportLayout->setContentsMargins(0, 0, 0, 0);
    viewportLayout->addWidget(m_emptyNote);
    viewportLayout->addStretch(1);
    m_emptyNote->hide();

    // The recording the timeline is for (the one playing, else the one
    // selected) and its controls, on a card of their own as the lobby's room
    // has its session and its actions
    auto* playerCard = new QFrame(this);
    playerCard->setObjectName("PlaybackPlayerCard");
    auto* playerLayout = new QVBoxLayout(playerCard);
    playerLayout->setContentsMargins(14, 12, 14, 12);
    playerLayout->setSpacing(10);

    auto* nowRow = new QHBoxLayout();
    nowRow->setSpacing(10);
    m_gameBadge = new GameBadge(34, playerCard);
    nowRow->addWidget(m_gameBadge);
    auto* nowWords = new QVBoxLayout();
    nowWords->setSpacing(2);
    m_titleLabel = new ElidedLabel(LobbyTheme::Role::Ink, playerCard);
    m_titleLabel->setFont(LobbyTheme::uiFont(13, QFont::DemiBold));
    nowWords->addWidget(m_titleLabel);
    m_subtitleLabel = new ElidedLabel(LobbyTheme::Role::Muted, playerCard);
    m_subtitleLabel->setFont(LobbyTheme::uiFont(11));
    nowWords->addWidget(m_subtitleLabel);
    // the players and the game in full, when they're cut short
    auto* elidedToolTips = new ElidedToolTipFilter(this);
    m_titleLabel->installEventFilter(elidedToolTips);
    m_subtitleLabel->installEventFilter(elidedToolTips);
    nowRow->addLayout(nowWords, 1);
    // Where the playback is (time first, the frames it comes from after),
    // where a drag would jump, or the selected recording's length
    m_frameLabel = new QLabel("", playerCard);
    m_frameLabel->setObjectName("KailleraPaneMeta");
    m_frameLabel->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Preferred);
    m_frameLabel->setFont(LobbyTheme::uiFont(12));
    m_frameLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    nowRow->addWidget(m_frameLabel);
    playerLayout->addLayout(nowRow);

    // The selected or playing recording's timeline: click or drag to jump
    m_timeline = new PlaybackTimeline(playerCard);
    connect(m_timeline, &PlaybackTimeline::seekRequested, this,
            [this](int record) { seekTo(timelineBase() + record); });
    connect(m_timeline, &PlaybackTimeline::dragPreview, this, [this](int record) {
        m_frameLabel->setText(tr("Jump to %1").arg(PlaybackTimeText(record)));
    });
    playerLayout->addWidget(m_timeline);

    // Playback controls: the lobby's buttons, each with its icon
    auto* btnLayout = new QHBoxLayout();
    btnLayout->setSpacing(8);
    m_btnPlay = makePlaybackButton(tr("Play Entire Session"), LobbyButton::Kind::Primary, QStringLiteral("header-play"), playerCard);
    m_btnPause = makePlaybackButton(tr("Pause"), LobbyButton::Kind::Secondary, QStringLiteral("header-pause"), playerCard);
    m_btnBack = makePlaybackButton(tr("« 10s"), LobbyButton::Kind::Secondary, QString(), playerCard);
    m_btnForward = makePlaybackButton(tr("10s »"), LobbyButton::Kind::Secondary, QString(), playerCard);
    m_btnStepForward = makePlaybackButton(tr("Step"), LobbyButton::Kind::Secondary,
                                          QStringLiteral(":/icons/white/svg/arrow-bar-right-line.svg"), playerCard);
    m_btnStop = makePlaybackButton(tr("Stop"), LobbyButton::Kind::Secondary, QStringLiteral("stop-circle-line"), playerCard);
    m_btnAddBookmark = makePlaybackButton(tr("Add Bookmark"), LobbyButton::Kind::Secondary, QStringLiteral("add-line"),
                                          playerCard);
    // what deletes a file is drawn as the lobby draws Leave Room
    m_btnPBDelete = makePlaybackButton(tr("Delete"), LobbyButton::Kind::Danger,
                                       QStringLiteral(":/icons/white/svg/delete-bin-line.svg"), this);
    m_btnExport = makePlaybackButton(tr("Export MP4"), LobbyButton::Kind::Secondary,
                                     QStringLiteral(":/icons/white/svg/clapperboard-line.svg"), this);
    m_btnShowFile = makePlaybackButton(tr("Show File"), LobbyButton::Kind::Secondary,
                                      QStringLiteral(":/icons/white/svg/folder-open-line.svg"), this);
    connect(m_btnShowFile, &QPushButton::clicked, this, &KailleraPlaybackDialog::showSelectedFile);
    m_btnBack->setAccessibleName(tr("Jump back 10 seconds"));
    m_btnForward->setAccessibleName(tr("Jump forward 10 seconds"));
    m_btnStepForward->setToolTip(tr("Advance one frame"));

    m_speedLabel = makePlaybackCaption(tr("Speed"), kPlaybackFaceHeight + 3, 3, playerCard);
    m_speedCombo = new QComboBox(playerCard);
    for (int speed : kPlaybackSpeeds)
    {
        m_speedCombo->addItem(QString("%1%").arg(speed), speed);
    }
    m_speedCombo->setCurrentIndex(m_speedCombo->findData(m_speed));
    // (no tooltip: the Speed caption beside it says what it is)
    m_speedCombo->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    m_speedCombo->setCursor(Qt::PointingHandCursor);
    m_speedLabel->setBuddy(m_speedCombo);
    configurePlaybackComboPopup(m_speedCombo);
    connect(m_speedCombo, qOverload<int>(&QComboBox::currentIndexChanged), this,
            &KailleraPlaybackDialog::onPlaybackSpeedChanged);
    // as tall as the buttons' faces and level with them (their lip hangs below)
    m_speedCombo->setFixedHeight(kPlaybackFaceHeight);

    connect(m_btnPlay, &QPushButton::clicked, this, &KailleraPlaybackDialog::onPlaybackPlay);
    connect(m_btnPause, &QPushButton::clicked, this, &KailleraPlaybackDialog::onPlaybackPause);
    connect(m_btnStepForward, &QPushButton::clicked, this, &KailleraPlaybackDialog::onPlaybackStepForward);
    connect(m_btnBack, &QPushButton::clicked, this, &KailleraPlaybackDialog::onPlaybackBack);
    connect(m_btnForward, &QPushButton::clicked, this, &KailleraPlaybackDialog::onPlaybackForward);
    connect(m_btnAddBookmark, &QPushButton::clicked, this, &KailleraPlaybackDialog::onPlaybackAddBookmark);
    connect(m_btnStop, &QPushButton::clicked, this, &KailleraPlaybackDialog::onPlaybackStop);
    connect(m_btnPBDelete, &QPushButton::clicked, this, &KailleraPlaybackDialog::onPlaybackDelete);
    connect(m_btnPBRefresh, &QAbstractButton::clicked, this, &KailleraPlaybackDialog::onPlaybackRefresh);
    connect(m_btnExport, &QPushButton::clicked, this, &KailleraPlaybackDialog::onPlaybackExport);

    btnLayout->addWidget(m_btnPlay);
    btnLayout->addWidget(m_btnPause);
    btnLayout->addWidget(m_btnBack);
    btnLayout->addWidget(m_btnForward);
    btnLayout->addWidget(m_btnStepForward);
    btnLayout->addWidget(m_btnStop);
    btnLayout->addStretch();
    btnLayout->addWidget(m_speedLabel);
    btnLayout->addWidget(m_speedCombo, 0, Qt::AlignTop);
    btnLayout->addWidget(m_btnAddBookmark);
    playerLayout->addLayout(btnLayout);

    // The recording's bookmarks (ranked replays mark each game): one button
    // each, scrolling sideways when there are many
    m_bookmarkRow = new QWidget();
    m_bookmarkLayout = new QHBoxLayout(m_bookmarkRow);
    m_bookmarkLayout->setContentsMargins(0, 0, 0, 0);
    m_bookmarkLayout->setSpacing(6);
    m_bookmarkScroll = new QScrollArea(playerCard);
    m_bookmarkScroll->setWidget(m_bookmarkRow);
    m_bookmarkScroll->setWidgetResizable(true);
    m_bookmarkScroll->setFrameShape(QFrame::NoFrame);
    m_bookmarkScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    m_bookmarkScroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_bookmarkScroll->viewport()->setAutoFillBackground(false);
    m_bookmarkRow->setAutoFillBackground(false);
    m_bookmarkScroll->hide();
    playerLayout->addWidget(m_bookmarkScroll);
    mainLayout->addWidget(playerCard);

    m_replayExports = new ReplayBuildQueue(this);
    // a match recorded live isn't exported again, and new ones show up
    m_replayExports->setRecordedStarts([this](const QString& krecPath) { return matchStarts(krecPath); });
    connect(m_replayExports, &ReplayBuildQueue::exported, this, &KailleraPlaybackDialog::startMatchScan);
    connect(m_playbackList, &PlaybackList::buildRequested, this, &KailleraPlaybackDialog::buildReplays);
    connect(m_replayExports, &ReplayBuildQueue::changed, this, [this](const QString& path) {
        if (auto* session = itemForRecording(path))
        {
            updateBuildAction(session);
            updateListState();
            if (session == recordingRow(selectedPlaybackItem(m_playbackList)))
                updateNowShowing();
        }
    });

    // What's done with the selected recording at the left, the window's own
    // at the right
    auto* bottomLayout = new QHBoxLayout();
    bottomLayout->setSpacing(8);
    bottomLayout->addWidget(m_btnPBDelete);
    bottomLayout->addWidget(m_btnExport);
    bottomLayout->addStretch();
    bottomLayout->addWidget(m_btnShowFile);
    auto* btnClose = makePlaybackButton(tr("Close"), LobbyButton::Kind::Secondary, QString(), this);
    connect(btnClose, &QPushButton::clicked, this, &QDialog::reject);
    bottomLayout->addWidget(btnClose);
    mainLayout->addLayout(bottomLayout);

    // Populate on creation
    populatePlaybackList();
    updatePlaybackControls();
    refreshBookmarks();
}

QTreeWidgetItem* KailleraPlaybackDialog::itemForRecording(const QString& krecPath) const
{
    if (m_playbackList == nullptr || krecPath.isEmpty())
    {
        return nullptr;
    }
    const QString fileName = QFileInfo(krecPath).fileName();
    for (int row = 0; row < m_playbackList->topLevelItemCount(); row++)
    {
        QTreeWidgetItem* item = m_playbackList->topLevelItem(row);
        if (item->text(ColumnFile) == fileName)
        {
            return item;
        }
    }
    return nullptr;
}

QTreeWidgetItem* KailleraPlaybackDialog::itemForMatch(const QString& path) const
{
    for (int row = 0; m_playbackList != nullptr && row < m_playbackList->topLevelItemCount(); row++)
    {
        QTreeWidgetItem* session = m_playbackList->topLevelItem(row);
        for (int i = 0; i < session->childCount(); i++)
        {
            if (session->child(i)->data(0, kPathRole).toString() == path)
            {
                return session->child(i);
            }
        }
    }
    return nullptr;
}

bool KailleraPlaybackDialog::playingMatchFile() const
{
    return m_matchSource && m_activeRecordingPath == m_matchSource->path &&
           (m_playbackWasActive || n02::isPlaybackActive() || m_restartSeekTarget >= 0);
}

bool KailleraPlaybackDialog::isMatchStarting() const
{
    return playingMatchFile() && (m_restartSeekTarget >= 0 || CoreIsMatchStarting());
}

bool KailleraPlaybackDialog::isGameOpen() const
{
    const auto* main = qobject_cast<const UserInterface::MainWindow*>(parentWidget());
    return emulationAlive() || (main != nullptr && main->IsGameOpen());
}

int KailleraPlaybackDialog::timelineBase() const
{
    return playingMatchFile() ? m_matchSource->first : 0;
}

QString KailleraPlaybackDialog::selectedMatchFile() const
{
    const QTreeWidgetItem* item = selectedPlaybackItem(m_playbackList);
    if (item == nullptr || item->data(ColumnDate, kEntryRole).toInt() <= 0 ||
        item->data(0, kUnreadableRole).toBool() || !item->data(0, kPlayProblemRole).toString().isEmpty() ||
        item->data(0, kPlaySourceRole).toInt() != int(ReplayMatches::PlaySource::ReplayFile))
    {
        return {};
    }
    return item->data(0, kPathRole).toString();
}

// The match being played, or with nothing playing the one selected.
const QTreeWidgetItem* KailleraPlaybackDialog::shownMatch() const
{
    if (m_playbackList == nullptr)
    {
        return nullptr;
    }
    const bool playing = m_playbackWasActive || n02::isPlaybackActive() || m_restartSeekTarget >= 0;
    if (!playing)
    {
        const QTreeWidgetItem* item = selectedPlaybackItem(m_playbackList);
        return item != nullptr && item->data(ColumnDate, kEntryRole).toInt() > 0 ? item : nullptr;
    }

    if (playingMatchFile())
    {
        return itemForMatch(m_activeRecordingPath);
    }
    const QTreeWidgetItem* recording = itemForRecording(m_activeRecordingPath);
    if (recording == nullptr)
    {
        return nullptr;
    }
    // where playback is, or is jumping to; a match picked to play stays
    // named through the moments after its end
    int record = m_restartSeekTarget >= 0 ? m_restartSeekTarget
        : m_seekTarget >= 0 ? m_seekTarget
        : n02::isPlaybackActive() ? n02::playbackGetCurrentFrame() : 0;
    if (m_matchStop >= 0)
    {
        record = m_matchStart;
    }
    for (int i = 0; i < recording->childCount(); i++)
    {
        const QTreeWidgetItem* item = recording->child(i);
        const int start = item->data(ColumnDate, kStartRole).toInt();
        if (item->data(ColumnDate, kEntryRole).toInt() > 0 && item->data(ColumnDate, kStartRole).isValid() &&
            record >= start &&
            record < start + item->data(ColumnDate, kLengthRole).toInt())
        {
            return item;
        }
    }
    return nullptr;
}

QString KailleraPlaybackDialog::matchKey(const QTreeWidgetItem* match)
{
    return match != nullptr ? match->text(ColumnDate) + match->text(ColumnFile) : QString();
}

void KailleraPlaybackDialog::updateNowShowing()
{
    if (m_titleLabel == nullptr)
    {
        return;
    }

    const QString path = timelineRecordingPath();
    auto* entry = selectedPlaybackItem(m_playbackList);
    const auto* session = recordingRow(entry);
    const bool unreadable = path.isEmpty() && entry && entry->data(0, kUnreadableRole).toBool();
    // a session with no recording, or one of its matches that can't be played
    const bool loose = unreadable || (path.isEmpty() && session && session->data(0, kLooseRole).toBool());
    m_timeline->setVisible(!loose);
    m_speedLabel->setVisible(!loose);
    m_speedCombo->setVisible(!loose);
    if (loose)
    {
        m_gameBadge->hide();
        m_titleLabel->setLead(QString());
        m_titleLabel->setRole(LobbyTheme::Role::Ink);
        m_subtitleLabel->setRole(LobbyTheme::Role::Muted);
        const QString reason = entry->data(0, kReasonRole).toString();
        if (unreadable)
        {
            m_titleLabel->setText(entry->text(ColumnFile));
            m_subtitleLabel->setText(reason);
        }
        else if (entry->parent())
        {
            m_titleLabel->setText(tr("%1 · %2").arg(entry->text(ColumnDate), entry->text(ColumnPlayers)));
            m_subtitleLabel->setText(reason);
        }
        else
        {
            m_titleLabel->setText(session->text(ColumnPlayers));
            m_subtitleLabel->setText(reason.isEmpty() ? tr("No whole recording. Expand this session to view its match files.") : reason);
        }
        m_frameLabel->setText(entry->text(ColumnDuration));
        m_shownMatchKey = matchKey(shownMatch());
        return;
    }
    if (path.isEmpty())
    {
        m_gameBadge->hide();
        m_titleLabel->setLead(QString());
        m_titleLabel->setText(tr("No replay selected"));
        m_titleLabel->setRole(LobbyTheme::Role::Muted);
        m_subtitleLabel->setText(m_playbackList != nullptr && m_playbackList->topLevelItemCount() > 0
                                     ? tr("Select a session to play it in full, or expand it to choose a match.")
                                     : QString());
        m_subtitleLabel->setRole(LobbyTheme::Role::Faint);
        return;
    }

    // the players, and the game under them; a recording that's left the list
    // (deleted while it plays) by its file's name
    const QTreeWidgetItem* item = itemForRecording(path);
    if (item == nullptr && isMatchFile(path))
    {
        item = recordingRow(itemForMatch(path));
    }
    const QString players = item != nullptr ? item->text(ColumnPlayers) : QString();
    const QString game = item != nullptr ? item->text(ColumnGame) : QString();
    m_gameBadge->setVisible(!game.isEmpty());
    m_gameBadge->setGame(game);
    m_titleLabel->setLead(QString());
    m_titleLabel->setText(players.isEmpty() || players == QLatin1String("?") ? QFileInfo(path).completeBaseName() : players);
    m_titleLabel->setRole(LobbyTheme::Role::Ink);
    // the match picked or playing, ahead of the game
    const QTreeWidgetItem* match = shownMatch();
    m_subtitleLabel->setText(match != nullptr ? tr("%1 \u00b7 %2 \u00b7 %3")
                                                    .arg(match->text(ColumnDate), match->text(ColumnPlayers), game)
                                              : tr("Whole recording · %1").arg(game));
    if (!m_playbackWasActive && !n02::isPlaybackActive() && m_restartSeekTarget < 0 && !m_timeline->isDragging())
    {
        const auto* selection = match ? match : item;
        m_frameLabel->setText(selection ? selection->text(ColumnDuration) : QString());
    }
    if (match && !match->data(0, kReasonRole).toString().isEmpty())
        m_subtitleLabel->setText(match->data(0, kReasonRole).toString());
    if (!match && item && !item->data(0, kBuildReasonRole).toString().isEmpty())
        m_subtitleLabel->setText(item->data(0, kBuildReasonRole).toString());
    if (!m_playbackNote.isEmpty() && (m_playbackWasActive || m_restartSeekTarget >= 0))
        m_subtitleLabel->setText(m_playbackNote);
    m_shownMatchKey = matchKey(match);
    m_subtitleLabel->setRole(LobbyTheme::Role::Muted);
}

void KailleraPlaybackDialog::updateListState()
{
    if (m_playbackList == nullptr)
    {
        return;
    }

    const int rows = m_playbackList->topLevelItemCount();
    if (m_countLabel != nullptr)
    {
        m_countLabel->setText(QString::number(rows));
    }
    if (m_emptyNote != nullptr)
    {
        m_emptyNote->setVisible(rows == 0);
    }

    auto* entry = selectedPlaybackItem(m_playbackList);
    const auto* session = recordingRow(entry);
    const bool loose = session && session->data(0, kLooseRole).toBool();
    const bool match = entry && (entry->parent() || (loose && !entry->childCount()));
    const bool hasFile = entry && (!loose || match);
    m_btnShowFile->setText(hasFile ? tr("Show File") : tr("Open Folder"));
    m_btnShowFile->setToolTip(hasFile ? plainToolTip(entry->data(0, kPathRole).toString()) : QString());
    m_btnPlay->setText(match ? tr("Play Match") : tr("Play Entire Session"));
    const bool recorded = entry && !loose && !entry->data(0, kUnreadableRole).toBool();
    const bool readable = entry && !entry->data(0, kUnreadableRole).toBool();
    const QString problem = readable ? entry->data(0, kPlayProblemRole).toString() : QString();
    // a match is exported from the recording, so it needs its position there
    const bool unplaced = recorded && entry->parent() && !entry->data(0, kStartRole).isValid();
    // a match may play from its own file, without a recording
    const bool playable = readable && (recorded || (loose && entry->parent()));
    m_btnPlay->setEnabled(playable && problem.isEmpty());
    m_btnPlay->setToolTip(loose && !playable ? tr("This version requires a session recording (.krec) for playback.")
        : !problem.isEmpty() || !entry ? problem : entry->data(0, kPlayTipRole).toString());
    m_btnExport->setEnabled(recorded && !unplaced && !m_exportProcess);
    m_btnExport->setToolTip(unplaced ? tr("This match couldn't be found in the recording.") : QString());

    const QString path = session ? session->data(0, kPathRole).toString() : QString();
    const auto state = m_replayExports->status(path).state;
    const auto* playedMatch = playingMatchFile() ? itemForMatch(m_activeRecordingPath) : nullptr;
    const bool busy = (!path.isEmpty() && path == m_activeRecordingPath) || m_exportProcess ||
        (playedMatch && playedMatch->parent() == session) ||
        state == ReplayBuildQueue::Waiting || state == ReplayBuildQueue::Building;
    m_btnPBDelete->setText(match ? tr("Delete Match…") : tr("Delete Session…"));
    m_btnPBDelete->setEnabled(entry && !busy && !m_scanPending);
    m_btnPBDelete->setToolTip(busy ? tr("Wait for playback, building or export to finish.")
        : m_scanPending ? tr("Wait while RMG-K finds this session’s matches.") : QString());
}

void KailleraPlaybackDialog::applyPlaybackTheme()
{
    // the painted parts (buttons, rows, timeline) read the tokens as they
    // paint; the sheet is rebuilt when the application turns light or dark,
    // or the color scheme changes
    const int key = LobbyTheme::styleKey(LobbyTheme::appIsDark());
    if (key == m_styledDark)
    {
        return;
    }
    m_styledDark = key;
    setStyleSheet(buildPlaybackStyleSheet());
    update();
}

void KailleraPlaybackDialog::changeEvent(QEvent* event)
{
    QDialog::changeEvent(event);
    if (event->type() == QEvent::PaletteChange || event->type() == QEvent::ApplicationPaletteChange)
    {
        applyPlaybackTheme();
    }
}

void KailleraPlaybackDialog::onPlaybackTimer()
{
    // Drive the KSSDFA state machine so that KSSDFA_START_GAME (set by
    // player_play) transitions to state 1->2 and fires gameCallback,
    // which ultimately starts emulation.
    n02::processStateMachineStep();

    takeMatchResults();

    // while a match waits for the last game to close, an error is that game's
    const std::string matchError = CoreTakeMatchPlaybackError();
    if (!matchError.empty() && playingMatchFile() && m_restartSeekTarget < 0)
    {
        matchFailed(QString::fromStdString(matchError));
        return;
    }

    // A jump back replays from the start once the old session is gone.
    const bool waiting = m_restartSeekTarget >= 0 && !m_playbackWasActive && !n02::isPlaybackActive();
    if (waiting && emulationAlive())
    {
        // again, for a game that was still starting when it was told to
        CoreStopEmulation();
    }
    else if (waiting && !isGameOpen())
    {
        const int target = m_restartSeekTarget;
        m_restartSeekTarget = -1;
        startPlayback(m_activeRecordingPath);
        if (m_playbackWasActive)
        {
            m_seekTarget = std::min(target, std::max(0, m_playbackTotal - 1));
        }
        else
        {
            m_seekPause = false;
            m_activeRecordingPath.clear();
            refreshBookmarks();
        }
    }

    const bool running = n02::isPlaybackActive() && emulationAlive();
    // a match's file gets to the match first; jumps and pauses wait for that
    const bool starting = isMatchStarting();

    // the speed picked here, on each emulation (the core puts its own back
    // when a playback stops); later changes from the main window are kept
    if (running && !starting && !m_speedApplied)
    {
        m_speedApplied = true;
        if (CoreGetSpeedFactor() != m_speed)
        {
            CoreSetSpeedFactor(m_speed);
        }
    }
    else if (running && !starting && CoreGetSpeedFactor() != m_speed)
    {
        m_speed = CoreGetSpeedFactor();
        syncSpeedCombo();
    }

    // Seeking: the core fast-forwards to the target record and stops there; a
    // seek it no longer runs either arrived or can't start
    if (m_seekTarget >= 0 && running && !starting && !CoreIsPlaybackSeeking() &&
        !CoreStartPlaybackSeek(m_seekTarget, m_seekPause))
    {
        if (m_seekPause && !CoreIsEmulationPaused())
        {
            CorePauseEmulation(); // a jump to where playback already was
        }
        m_seekTarget = -1;
        m_seekPause = false;
    }

    // a match being played ends a little after its last record
    if (m_matchStop >= 0 && running && m_seekTarget < 0 && n02::playbackGetCurrentFrame() >= m_matchStop)
    {
        onPlaybackStop();
        return;
    }

    // pauses from the main window (menu, hotkey) show here too
    if (running && !m_stepping && CoreIsEmulationPaused() != m_isPaused)
    {
        m_isPaused = !m_isPaused;
        updatePlaybackControls();
    }

    if (n02::isPlaybackActive())
    {
        m_playbackTotal = n02::playbackGetTotalFrames();
    }

    // Update frame counter display
    const int base = timelineBase();
    if (m_frameLabel && m_timeline != nullptr && m_timeline->isDragging())
    {
        // showing where the drag would jump
    }
    else if (starting && m_frameLabel)
    {
        m_frameLabel->setText(tr("Starting the match..."));
    }
    else if (n02::isPlaybackActive() && m_frameLabel)
    {
        // a match file's times count from where it's shown from
        const int cur = std::max(0, n02::playbackGetCurrentFrame() - base);
        const int total = playingMatchFile() ? m_matchSource->end - base : n02::playbackGetTotalFrames();
        // time first, the frames it comes from in parentheses
        QString text = tr("%1 / %2  (frame %3 / %4)").arg(PlaybackTimeText(cur), PlaybackTimeText(total))
            .arg(QLocale().toString(cur), QLocale().toString(total));
        if (m_seekTarget >= 0)
        {
            const int span = m_seekTarget - m_seekFrom;
            text += tr("  —  jumping (%1%)").arg(
                span > 0 ? std::clamp((cur + base - m_seekFrom) * 100 / span, 0, 100) : 100);
        }
        m_frameLabel->setText(text);
    }
    else if (m_frameLabel && m_restartSeekTarget >= 0)
    {
        m_frameLabel->setText(tr("Jumping to %1...").arg(PlaybackTimeText(m_restartSeekTarget - base)));
    }
    else if (m_frameLabel)
    {
        const auto* selected = selectedPlaybackItem(m_playbackList);
        m_frameLabel->setText(selected ? selected->text(ColumnDuration) : QString());
    }
    updateTimeline();

    if (m_exportProcess != nullptr && m_exportProgressDialog != nullptr)
    {
        updateExportProgressDialog();
    }

    // Detect playback ending naturally (recording ran out).
    if (m_playbackWasActive && !n02::isPlaybackActive())
    {
        finishSeek();
        m_seekPause = false;
        m_playbackWasActive = false;
        m_isPaused = false;
        m_matchStop = -1;
        m_activeRecordingPath.clear();
        m_playbackNote.clear();
        CoreStageMatchPlayback(std::nullopt);
        CoreMarkKailleraGameInactive();
        CoreStopEmulation();
        updatePlaybackControls();
        refreshBookmarks();
    }
}

void KailleraPlaybackDialog::updatePlaybackControls()
{
    updateListState();
    // a jump back keeps the controls while the playback restarts
    const bool playbackSessionOpen = m_playbackWasActive || n02::isPlaybackActive() || m_restartSeekTarget >= 0;

    if (m_btnPlay != nullptr)
    {
        m_btnPlay->setVisible(!playbackSessionOpen);
    }

    if (m_btnPause != nullptr)
    {
        m_btnPause->setVisible(playbackSessionOpen);
        // including a pause asked for while the match was starting
        const bool paused = m_isPaused || (m_seekPause && isMatchStarting());
        m_btnPause->setText(paused ? tr("Play") : tr("Pause"));
        if (auto* lobbyButton = qobject_cast<LobbyButton*>(m_btnPause))
        {
            lobbyButton->setIconName(paused ? QStringLiteral("header-play") : QStringLiteral("header-pause"));
            // paused, going on is the thing to do: Play's own look
            lobbyButton->setKind(paused ? LobbyButton::Kind::Primary : LobbyButton::Kind::Secondary);
        }
    }

    for (QPushButton* button : {m_btnStepForward, m_btnBack, m_btnForward, m_btnStop})
    {
        if (button != nullptr)
        {
            button->setVisible(playbackSessionOpen);
        }
    }
    // bookmarks are a recording's
    if (m_btnAddBookmark != nullptr)
    {
        m_btnAddBookmark->setVisible(playbackSessionOpen && !playingMatchFile());
    }
}

void KailleraPlaybackDialog::populatePlaybackList()
{
    if (!m_playbackList) return;

    QSignalBlocker block(m_playbackList);
    m_matchScanner.cancel();
    m_matchStarts.clear();
    m_buildRoms.clear();
    m_recordableNames.clear();
    m_matchRoms.clear();
    m_playbackList->setSortingEnabled(false);
    m_playbackList->clear();

    const QString recordsPath = getKailleraRecordsDirectory();
    QDir recordsDir(recordsPath);
    if (!recordsDir.exists())
    {
        QDir().mkpath(recordsPath);
    }

    QStringList filters;
    filters << "*.krec";
    QFileInfoList files = recordsDir.entryInfoList(filters, QDir::Files, QDir::Name | QDir::Reversed);

    for (const QFileInfo& fi : files)
    {
        // a wide path: player names in file names can be in any script
        std::ifstream file(std::filesystem::path(fi.absoluteFilePath().toStdU32String()), std::ios::binary | std::ios::ate);
        if (!file.is_open()) continue;

        std::streamsize len = file.tellg();
        if (len < 272)
        {
            file.close();
            continue;
        }

        file.seekg(0, std::ios::beg);
        char* filebuf = (char*)malloc((size_t)len + 1);
        if (!filebuf) { file.close(); continue; }
        if (!file.read(filebuf, len) ||
            ReplayMatches::IsProject64kRecording(reinterpret_cast<const std::uint8_t*>(filebuf), size_t(len)))
        {
            free(filebuf);
            continue;
        }
        file.close();

        char VER[5];
        memcpy(VER, filebuf, 4);
        VER[4] = 0;
        bool isKRC1 = (strcmp(VER, "KRC1") == 0);
        if (strcmp(VER, "KRC0") != 0 && !isKRC1)
        {
            free(filebuf);
            continue;
        }

        size_t headerSize = isKRC1 ? 400 : 272;
        if ((size_t)len < headerSize)
        {
            free(filebuf);
            continue;
        }

        // Parse game name (offset 132, 128 bytes)
        char gameName[129];
        memcpy(gameName, filebuf + 132, 128);
        gameName[128] = 0;

        // Parse timestamp, player number, numplayers (offset 260)
        int32_t timestamp = 0;
        memcpy(&timestamp, filebuf + 260, 4);
        int32_t recPlayerNo = 0;
        memcpy(&recPlayerNo, filebuf + 264, 4);
        int32_t recNumPlayers = 0;
        memcpy(&recNumPlayers, filebuf + 268, 4);

        // Older recordings put the local date in the file name.
        QDateTime recorded;
        if (!isKRC1)
        {
            recorded = QDateTime::fromString(QStringLiteral("20") + fi.fileName().left(12),
                                             QStringLiteral("yyyyMMddHHmmss"));
        }
        if (!recorded.isValid())
            recorded = QDateTime::fromSecsSinceEpoch(timestamp);
        const QString dateStr = dateText(recorded);

        // Column 1: Players
        QString playersStr;
        {
            if (isKRC1)
            {
                QStringList names;
                for (int p = 0; p < recNumPlayers && p < 4; p++)
                {
                    char name[33];
                    memcpy(name, filebuf + 272 + p * 32, 32);
                    name[32] = 0;
                    if (name[0] != 0)
                        names.append(QString::fromUtf8(name));
                }
                playersStr = names.isEmpty() ? "?" : names.join(", ");
            }
            else
            {
                // KRC0: try to parse player names from filename
                QByteArray fn = fi.fileName().toUtf8();
                int nameStart = 0;
                if (fn.size() > 13)
                {
                    bool allDigits = true;
                    for (int d = 0; d < 12; d++)
                    {
                        if (!isdigit((unsigned char)fn[d])) { allDigits = false; break; }
                    }
                    if (allDigits && fn[12] == '-') nameStart = 13;
                }
                if (nameStart > 0)
                {
                    int extIdx = fn.indexOf(".krec");
                    if (extIdx < 0) extIdx = fn.size();
                    // Find last dash before extension — that separates players from game
                    int lastDash = -1;
                    for (int s = nameStart; s < extIdx; s++)
                    {
                        if (fn[s] == '-') lastDash = s;
                    }
                    if (lastDash > nameStart)
                    {
                        QByteArray playerPart = fn.mid(nameStart, lastDash - nameStart);
                        playersStr = QString::fromUtf8(playerPart).replace('-', ", ");
                    }
                    else
                    {
                        playersStr = "?";
                    }
                }
                else
                {
                    playersStr = "?";
                }
            }
        }

        // Column 3: Duration — count 0x12 records
        int frames = 0;
        QStringList gameLabels;
        {
            char* scan = filebuf + headerSize;
            char* scanEnd = filebuf + len;
            while (scan + 1 < scanEnd)
            {
                unsigned char type = (unsigned char)*scan++;
                if (type == 0x12)
                {
                    if (scan + 2 > scanEnd) break;
                    unsigned short rlen;
                    memcpy(&rlen, scan, sizeof(rlen));
                    scan += 2;
                    if (rlen > 0)
                    {
                        if (scan + rlen > scanEnd) break;
                        scan += rlen;
                    }
                    frames++;
                }
                else if (type == 0x14)
                {
                    while (scan < scanEnd && *scan != 0) scan++;
                    if (scan < scanEnd) scan++;
                    scan += 4;
                }
                else if (type == 0x08)
                {
                    while (scan < scanEnd && *scan != 0) scan++;
                    if (scan < scanEnd) scan++;
                    while (scan < scanEnd && *scan != 0) scan++;
                    if (scan < scanEnd) scan++;
                }
                else if (type == n02::KREC_CONTROLLERS_RECORD)
                {
                    // The match's controllers, after the records below.
                    if (scan + 4 > scanEnd) break;
                    uint32_t slen;
                    memcpy(&slen, scan, sizeof(slen));
                    scan += 4;
                    if ((size_t)(scanEnd - scan) < slen) break;
                    scan += slen;
                }
                else if (type == n02::KREC_SAVE_DATA_RECORD || type == n02::KREC_GAME_OPTIONS_RECORD ||
                         type == n02::KREC_ROM_SETTINGS_RECORD || type == n02::KREC_GAME_FIXES_RECORD ||
                         type == n02::KREC_CHEATS_RECORD || type == n02::KREC_JOIN_STATE_RECORD)
                {
                    // The match's starting save, game options, host's ROM
                    // settings, game fixes and host's cheats, right after
                    // the header, and a late joiner's state.
                    if (scan + 4 > scanEnd) break;
                    uint32_t slen;
                    memcpy(&slen, scan, sizeof(slen));
                    scan += 4;
                    if ((size_t)(scanEnd - scan) < slen) break;
                    CoreNetplayGameOptions gameOptions;
                    if (type == n02::KREC_GAME_OPTIONS_RECORD &&
                        CoreDeserializeNetplayGameOptions(std::string(scan, slen), gameOptions))
                    {
                        for (const CoreNetplayGameOption& option : gameOptions.Options)
                            gameLabels << GameSettingsCatalog::markedName(QString::fromStdString(option.Id),
                                                                  QString::fromStdString(option.Label));
                    }
                    std::vector<CoreCheat> cheats;
                    if (type == n02::KREC_CHEATS_RECORD &&
                        CoreDeserializeReplayCheats(std::string(scan, slen), cheats))
                    {
                        // a few names, cut short: a host can turn on any number of them
                        constexpr size_t maxNames = 3;
                        constexpr int maxNameLength = 40;
                        for (size_t i = 0; i < std::min(cheats.size(), maxNames); i++)
                        {
                            QString name = QString::fromStdString(cheats[i].Name).split('\\').last();
                            if (name.size() > maxNameLength)
                                name = name.left(maxNameLength - 1) + QChar(0x2026);
                            gameLabels << name;
                        }
                        if (cheats.size() > maxNames)
                            gameLabels << tr("+%1 more").arg(cheats.size() - maxNames);
                    }
                    scan += slen;
                }
                else
                {
                    break;
                }
            }
        }
        // Add row
        auto* item = new PlaybackItem();
        item->setText(ColumnDate, dateStr);
        item->setData(ColumnDate, Qt::UserRole, recorded.toSecsSinceEpoch());
        item->setText(ColumnPlayers, playersStr);
        // A match played with game options or cheats names them: "Smash Remix 2.0.1 (Vanilla CSS)".
        QString gameStr = QString::fromUtf8(gameName);
        if (!gameLabels.isEmpty())
            gameStr = QStringLiteral("%1 (%2)").arg(gameStr, gameLabels.join(QStringLiteral(", ")));
        item->setText(ColumnGame, gameStr);
        item->setData(0, kRomNameRole, QString::fromUtf8(gameName));
        item->setText(ColumnDuration, PlaybackTimeText(frames));
        item->setData(ColumnDuration, Qt::UserRole, frames);
        item->setText(ColumnSize, playbackSizeText(static_cast<qint64>(len)));
        item->setText(ColumnFile, fi.fileName());
        item->setData(0, kPathRole, fi.absoluteFilePath());
        item->setData(ColumnDate, kTimestampRole, timestamp);
        item->setData(0, kScanningRole, ReplayMatchScanner::isAvailable());
        updateBuildAction(item);
        m_playbackList->addTopLevelItem(item);

        free(filebuf);
    }

    m_playbackList->setSortingEnabled(true);
    if (m_refreshView)
    {
        auto view = *m_refreshView;
        if (ReplayMatchScanner::isAvailable())
            view.selected.clear();
        m_playbackList->restoreView(view);
    }
    else if (m_playbackList->topLevelItemCount())
        m_playbackList->setCurrentItem(m_playbackList->topLevelItem(0));
    block.unblock();
    startMatchScan();
    onPlaybackSelectionChanged();
    if (!m_scanPending)
        m_refreshView.reset();
}

void KailleraPlaybackDialog::startMatchScan()
{
    if (!ReplayMatchScanner::isAvailable() || m_playbackList == nullptr)
    {
        return;
    }

    m_scanPending = true;
    updateListState();

    // in the order listed: the ones in view first
    const QDir recordsDir(getKailleraRecordsDirectory());
    QVector<ReplayMatchScanner::Recording> recordings;
    for (int row = 0; row < m_playbackList->topLevelItemCount(); row++)
    {
        auto* item = m_playbackList->topLevelItem(row);
        if (item->data(0, kLooseRole).toBool())
            continue;
        item->setData(0, kScanningRole, true);
        updateBuildAction(item);
        const QString game = item->data(0, kRomNameRole).toString();
        resolveRom(game);
        // a name only where the ROM was read, empty when it isn't recordable
        const QString name = m_recordableNames.value(game);
        recordings.append({recordsDir.absoluteFilePath(item->text(ColumnFile)),
                           item->data(ColumnDate, kTimestampRole).toLongLong(),
                           item->data(ColumnDuration, Qt::UserRole).toLongLong(),
                           name, name.isEmpty() && m_recordableNames.contains(game)});
    }
    m_matchScanner.start(recordings,
                         QDir(QString::fromStdU16String(CoreGetDefaultReplayDirectory().u16string())).absolutePath(),
                         QDir(QString::fromStdU16String(CoreGetUserCacheDirectory().u16string()))
                             .absoluteFilePath(QStringLiteral("replay-matches.json")));
}

void KailleraPlaybackDialog::takeMatchResults()
{
    if (!m_scanPending)
        return;
    // Check completion before draining results so the final batch is
    // consumed even when the worker finishes during this timer tick.
    const bool finished = !m_matchScanner.isRunning();
    const auto results = m_matchScanner.takeResults();
    std::vector<ReplayMatchScanner::LooseSession> loose;
    if (finished)
        loose = m_matchScanner.takeLooseSessions();
    if (results.empty() && !finished)
    {
        return;
    }

    QSignalBlocker block(m_playbackList);
    auto view = m_refreshView ? *m_refreshView : m_playbackList->saveView();
    if (m_refreshView && !finished)
        view.selected.clear();
    m_playbackList->setSortingEnabled(false);
    QHash<QString, QTreeWidgetItem*> rows;
    for (int row = m_playbackList->topLevelItemCount() - 1; row >= 0; --row)
    {
        auto* item = m_playbackList->topLevelItem(row);
        if (item->data(0, kLooseRole).toBool())
        {
            if (finished)
                delete m_playbackList->takeTopLevelItem(row);
            continue;
        }
        rows.insert(item->text(ColumnFile), item);
    }
    for (const ReplayMatchScanner::Result& result : results)
    {
        const auto row = rows.constFind(QFileInfo(result.path).fileName());
        if (row == rows.constEnd())
        {
            continue;
        }
        QList<qint64> starts;
        for (const ReplayMatches::Match& match : result.matches)
        {
            if (match.located)
                starts.append(match.start);
        }
        m_matchStarts.insert(result.path, starts);
        (*row)->setData(0, kScanningRole, false);
        setMatches(*row, result.matches);
        updateBuildAction(*row);
    }
    QHash<QString, PlaybackItem*> looseRows;
    for (const auto& session : loose)
    {
        if (session.matches.empty())
            continue;
        auto* item = new PlaybackItem();
        item->setData(0, kLooseRole, true);
        item->setData(0, kPathRole, session.folder);
        item->setData(0, Qt::UserRole, session.timestamp);
        item->setText(ColumnDate, dateText(QDateTime::fromSecsSinceEpoch(session.timestamp)));
        item->setText(ColumnPlayers, QStringLiteral("?"));
        item->setText(ColumnGame, session.game);
        setMatches(item, session.matches);
        looseRows.insert(session.folder, item);
        item->updateDescription();
        m_playbackList->addTopLevelItem(item);
    }
    if (finished)
    {
        // Refresh unreadable entries even when the playable matches did not change.
        for (auto* row : rows)
        {
            while (row->childCount() && row->child(row->childCount() - 1)->data(0, kUnreadableRole).toBool())
                delete row->takeChild(row->childCount() - 1);
            static_cast<PlaybackItem*>(row)->updateDescription();
        }
        for (const auto& file : m_matchScanner.takeUnreadableFiles())
        {
            using Kind = ReplayMatchScanner::UnreadableFile::Kind;
            if (file.kind == Kind::BeingWritten)
                continue;
            auto* parent = file.recording.isEmpty() ? looseRows.value(file.looseSession)
                : rows.value(QFileInfo(file.recording).fileName());
            const QFileInfo info(file.path);
            auto* item = new PlaybackItem();
            item->setData(0, kUnreadableRole, true);
            item->setData(0, kReasonRole, file.reason);
            item->setData(0, kPathRole, info.absoluteFilePath());
            item->setText(ColumnFile, info.fileName());
            item->setText(ColumnSize, playbackSizeText(info.size()));
            item->setText(ColumnGame, file.kind == Kind::NewerVersion ? tr("Update RMG-K to read this file") : tr("Unreadable match file"));
            if (parent)
            {
                item->setData(0, kEntryRole, parent->childCount() + 1);
                item->setData(0, kLineupRole, info.fileName());
                parent->addChild(item);
                static_cast<PlaybackItem*>(parent)->updateDescription();
            }
            else
            {
                item->setData(0, kLooseRole, true);
                item->setData(0, Qt::UserRole, info.lastModified().toSecsSinceEpoch());
                item->setText(ColumnDate, dateText(info.lastModified()));
                item->setText(ColumnPlayers, info.fileName());
                m_playbackList->addTopLevelItem(item);
            }
            item->updateDescription();
        }
    }
    m_playbackList->setSortingEnabled(true);
    m_playbackList->restoreView(view);
    if (finished)
    {
        m_scanPending = false;
        m_refreshView.reset();
    }
    block.unblock();
    onPlaybackSelectionChanged();
}

// Keep each player's writing direction local to their name. Otherwise a
// right-to-left name can reverse the order of the numbers in a score.
static std::string isolatedName(const std::string& name)
{
    return "\u2068" + name + "\u2069";
}

void KailleraPlaybackDialog::setMatches(QTreeWidgetItem* recording,
                                        const std::vector<ReplayMatches::Match>& matches)
{
    // unchanged by a new search: left as it is
    QString key;
    for (const ReplayMatches::Match& match : matches)
    {
        key += QStringLiteral("%1:%2:%3:%4:%5:%6:%7;").arg(QString::fromStdString(match.path))
            .arg(match.start).arg(match.size).arg(int(match.rating)).arg(int(match.desync)).arg(match.desyncFrame)
            .arg(int(match.located));
        for (const auto& copy : match.copies)
            key += QStringLiteral("%1:%2;").arg(QString::fromStdString(copy.path)).arg(copy.size);
    }
    if (recording->data(ColumnDate, kMatchesKeyRole).toString() == key)
    {
        return;
    }
    recording->setData(ColumnDate, kMatchesKeyRole, key);
    qDeleteAll(recording->takeChildren());
    recording->setText(ColumnResult, QString());
    recording->setData(0, kScoreRole, false);
    recording->setData(0, kScoreNamesRole, QStringList{});
    if (matches.empty())
    {
        return;
    }

    const ReplayMatches::SessionTally tally = ReplayMatches::TallyMatches(matches, tr("CPU").toStdString());
    // First appearance fixes a player's colour even after a seat or team change.
    QStringList roster, scoreNames;
    for (const auto& game : tally.matches)
        for (const auto& label : game.labels)
            if (!label.empty() && !roster.contains(QString::fromStdString(label)))
                roster << QString::fromStdString(label);
    auto displaySides = tally.sides;
    for (auto& side : displaySides)
        for (auto& name : side.names)
        {
            scoreNames << QString::fromStdString(name);
            name = isolatedName(name);
        }
    recording->setData(0, kRosterRole, roster);
    recording->setData(0, kScoreNamesRole, scoreNames);
    const bool unfinished = std::all_of(matches.begin(), matches.end(), [](const auto& match) { return match.aborted; });
    recording->setData(0, kScoreRole, !tally.sides.empty());
    recording->setText(ColumnResult,
                       !tally.sides.empty() ? QString::fromStdString(ReplayMatches::FormatScore(displaySides))
                       : unfinished         ? tr("Unfinished")
                                            : tr("No result"));
    // an old recording's file name may not say who played
    if (recording->text(ColumnPlayers) == QLatin1String("?"))
    {
        QStringList names;
        for (const ReplayMatches::MatchTally& match : tally.matches)
        {
            for (const std::string& label : match.labels)
            {
                const QString name = QString::fromStdString(label);
                if (!name.isEmpty() && !names.contains(name))
                {
                    names << name;
                }
            }
        }
        recording->setText(ColumnPlayers, names.join(QStringLiteral(", ")));
    }

    for (size_t i = 0; i < matches.size(); i++)
    {
        const ReplayMatches::Match& match = matches[i];
        const ReplayMatches::MatchTally& result = tally.matches[i];
        auto* item = new PlaybackItem();
        const int number = static_cast<int>(i) + 1;
        item->setData(ColumnDate, kEntryRole, number);
        // one with no position in the recording has no start there
        if (match.located)
        {
            item->setData(ColumnDate, kStartRole, static_cast<qint64>(match.start));
        }
        item->setData(ColumnDate, kLengthRole, static_cast<qint64>(match.length));
        item->setText(ColumnDate, tr("Match %1").arg(number));

        // Keep a compact matchup for the transport and the full lineup for the list.
        QStringList characters, lineup;
        QStringList players;
        for (const std::vector<int>& side : result.sides)
        {
            QStringList sideCharacters, sidePlayers;
            for (int port : side)
            {
                const QString character = QString::fromStdString(match.ports[port].character);
                sideCharacters << character;
                QString player = tr("%1 (%2)").arg(QString::fromStdString(isolatedName(result.labels[port])), character);
                sidePlayers << player;
                if (match.ports[port].damage >= 0)
                {
                    player += QStringLiteral("  %1%").arg(match.ports[port].damage);
                }
                players << player;
            }
            lineup << sidePlayers.join(QStringLiteral(" & "));
            characters << sideCharacters.join(QStringLiteral(" & "));
        }
        item->setData(0, kLineupRole, lineup.join(QStringLiteral(" %1 ").arg(tr("vs"))));
        item->setText(ColumnPlayers, characters.join(QStringLiteral(" %1 ").arg(tr("vs"))));
        item->setToolTip(ColumnPlayers, players.join(QLatin1Char('\n')));
        item->setText(ColumnGame, QString::fromStdString(match.stage));

        QString outcome = match.aborted ? tr("Unfinished") : tr("No result");
        if (result.outcome == ReplayMatches::Outcome::Tie)
        {
            outcome = tr("Tie");
        }
        else if (result.outcome == ReplayMatches::Outcome::Won)
        {
            std::vector<std::string> winners;
            QStringList winnerNames;
            for (int port : result.sides[result.winner])
            {
                winnerNames << QString::fromStdString(result.labels[port]);
                winners.push_back(isolatedName(result.labels[port]));
            }
            item->setData(0, kWinnersRole, winnerNames);
            outcome = tr("%1 won").arg(QString::fromStdString(ReplayMatches::SideName(winners)));
            item->setData(0, kStocksRole, result.stocksLeft == 1 ? tr("1 stock left")
                                                                : tr("%1 stocks left").arg(result.stocksLeft));
        }
        item->setText(ColumnResult, outcome);

        using Match = ReplayMatches::Match;
        const bool loose = recording->data(0, kLooseRole).toBool();
        QStringList reasons;
        if (loose)
        {
            item->setData(0, kRatingRole, int(match.rating));
            for (const auto& reason : match.ratingReasons)
                reasons << QString::fromStdString(reason);
            if (match.rating == Match::Rating::Unsupported && reasons.isEmpty())
                reasons << tr("The replay library cannot reproduce this game.");
        }
        if (match.desync == Match::Desync::Possible)
        {
            item->setData(0, kDesyncRole, tr("Possible desync"));
            reasons.prepend(match.desyncFrame < 0 ? tr("Playback may differ from the original game.")
                : tr("Playback may differ from the original game from about %1.").arg(PlaybackTimeText(match.desyncFrame)));
        }
        item->setData(0, kMatchGameRole, QString::fromStdString(match.game));
        const QString recordingGame = loose ? QString() : recording->data(0, kRomNameRole).toString();
        setPlaySource(item, match, !loose && match.located, matchRom(match.game, recordingGame));
        const QString problem = item->data(0, kPlayProblemRole).toString();
        if (!problem.isEmpty() && !reasons.contains(problem))
            reasons.prepend(problem);
        // a match played from its file though it isn't known to play back right
        else if (problem.isEmpty() && match.desync != Match::Desync::Possible && match.rating != Match::Rating::Replayable &&
                 item->data(0, kPlaySourceRole).toInt() == int(ReplayMatches::PlaySource::ReplayFile))
            reasons.prepend(tr("Playback may differ from the original game."));
        item->setData(0, kReasonRole, reasons.join(QLatin1Char(' ')));
        item->setText(ColumnDuration, playbackDurationText(match.length));
        item->setText(ColumnSize, playbackSizeText(static_cast<qint64>(match.size)));
        const QFileInfo replay(QString::fromStdString(match.path));
        item->setText(ColumnFile, replay.fileName());
        item->setData(0, kPathRole, replay.absoluteFilePath());
        QStringList copies;
        for (const auto& copy : match.copies)
            copies << QFileInfo(QString::fromStdString(copy.path)).absoluteFilePath();
        item->setData(0, kCopiesRole, copies);
        item->updateDescription();
        recording->addChild(item);
    }
}

QString KailleraPlaybackDialog::matchRom(const std::string& game, const QString& recordingGame)
{
    const QString name = QString::fromStdString(game);
    const QString key = name + QLatin1Char('\n') + recordingGame;
    if (const auto found = m_matchRoms.constFind(key); found != m_matchRoms.constEnd())
    {
        return *found;
    }
    auto* main = qobject_cast<UserInterface::MainWindow*>(parentWidget());
    QString rom;
    if (main != nullptr && !game.empty())
    {
        // the recording's ROM when that's the match's game, else any that is
        rom = recordingGame.isEmpty() ? QString() : main->ResolveKailleraRomByName(recordingGame);
        CoreRomSettings settings;
        if (rom.isEmpty() ||
            !CoreGetCachedRomHeaderAndSettings(std::filesystem::path(rom.toStdU16String()), nullptr, nullptr, nullptr,
                                               &settings) ||
            CoreGetRecordableRomName(settings.MD5) != game)
        {
            rom = main->FindRomByRecordableName(game);
        }
    }
    m_matchRoms.insert(key, rom);
    return rom;
}

void KailleraPlaybackDialog::setPlaySource(QTreeWidgetItem* item, const ReplayMatches::Match& match,
                                           bool inRecording, const QString& rom)
{
    const ReplayMatches::PlayChoice choice =
        ReplayMatches::ChoosePlaySource(match.rating, inRecording, !rom.isEmpty());
    QString problem, tip;
    if (choice.source == ReplayMatches::PlaySource::Recording)
    {
        tip = tr("Plays from the session recording.");
    }
    else if (choice.source == ReplayMatches::PlaySource::ReplayFile)
    {
        tip = tr("Plays from the match file.");
        if (choice.mayDiffer)
        {
            tip += QLatin1Char(' ') + tr("Playback may differ from the original game.");
        }
    }
    else if (match.rating == ReplayMatches::Match::Rating::Unsupported)
    {
        QStringList reasons;
        for (const auto& reason : match.ratingReasons)
        {
            reasons << QString::fromStdString(reason);
        }
        problem = reasons.isEmpty() ? tr("Unsupported match.") : reasons.join(QLatin1Char(' '));
    }
    else
    {
        problem = tr("ROM needed: %1").arg(QString::fromStdString(match.game));
    }
    item->setData(0, kPlaySourceRole, int(choice.source));
    item->setData(0, kPlayProblemRole, problem);
    item->setData(0, kPlayTipRole, tip);
}

QList<qint64> KailleraPlaybackDialog::matchStarts(const QString& krecPath) const
{
    return m_matchStarts.value(QFileInfo(krecPath).absoluteFilePath());
}

QString KailleraPlaybackDialog::getSelectedRecordingPath() const
{
    auto* entry = selectedPlaybackItem(m_playbackList);
    const auto* item = recordingRow(entry);
    if (!item || entry->data(0, kUnreadableRole).toBool() || item->data(0, kLooseRole).toBool())
        return {};
    return item->data(0, kPathRole).toString();
}

QString KailleraPlaybackDialog::getSelectedRecordingGameName(QString* recordingPath, int* totalFrames) const
{
    const QString selectedPath = getSelectedRecordingPath();
    if (recordingPath != nullptr)
    {
        *recordingPath = selectedPath;
    }
    if (totalFrames != nullptr)
    {
        *totalFrames = 0;
    }

    if (selectedPath.isEmpty())
    {
        return {};
    }

    KailleraExport::KrecData krecData;
    std::string errorMessage;
    if (!KailleraExport::ParseKrecFile(std::filesystem::path(selectedPath.toStdString()), krecData, &errorMessage))
    {
        return {};
    }

    if (totalFrames != nullptr)
    {
        *totalFrames = krecData.totalInputFrames;
    }

    return QString::fromStdString(krecData.header.gameName);
}

bool KailleraPlaybackDialog::promptForExportSettings(const QString& defaultOutputPath,
                                                     const QString& recordingTitle,
                                                     const QString& gameName,
                                                     ExportSettings& settings)
{
    // Laid out as the lobby's dialogs are: the game's tile and the window's
    // name on a band, the fields under small capitals, Cancel and the main
    // action at the right. The Replays window's sheet reaches it as its child.
    QDialog dialog(this);
    dialog.setWindowTitle(tr("Export MP4"));
    dialog.setModal(true);
    dialog.setMinimumWidth(560);

    auto* mainLayout = new QVBoxLayout(&dialog);
    mainLayout->setContentsMargins(0, 0, 0, 0);
    mainLayout->setSpacing(0);

    auto* tile = new CartridgeTile(CartridgeTile::Size::Small);
    tile->setGame(gameName);
    mainLayout->addWidget(makePlaybackDialogHeader(tile, tr("Export MP4"), recordingTitle, &dialog));
    mainLayout->addWidget(makePlaybackRule(&dialog));

    auto* body = new QVBoxLayout();
    body->setContentsMargins(18, 14, 18, 16);
    body->setSpacing(13);

    body->addWidget(makePlaybackFieldLabel(tr("Video content"), &dialog));
    auto* scope = new QButtonGroup(&dialog);
    if (settings.singleMatch)
    {
        const auto& range = settings.matches.first();
        body->addWidget(new QLabel(tr("Match %1 only  ·  %2").arg(range.number)
                                   .arg(PlaybackTimeText(range.length)), &dialog));
    }
    else if (settings.matches.isEmpty())
        body->addWidget(new QLabel(tr("Entire session"), &dialog));
    else
    {
        auto* options = new QVBoxLayout();
        options->setSpacing(9);
        auto choice = [&](int id, const QString& text) {
            auto* button = new QRadioButton(text, &dialog);
            scope->addButton(button, id);
            options->addWidget(button);
        };
        choice(0, tr("Entire session including breaks"));
        choice(1, settings.matches.size() == 1 ? tr("Match only") : tr("One MP4 per match (%1 files)").arg(settings.matches.size()));
        if (settings.matches.size() > 1)
            choice(2, tr("All matches in one MP4 without breaks"));
        scope->button(0)->setChecked(true);
        body->addLayout(options);
    }
    auto* hint = new QLabel(&dialog);
    hint->setWordWrap(true);
    hint->setTextFormat(Qt::PlainText);
    body->addWidget(hint);

    auto* pathBox = new QVBoxLayout();
    pathBox->setSpacing(6);
    auto* pathLabel = makePlaybackFieldLabel(tr("Export path"), &dialog);
    pathBox->addWidget(pathLabel);
    auto* pathLayout = new QHBoxLayout();
    pathLayout->setContentsMargins(0, 0, 0, 0);
    pathLayout->setSpacing(8);

    auto* pathLineEdit = new QLineEdit(ensureMp4Extension(defaultOutputPath), &dialog);
    pathLineEdit->setMinimumWidth(360);
    pathLineEdit->setFixedHeight(kPlaybackFaceHeight);
    pathLayout->addWidget(pathLineEdit, 1, Qt::AlignTop);
    auto updateScope = [scope, pathLineEdit, pathLabel, hint, &settings, defaultOutputPath]() {
        settings.split = scope->checkedId() == 1;
        settings.merged = scope->checkedId() == 2;
        if (!pathLineEdit->isModified())
        {
            const QFileInfo file(defaultOutputPath);
            const QString name = settings.merged ? file.completeBaseName() + tr(" - Matches.mp4") : file.fileName();
            pathLineEdit->setText(QDir::toNativeSeparators(file.absoluteDir().filePath(name)));
        }
        pathLabel->setText((settings.split ? tr("Base file name") : tr("Export path")).toUpper());
        hint->setVisible(settings.split || settings.merged || settings.singleMatch);
        if (settings.split)
            hint->setText(tr("Files are numbered in session order, for example Game - 01.mp4 and Game - 02.mp4."));
        else if (settings.merged)
            hint->setText(tr("Matches play in session order, skipping the wait between them."));
        else
            hint->setText(tr("RMG-K plays from the start of the session to reach this match."));
    };
    connect(scope, &QButtonGroup::idClicked, &dialog, updateScope);
    updateScope();

    if (settings.leftOut)
    {
        auto* note = new QLabel(settings.leftOut == 1
            ? tr("1 match couldn't be found in the recording and isn't exported on its own.")
            : tr("%1 matches couldn't be found in the recording and aren't exported on their own.").arg(settings.leftOut),
            &dialog);
        note->setWordWrap(true);
        body->addWidget(note);
    }

    QPushButton* browseButton = makePlaybackButton(tr("Browse..."), LobbyButton::Kind::Secondary,
                                                   QStringLiteral(":/icons/white/svg/folder-open-line.svg"), &dialog);
    pathLayout->addWidget(browseButton);
    pathBox->addLayout(pathLayout);
    body->addLayout(pathBox);

    auto* resolutionBox = new QVBoxLayout();
    resolutionBox->setSpacing(6);
    resolutionBox->addWidget(makePlaybackFieldLabel(tr("Resolution"), &dialog));
    auto* resolutionComboBox = new QComboBox(&dialog);
    resolutionComboBox->addItem("480p (640x480)", QSize(640, 480));
    resolutionComboBox->addItem("720p (960x720)", QSize(960, 720));
    resolutionComboBox->setCurrentIndex(1);
    resolutionComboBox->setSizeAdjustPolicy(QComboBox::AdjustToContentsOnFirstShow);
    resolutionComboBox->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    resolutionComboBox->setFixedHeight(kPlaybackFaceHeight);
    resolutionComboBox->setCursor(Qt::PointingHandCursor);
    configurePlaybackComboPopup(resolutionComboBox);
    resolutionBox->addWidget(resolutionComboBox, 0, Qt::AlignLeft);
    body->addLayout(resolutionBox);

    // the lobby's switches, as Create Room's Allow spectators
    auto* includeChatCheckBox = new ToggleSwitch(tr("Show chat"), &dialog);
    includeChatCheckBox->setChecked(CoreSettingsGetBoolValue(SettingsID::Kaillera_ExportShowChat));
    body->addWidget(includeChatCheckBox);

    auto* labelPortsCheckBox = new ToggleSwitch(tr("Label ports"), &dialog);
    labelPortsCheckBox->setChecked(CoreSettingsGetBoolValue(SettingsID::Kaillera_ExportLabelPorts));
    body->addWidget(labelPortsCheckBox);

    mainLayout->addLayout(body);
    mainLayout->addStretch(1);
    mainLayout->addWidget(makePlaybackRule(&dialog));

    auto* footer = new QHBoxLayout();
    footer->setContentsMargins(18, 11, 18, 15);
    footer->setSpacing(10);
    footer->addStretch(1);
    QPushButton* cancelButton = makePlaybackButton(tr("Cancel"), LobbyButton::Kind::Ghost, QString(), &dialog);
    QPushButton* exportButton = makePlaybackButton(tr("Export"), LobbyButton::Kind::Primary,
                                                   QStringLiteral(":/icons/white/svg/clapperboard-line.svg"), &dialog);
    footer->addWidget(cancelButton);
    footer->addWidget(exportButton);
    mainLayout->addLayout(footer);

    connect(browseButton, &QPushButton::clicked, &dialog, [this, pathLineEdit]() {
        const QString currentPath = pathLineEdit->text().trimmed();
        const QString pickerPath = currentPath.isEmpty()
            ? getKailleraRecordsDirectory()
            : currentPath;
        const QString chosenPath = QFileDialog::getSaveFileName(
            this,
            "Export MP4",
            pickerPath,
            "MP4 Video (*.mp4)", nullptr, QFileDialog::DontConfirmOverwrite);
        if (!chosenPath.isEmpty())
        {
            pathLineEdit->setText(ensureMp4Extension(chosenPath));
            pathLineEdit->setModified(true);
        }
    });

    connect(exportButton,
            &QPushButton::clicked,
            &dialog,
            [&dialog, pathLineEdit, resolutionComboBox, includeChatCheckBox, labelPortsCheckBox, &settings]() {
        const QString rawOutputPath = pathLineEdit->text().trimmed();
        if (rawOutputPath.isEmpty())
        {
            QMessageBox::warning(&dialog, "Export MP4", "Choose an export path first.");
            return;
        }

        const QString outputPath = ensureMp4Extension(rawOutputPath);
        const QFileInfo outputFileInfo(outputPath);
        if (outputFileInfo.absolutePath().isEmpty() ||
            !QDir(outputFileInfo.absolutePath()).exists())
        {
            QMessageBox::warning(&dialog, "Export MP4", "The export folder does not exist.");
            return;
        }

        QStringList existing;
        if (settings.split)
        {
            for (const auto& range : settings.matches)
            {
                const QString path = KailleraExport::matchVideoPath(outputPath, range.number);
                if (QFileInfo::exists(path))
                    existing << QDir::toNativeSeparators(path);
            }
        }
        else if (outputFileInfo.exists())
            existing << QDir::toNativeSeparators(outputPath);

        if (!existing.isEmpty())
        {
            QMessageBox confirm(QMessageBox::Question, tr("Export MP4"),
                                existing.size() == 1 ? tr("Replace the existing video?")
                                                     : tr("Replace %1 existing videos?").arg(existing.size()),
                                QMessageBox::Yes | QMessageBox::No, &dialog);
            confirm.setDefaultButton(QMessageBox::No);
            confirm.setTextFormat(Qt::PlainText);
            confirm.setInformativeText(existing.first());
            if (existing.size() > 1)
                confirm.setDetailedText(existing.join('\n'));
            if (confirm.exec() != QMessageBox::Yes)
                return;
        }

        settings.outputPath = outputPath;
        const QSize renderSize = resolutionComboBox->currentData().toSize();
        settings.renderWidth = renderSize.width();
        settings.renderHeight = renderSize.height();
        settings.includeChat = includeChatCheckBox->isChecked();
        settings.labelPorts = labelPortsCheckBox->isChecked();
        CoreSettingsSetValue(SettingsID::Kaillera_ExportShowChat, settings.includeChat);
        CoreSettingsSetValue(SettingsID::Kaillera_ExportLabelPorts, settings.labelPorts);
        CoreSettingsSave();
        dialog.accept();
    });

    connect(cancelButton, &QPushButton::clicked, &dialog, &QDialog::reject);

    if (dialog.exec() != QDialog::Accepted)
    {
        return false;
    }

    return true;
}

QString KailleraPlaybackDialog::resolveExportFfmpegPath()
{
    const QString savedPath =
        QString::fromStdString(CoreSettingsGetStringValue(SettingsID::Kaillera_FfmpegPath));
    if (isExecutableFile(savedPath) && validateFfmpegPath(savedPath))
    {
        return savedPath;
    }

#ifdef _WIN32
    const QString applicationFfmpeg =
        QDir(QCoreApplication::applicationDirPath()).filePath("ffmpeg.exe");
    if (isExecutableFile(applicationFfmpeg) && validateFfmpegPath(applicationFfmpeg))
    {
        return applicationFfmpeg;
    }

    const QString managedFfmpeg = managedFfmpegExecutablePath();
    if (isExecutableFile(managedFfmpeg) && validateFfmpegPath(managedFfmpeg))
    {
        CoreSettingsSetValue(SettingsID::Kaillera_FfmpegPath, managedFfmpeg.toStdString());
        CoreSettingsSave();
        return managedFfmpeg;
    }
#endif

    const QString pathFfmpeg = findPathFfmpeg();
    if (isExecutableFile(pathFfmpeg) && validateFfmpegPath(pathFfmpeg))
    {
        return pathFfmpeg;
    }

    return promptForFfmpegPath();
}

QString KailleraPlaybackDialog::promptForFfmpegPath()
{
    QMessageBox messageBox(this);
    messageBox.setIcon(QMessageBox::Question);
    messageBox.setWindowTitle("Export MP4");
    messageBox.setText("MP4 export requires FFmpeg.");

#ifdef _WIN32
    messageBox.setInformativeText(
        "RMG-K can download a GPL FFmpeg essentials build for replay export, or you can choose an existing ffmpeg.exe.");
#else
    messageBox.setInformativeText("Choose an existing ffmpeg executable on your system.");
#endif

#ifdef _WIN32
    QPushButton* downloadButton = messageBox.addButton("Download FFmpeg", QMessageBox::AcceptRole);
    QPushButton* chooseButton = messageBox.addButton("Choose ffmpeg.exe", QMessageBox::ActionRole);
    messageBox.addButton(QMessageBox::Cancel);
    messageBox.setDefaultButton(downloadButton);
#else
    QPushButton* chooseButton = messageBox.addButton("Choose ffmpeg executable", QMessageBox::ActionRole);
    messageBox.addButton(QMessageBox::Cancel);
    messageBox.setDefaultButton(chooseButton);
#endif
    messageBox.exec();

#ifdef _WIN32
    if (messageBox.clickedButton() == downloadButton)
    {
        return downloadManagedFfmpeg();
    }
#endif

    if (messageBox.clickedButton() != chooseButton)
    {
        return {};
    }

    const QString path = QFileDialog::getOpenFileName(
        this,
        "Choose FFmpeg",
        QString(),
#ifdef _WIN32
        "FFmpeg (ffmpeg.exe);;Executables (*.exe)");
#else
        "All Files (*)");
#endif

    if (path.isEmpty())
    {
        return {};
    }

    QString errorMessage;
    if (!validateFfmpegPath(path, &errorMessage))
    {
        QMessageBox::warning(this,
                             "Export MP4",
                             "The selected FFmpeg executable cannot be used for MP4 export.\n\n" + errorMessage);
        return {};
    }

    CoreSettingsSetValue(SettingsID::Kaillera_FfmpegPath, path.toStdString());
    CoreSettingsSave();
    return path;
}

QString KailleraPlaybackDialog::downloadManagedFfmpeg()
{
    const std::filesystem::path installRoot = managedFfmpegRootDirectory();
    const std::filesystem::path archivePath =
        CoreGetUserCacheDirectory() / kManagedFfmpegArchiveName;

    std::error_code errorCode;
    std::filesystem::create_directories(installRoot, errorCode);
    std::filesystem::create_directories(archivePath.parent_path(), errorCode);
    if (errorCode)
    {
        QMessageBox::warning(this,
                             "Export MP4",
                             "Failed to create the FFmpeg download directory.\n\n" +
                                 QString::fromStdString(errorCode.message()));
        return {};
    }

    QNetworkAccessManager networkAccessManager(this);
    const QUrl ffmpegUrl(QString::fromLatin1(kManagedFfmpegUrl));
    QNetworkRequest request(ffmpegUrl);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);

    QNetworkReply* reply = networkAccessManager.get(request);
    QProgressDialog progressDialog("Downloading FFmpeg...", "Cancel", 0, 0, this);
    progressDialog.setWindowTitle("Download FFmpeg");
    progressDialog.setWindowModality(Qt::WindowModal);
    progressDialog.setMinimumDuration(0);
    progressDialog.setAutoClose(false);
    progressDialog.setAutoReset(false);
    progressDialog.setMinimumWidth(480);
    // the export's progress window's bar and button
    auto* downloadBar = new QProgressBar(&progressDialog);
    downloadBar->setFixedHeight(22);
    progressDialog.setBar(downloadBar);
    progressDialog.setCancelButton(makePlaybackButton(tr("Cancel"), LobbyButton::Kind::Secondary, QString(),
                                                      &progressDialog));

    connect(reply, &QNetworkReply::downloadProgress, this, [&progressDialog](qint64 received, qint64 total) {
        if (total > 0)
        {
            progressDialog.setRange(0, static_cast<int>(std::min<qint64>(total, INT_MAX)));
            progressDialog.setValue(static_cast<int>(std::min<qint64>(received, INT_MAX)));
        }
    });

    QEventLoop eventLoop;
    connect(reply, &QNetworkReply::finished, &eventLoop, &QEventLoop::quit);
    connect(&progressDialog, &QProgressDialog::canceled, this, [reply]() {
        reply->abort();
    });

    progressDialog.show();
    eventLoop.exec();
    progressDialog.close();

    if (reply->error() != QNetworkReply::NoError)
    {
        const QString errorString = reply->errorString();
        reply->deleteLater();
        QMessageBox::warning(this, "Download FFmpeg", "Failed to download FFmpeg.\n\n" + errorString);
        return {};
    }

    const QByteArray archiveBytes = reply->readAll();
    reply->deleteLater();

    const QString actualHash =
        QString::fromLatin1(QCryptographicHash::hash(archiveBytes, QCryptographicHash::Sha256).toHex());
    if (actualHash.compare(QString::fromLatin1(kManagedFfmpegSha256), Qt::CaseInsensitive) != 0)
    {
        QMessageBox::warning(this,
                             "Download FFmpeg",
                             "The FFmpeg download did not match the expected checksum.");
        return {};
    }

    QFile archiveFile(pathFromFilesystem(archivePath));
    const qint64 expectedArchiveSize = static_cast<qint64>(archiveBytes.size());
    if (!archiveFile.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
        archiveFile.write(archiveBytes) != expectedArchiveSize)
    {
        QMessageBox::warning(this, "Download FFmpeg", "Failed to save the FFmpeg download.");
        return {};
    }
    archiveFile.close();

    if (!CoreExtract7zip(archivePath, installRoot))
    {
        QMessageBox::warning(this,
                             "Download FFmpeg",
                             "Failed to extract FFmpeg.\n\n" + QString::fromStdString(CoreGetError()));
        return {};
    }

    const QString ffmpegPath = managedFfmpegExecutablePath();
    QString errorMessage;
    if (!isExecutableFile(ffmpegPath) || !validateFfmpegPath(ffmpegPath, &errorMessage))
    {
        QMessageBox::warning(this,
                             "Download FFmpeg",
                             "The downloaded FFmpeg executable cannot be used for MP4 export.\n\n" + errorMessage);
        return {};
    }

    CoreSettingsSetValue(SettingsID::Kaillera_FfmpegPath, ffmpegPath.toStdString());
    CoreSettingsSave();
    return ffmpegPath;
}

void KailleraPlaybackDialog::showExportFinishedDialog(const QString& outputPath, const QString& incomplete)
{
    const bool multiple = m_exportVideoCount > 1;
    const QString location = multiple ? QFileInfo(outputPath).absolutePath() : outputPath;
    // the lobby's dialog: a band saying it's done, where the file went, and
    // what to do with it
    QDialog dialog(this);
    dialog.setWindowTitle(tr("Export MP4"));
    dialog.setModal(true);
    dialog.setMinimumWidth(520);

    auto* mainLayout = new QVBoxLayout(&dialog);
    mainLayout->setContentsMargins(0, 0, 0, 0);
    mainLayout->setSpacing(0);

    mainLayout->addWidget(makePlaybackDialogHeader(new PlaybackBadge(incomplete.isEmpty() ? QStringLiteral("check-line")
                                                                                          : QStringLiteral("error-warning-line"), nullptr),
                                                   incomplete.isEmpty() ? tr("Export finished") : tr("Export ended early"),
                                                   multiple ? tr("%1 match videos").arg(m_exportVideoCount)
                                                            : QFileInfo(outputPath).fileName(), &dialog));
    mainLayout->addWidget(makePlaybackRule(&dialog));

    auto* body = new QVBoxLayout();
    body->setContentsMargins(18, 14, 18, 16);
    body->setSpacing(6);
    if (!incomplete.isEmpty())
    {
        auto* incompleteLabel = new QLabel(incomplete, &dialog);
        incompleteLabel->setWordWrap(true);
        body->addWidget(incompleteLabel);
        body->addSpacing(6);
    }
    body->addWidget(makePlaybackFieldLabel(tr("Saved to"), &dialog));
    // a path breaks badly over lines: one read-only field, to copy it from
    auto* pathField = new QLineEdit(QDir::toNativeSeparators(location), &dialog);
    pathField->setReadOnly(true);
    pathField->setFixedHeight(kPlaybackFaceHeight);
    pathField->setCursorPosition(0);
    pathField->setToolTip(QDir::toNativeSeparators(location));
    body->addWidget(pathField);
    mainLayout->addLayout(body);
    // a taller window keeps the band and the path together, the buttons at the bottom
    mainLayout->addStretch(1);
    mainLayout->addWidget(makePlaybackRule(&dialog));

    auto* buttonLayout = new QHBoxLayout();
    buttonLayout->setContentsMargins(18, 11, 18, 15);
    buttonLayout->setSpacing(8);

    QPushButton* openFolderButton = makePlaybackButton(tr("Open Folder"), LobbyButton::Kind::Secondary,
                                                       QStringLiteral(":/icons/white/svg/folder-open-line.svg"), &dialog);
    QPushButton* openFileButton = makePlaybackButton(tr("Open File"), LobbyButton::Kind::Secondary,
                                                     QStringLiteral(":/icons/white/svg/clapperboard-line.svg"), &dialog);
    QPushButton* okButton = makePlaybackButton(tr("OK"), LobbyButton::Kind::Primary,
                                               QStringLiteral("check-line"), &dialog);

    buttonLayout->addWidget(openFolderButton);
    buttonLayout->addWidget(openFileButton);
    openFileButton->setVisible(!multiple);
    buttonLayout->addStretch(1);
    buttonLayout->addWidget(okButton);
    mainLayout->addLayout(buttonLayout);

    connect(openFolderButton, &QPushButton::clicked, &dialog, [outputPath]() {
        const QString folderPath = QFileInfo(outputPath).absolutePath();
        QDesktopServices::openUrl(QUrl::fromLocalFile(folderPath));
    });
    connect(openFileButton, &QPushButton::clicked, &dialog, [outputPath]() {
        QDesktopServices::openUrl(QUrl::fromLocalFile(outputPath));
    });
    connect(okButton, &QPushButton::clicked, &dialog, &QDialog::accept);

    dialog.exec();
}

void KailleraPlaybackDialog::resetExportUi()
{
    m_exportPendingOutput.clear();
    m_exportStatusLine.clear();
    m_exportVideoEncoder.clear();
    m_exportIncomplete.clear();
    m_exportCapturedFrames = 0;
    m_exportTotalFrames = 0;
    m_exportCaptureCompleteElapsedMs = -1;

    if (m_exportProgressDialog != nullptr)
    {
        m_exportProgressDialog->close();
        m_exportProgressDialog->deleteLater();
        m_exportProgressDialog = nullptr;
    }

    if (m_exportProcess != nullptr)
    {
        m_exportProcess->deleteLater();
        m_exportProcess = nullptr;
    }

    m_matchScratch.reset();

    // Export MP4 again, with a recording selected
    updateListState();
}

void KailleraPlaybackDialog::startExportProcess(const QString& recordingPath,
                                                const QString& romPath,
                                                const ExportSettings& settings,
                                                const QString& ffmpegPath,
                                                int totalFrames)
{
    if (m_exportProcess != nullptr)
    {
        return;
    }

    m_exportCanceled = false;
    m_exportLog.clear();
    m_exportPendingOutput.clear();
    m_exportStatusLine = "Starting export...";
    m_exportVideoEncoder.clear();
    m_exportIncomplete.clear();
    m_exportCapturedFrames = 0;
    m_exportTotalFrames = std::max(0, totalFrames);
    m_exportCaptureCompleteElapsedMs = -1;
    m_matchExportPhase.clear();
    m_exportVideoCount = settings.split ? int(settings.matches.size()) : 1;
    m_exportOutputPath = settings.split ? KailleraExport::matchVideoPath(settings.outputPath, settings.matches.last().number)
                                       : settings.outputPath;
    m_exportElapsedTimer.start();

    m_exportProcess = new QProcess(this);
    updateListState();
    m_exportProcess->setProcessChannelMode(QProcess::MergedChannels);

    m_exportProcess->setProgram(replayExportProgram());

    QStringList exportArguments = {
        "--export-krec", recordingPath,
        "--export-rom", romPath,
        "--export-output", settings.outputPath,
        "--export-ffmpeg", ffmpegPath,
        "--export-width", QString::number(settings.renderWidth),
        "--export-height", QString::number(settings.renderHeight)
    };
    if (settings.includeChat)
    {
        exportArguments << "--export-chat";
    }
    if (settings.labelPorts)
    {
        exportArguments << "--export-label-ports";
    }
    if (settings.split)
        exportArguments << "--export-split";
    if (settings.singleMatch || settings.split || settings.merged)
    {
        // Own the scratch directory in the GUI so cancelling the worker
        // also cleans up its uncommitted video and PCM files.
        const QDir destination = QFileInfo(settings.outputPath).absoluteDir();
        m_matchScratch = std::make_unique<QTemporaryDir>(destination.filePath(".rmgk-export-XXXXXX"));
        if (!m_matchScratch->isValid())
        {
            resetExportUi();
            QMessageBox::warning(this, tr("Export MP4"), tr("Cannot create a temporary folder in %1.").arg(QDir::toNativeSeparators(destination.path())));
            return;
        }
        auto environment = QProcessEnvironment::systemEnvironment();
        environment.insert("RMGK_MATCH_SCRATCH", m_matchScratch->path());
        m_exportProcess->setProcessEnvironment(environment);
        for (const auto& range : settings.matches)
            exportArguments << "--export-match" << QStringLiteral("%1:%2:%3").arg(range.number).arg(range.start).arg(range.length);
    }
    m_exportProcess->setArguments(exportArguments);

    connect(m_exportProcess, &QProcess::readyRead, this, &KailleraPlaybackDialog::onExportProcessOutput);
    connect(m_exportProcess,
            qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
            this,
            &KailleraPlaybackDialog::onExportProcessFinished);

    m_exportProgressDialog = new QProgressDialog("Exporting recording to MP4...", "Cancel", 0, 0, this);
    m_exportProgressDialog->setWindowTitle("Export MP4");
    m_exportProgressDialog->setWindowModality(Qt::WindowModal);
    m_exportProgressDialog->setMinimumDuration(0);
    m_exportProgressDialog->setAutoClose(false);
    m_exportProgressDialog->setAutoReset(false);
    m_exportProgressDialog->setMinimumWidth(520);
    m_exportProgressDialog->setMaximumWidth(700);
    {
        // The application's bar and the lobby's button; the Replays window's
        // sheet reaches it as its child, and restyles it with the window.
        m_exportProgressDialog->setObjectName("KailleraPlaybackExportDialog");

        auto* progressLabel = new QLabel(m_exportProgressDialog);
        progressLabel->setObjectName("KailleraPlaybackProgressLabel");
        progressLabel->setWordWrap(true);
        progressLabel->setFont(LobbyTheme::uiFont(12));
        progressLabel->setTextFormat(Qt::RichText); // exportSummaryHtml
        m_exportProgressDialog->setLabel(progressLabel);

        auto* progressBar = new QProgressBar(m_exportProgressDialog);
        progressBar->setObjectName("KailleraPlaybackExportBar");
        progressBar->setTextVisible(true);
        progressBar->setFixedHeight(22);
        m_exportProgressDialog->setBar(progressBar);

        auto* cancelButton = makePlaybackButton(tr("Cancel"), LobbyButton::Kind::Secondary, QString(),
                                                m_exportProgressDialog);
        m_exportProgressDialog->setCancelButton(cancelButton);
    }
    if (m_exportTotalFrames > 0)
    {
        m_exportProgressDialog->setRange(0, m_exportTotalFrames);
        m_exportProgressDialog->setValue(0);
    }
    else
    {
        m_exportProgressDialog->setRange(0, 0);
    }
    connect(m_exportProgressDialog, &QProgressDialog::canceled, this, [this]() {
        m_exportCanceled = true;
        if (m_exportProcess != nullptr)
        {
            m_exportProcess->kill();
        }
    });

    if (m_btnExport != nullptr)
    {
        m_btnExport->setEnabled(false);
    }

    m_exportProcess->start();
    if (!m_exportProcess->waitForStarted())
    {
        const QString message = m_exportProcess->errorString();
        resetExportUi();
        QMessageBox::warning(this, "Export MP4", "Failed to start export process.\n\n" + message);
        return;
    }

    updateExportProgressDialog();
    m_exportProgressDialog->show();
}

void KailleraPlaybackDialog::onPlaybackPlay()
{
    if (!m_playbackList) return;
    const bool restarting = m_restartSeekTarget >= 0;
    const bool playing = m_playbackWasActive || n02::isPlaybackActive();
    // the game is still starting: it can't be stopped cleanly yet
    if (playing && !restarting && !emulationAlive()) return;

    const QTreeWidgetItem* item = selectedPlaybackItem(m_playbackList);
    if (item == nullptr || item->data(0, kUnreadableRole).toBool() ||
        !item->data(0, kPlayProblemRole).toString().isEmpty())
        return;
    const bool match = item->data(ColumnDate, kEntryRole).toInt() > 0;
    if (match && item->data(0, kPlaySourceRole).toInt() == int(ReplayMatches::PlaySource::ReplayFile))
    {
        playMatchFile(item);
        return;
    }

    const QString filename = getSelectedRecordingPath();
    if (filename.isEmpty()) return;
    if (!QFileInfo(filename).isFile())
    {
        QMessageBox::warning(this, tr("Play"), tr("The recording is missing. Refresh the list and try again."));
        return;
    }
    // a match's entry: its recording, from where the match starts
    m_playbackNote.clear();
    playRecording(filename, match ? item->data(ColumnDate, kStartRole).toInt() : 0,
                  match ? item->data(ColumnDate, kLengthRole).toInt() : -1);
}

void KailleraPlaybackDialog::playRecording(const QString& filename, int start, int length)
{
    const bool restarting = m_restartSeekTarget >= 0;
    const bool playing = m_playbackWasActive || n02::isPlaybackActive();
    const bool closing = !playing && isGameOpen();
    const bool match = length >= 0;

    if (playing && !restarting && filename == m_activeRecordingPath)
    {
        // another match of what's playing, which plays on even when paused
        finishSeek();
        m_matchStop = -1;
        seekTo(start);
        m_seekPause = false;
        if (m_isPaused || CoreIsEmulationPaused())
        {
            CoreResumeEmulation();
            m_isPaused = false;
            updatePlaybackControls();
        }
    }
    else if (playing || restarting || closing)
    {
        // onPlaybackTimer starts it once the old game is gone
        if (!restarting)
            stopPlayback(true);
        m_activeRecordingPath = filename;
        m_restartSeekTarget = start;
        m_seekFrom = 0;
        m_seekPause = false;
        m_matchStop = -1;
        updatePlaybackControls();
        refreshBookmarks();
    }
    else
    {
        m_seekTarget = -1;
        m_seekPause = false;
        m_matchStop = -1;
        startPlayback(filename);
        if (!m_playbackWasActive) return;
        if (match)
            seekTo(start);
    }
    if (match)
    {
        m_matchStart = start;
        m_matchStop = start + length + kMatchTailRecords;
    }
}

bool KailleraPlaybackDialog::loadMatch(const QTreeWidgetItem* item, MatchSource& source, QString& error)
{
    source.path = item->data(0, kPathRole).toString();
    const QTreeWidgetItem* session = item->parent();
    if (session != nullptr && !session->data(0, kLooseRole).toBool() && item->data(ColumnDate, kStartRole).isValid() &&
        QFileInfo(session->data(0, kPathRole).toString()).isFile())
    {
        source.recording = session->data(0, kPathRole).toString();
        source.recordingStart = item->data(ColumnDate, kStartRole).toInt();
        source.recordingLength = item->data(ColumnDate, kLengthRole).toInt();
    }
    const QString game = item->data(0, kMatchGameRole).toString();
    source.rom = matchRom(game.toStdString(),
                          source.recording.isEmpty() ? QString() : session->data(0, kRomNameRole).toString());
    if (source.rom.isEmpty() || !QFileInfo(source.rom).isFile())
    {
        error = tr("ROM needed: %1").arg(game);
        return false;
    }

#ifdef RMGK_HAVE_REPLAY_MATCHES
    KailleraExport::RmgrPlaybackFile file;
    std::string message;
    if (!KailleraExport::ReadRmgrPlaybackFile(std::filesystem::path(source.path.toStdU16String()), file, message))
    {
        error = QString::fromStdString(message);
        return false;
    }

    MatchKrec::Setup krec;
    krec.game = file.setup.goodName;
    krec.names = file.playerNames;
    krec.players = file.controllers;
    krec.romSettings = CoreSerializeNetplayRomSettings(file.romSettings);
    if ((!file.saveData.IsEmpty() && !CoreSerializeNetplaySaveData(file.saveData, krec.saveData)) ||
        (!file.cheats.empty() && !CoreSerializeNetplayCheats(file.cheats, krec.cheats)) ||
        (!file.gameOptions.IsEmpty() && !CoreSerializeNetplayGameOptions(file.gameOptions, krec.gameOptions)))
    {
        error = tr("The replay's settings can't be used.");
        return false;
    }
    if (file.gameFixes != 0)
    {
        krec.gameFixes = CoreSerializeNetplayGameFixes(file.gameFixes);
    }
    source.first = static_cast<int>(file.setup.anchorRecord) + 1;
    source.end = static_cast<int>(file.setup.tape.size());
    // The tail is past where the window stops the match. A match that was cut
    // off ends where its inputs do; with one player only, its last record needs
    // another behind it to get past the reader's end-of-file margin.
    source.krec = MatchKrec::Build(krec, file.setup.tape,
        !file.aborted ? kMatchTailRecords + 1 : file.controllers < 2 ? 1 : 0);
    source.playback.countPerOpDenomPot = file.countPerOpDenomPot;
    source.playback.gameFixHashes = file.gameFixHashes;
    source.playback.setup = std::move(file.setup);
    return true;
#else
    error = tr("This build can't play match files.");
    return false;
#endif
}

void KailleraPlaybackDialog::playMatchFile(const QTreeWidgetItem* item)
{
    MatchSource source;
    QString error;
    m_playbackNote.clear();
    if (!loadMatch(item, source, error))
    {
        if (source.recording.isEmpty())
        {
            QMessageBox::warning(this, tr("Play"), tr("Couldn't play this match: %1").arg(error));
            return;
        }
        m_playbackNote = tr("The match file couldn't be played, so this is the session recording.");
        playRecording(source.recording, source.recordingStart, source.recordingLength);
        updateNowShowing();
        return;
    }

    const bool restarting = m_restartSeekTarget >= 0;
    const bool playing = m_playbackWasActive || n02::isPlaybackActive();
    const bool closing = !playing && isGameOpen();
    const QString path = source.path;
    const int first = source.first;
    const int end = source.end;
    if ((playing || closing) && !restarting)
    {
        stopPlayback(true);
    }
    finishSeek();
    m_matchSource = std::move(source);
    m_seekTarget = -1;
    m_seekPause = false;
    m_seekFrom = first;
    m_matchStop = -1;
    if (playing || restarting || closing)
    {
        // onPlaybackTimer starts it once the old game is gone
        m_activeRecordingPath = path;
        m_restartSeekTarget = first;
        updatePlaybackControls();
        refreshBookmarks();
    }
    else
    {
        startPlayback(path);
        if (!m_playbackWasActive) return;
    }
    m_matchStart = first;
    m_matchStop = end + kMatchTailRecords;
}

void KailleraPlaybackDialog::matchFailed(const QString& error)
{
    const MatchSource source = *m_matchSource;
    stopPlayback(false);
    if (source.recording.isEmpty())
    {
        QMessageBox::warning(this, tr("Play"), tr("Couldn't play this match: %1").arg(error));
        return;
    }
    // onPlaybackTimer starts it once the failed game is gone
    m_activeRecordingPath = source.recording;
    m_restartSeekTarget = source.recordingStart;
    m_seekFrom = 0;
    m_matchStart = source.recordingStart;
    m_matchStop = source.recordingStart + source.recordingLength + kMatchTailRecords;
    m_playbackNote = tr("The match file couldn't be played, so this is the session recording.");
    updatePlaybackControls();
    refreshBookmarks();
}

void KailleraPlaybackDialog::startPlayback(const QString& path)
{
    const bool matchFile = m_matchSource && path == m_matchSource->path;

    // Ensure playback mode is active
    n02::activateMode(2);

    if (matchFile ? n02::playbackLoadMemory(m_matchSource->krec) : n02::playbackLoad(path.toUtf8().constData()))
    {
        // for the start this load brings about
        CoreStageMatchPlayback(matchFile ? std::optional(m_matchSource->playback) : std::nullopt);
        if (auto* main = qobject_cast<UserInterface::MainWindow*>(parentWidget()))
        {
            main->SetPlaybackRomFile(matchFile ? m_matchSource->rom : QString());
        }
        m_activeRecordingPath = path;
        m_playbackWasActive = true;
        m_isPaused = false;
        m_speedApplied = false;
        m_playbackTotal = n02::playbackGetTotalFrames();
        updatePlaybackControls();
        refreshBookmarks();
    }
    else
    {
        m_playbackNote.clear();
        QMessageBox::warning(this, tr("Replays"), tr("Failed to load recording: %1").arg(QFileInfo(path).fileName()));
    }
}

void KailleraPlaybackDialog::onPlaybackStop()
{
    m_seekPause = false;
    stopPlayback(false);
}

void KailleraPlaybackDialog::stopPlayback(bool restarting)
{
    finishSeek();
    m_restartSeekTarget = -1;
    CoreStageMatchPlayback(std::nullopt);

    // Resume first if paused, so emulation can shut down cleanly
    if (m_isPaused)
    {
        CoreResumeEmulation();
        m_isPaused = false;
    }

    if (n02::isPlaybackActive())
    {
        n02::endGame();
    }
    m_playbackWasActive = false;
    m_isPaused = false;
    CoreMarkKailleraGameInactive();
    CoreStopEmulation();
    if (!restarting)
    {
        m_matchStop = -1;
        m_activeRecordingPath.clear();
        m_playbackNote.clear();
        refreshBookmarks();
    }
    updatePlaybackControls();
}

void KailleraPlaybackDialog::seekTo(int record)
{
    int target = std::max(0, record);
    if (playingMatchFile())
    {
        // a match file holds this match only, from where it's shown from
        target = std::clamp(target, m_matchSource->first, std::max(m_matchSource->first, m_matchSource->end - 1));
    }
    // a jump out of the match being played: it goes on past its end
    else if (m_matchStop >= 0 && (target < m_matchStart || target > m_matchStop))
    {
        m_matchStop = -1;
    }

    // already restarting for a jump back: just aim elsewhere
    if (m_restartSeekTarget >= 0)
    {
        m_restartSeekTarget = target;
        return;
    }

    if (!n02::isPlaybackActive())
    {
        if (m_playbackWasActive)
        {
            m_seekFrom = 0;
            m_seekTarget = target; // still starting up
            return;
        }
        // not playing yet: start the selected match file, whose timeline
        // starts at its first record shown
        if (!selectedMatchFile().isEmpty())
        {
            onPlaybackPlay();
            if (playingMatchFile() && target > 0)
            {
                // where it waits for the last game to close, that start's
                (m_restartSeekTarget >= 0 ? m_restartSeekTarget : m_seekTarget) =
                    std::min(m_matchSource->first + target, m_matchSource->end - 1);
            }
            return;
        }
        // or the selected recording, then seek
        const QString selected = getSelectedRecordingPath();
        if (selected.isEmpty()) return;
        if (isGameOpen())
        {
            playRecording(selected, target, -1);
            return;
        }
        m_seekTarget = -1;
        m_seekPause = false;
        m_matchStop = -1;
        startPlayback(selected);
        if (m_playbackWasActive && target > 0)
        {
            m_seekFrom = 0;
            m_seekTarget = std::min(target, std::max(0, m_playbackTotal - 1));
        }
        return;
    }

    // done once the match has started
    if (isMatchStarting())
    {
        m_seekTarget = target;
        return;
    }

    // the last record at most: playing it all ends the playback
    const int total = n02::playbackGetTotalFrames();
    if (total > 0)
    {
        target = std::min(target, total - 1);
    }

    const int current = n02::playbackGetCurrentFrame();
    const bool seeking = m_seekTarget >= 0;
    // a jump started while paused lands paused, frame-exact
    if (!seeking)
    {
        m_seekPause = m_isPaused || CoreIsEmulationPaused();
    }

    if (target == current && !seeking)
    {
        return;
    }

    if (target >= current)
    {
        if (m_isPaused || CoreIsEmulationPaused())
        {
            CoreResumeEmulation();
            m_isPaused = false;
            updatePlaybackControls();
        }
        if (!seeking)
        {
            m_seekFrom = current;
        }
        m_seekTarget = target;
        // already jumping: retarget, or stop when already there
        if (CoreIsPlaybackSeeking() && !CoreStartPlaybackSeek(target, m_seekPause))
        {
            finishSeek();
            if (m_seekPause)
            {
                CorePauseEmulation();
                m_seekPause = false;
            }
        }
        return;
    }

    // Inputs can only be replayed forwards: restart from the beginning and
    // fast-forward (onPlaybackTimer starts the new session).
    const QString path = m_activeRecordingPath;
    stopPlayback(true);
    m_activeRecordingPath = path;
    m_restartSeekTarget = target;
    m_seekFrom = 0;
    updatePlaybackControls();
}

void KailleraPlaybackDialog::finishSeek()
{
    if (m_seekTarget < 0)
    {
        return;
    }
    m_seekTarget = -1;
    CoreStopPlaybackSeek();
}

void KailleraPlaybackDialog::onPlaybackBack()
{
    const int from = m_restartSeekTarget >= 0 ? m_restartSeekTarget
        : m_seekTarget >= 0 ? m_seekTarget : n02::playbackGetCurrentFrame();
    seekTo(std::max(0, from - kPlaybackJumpRecords));
}

void KailleraPlaybackDialog::onPlaybackForward()
{
    const int from = m_restartSeekTarget >= 0 ? m_restartSeekTarget
        : m_seekTarget >= 0 ? m_seekTarget : n02::playbackGetCurrentFrame();
    seekTo(from + kPlaybackJumpRecords);
}

void KailleraPlaybackDialog::onPlaybackSpeedChanged(int index)
{
    if (m_speedCombo == nullptr || index < 0)
    {
        return;
    }
    m_speed = m_speedCombo->itemData(index).toInt();
    if (n02::isPlaybackActive() && emulationAlive())
    {
        CoreSetSpeedFactor(m_speed);
        m_speedApplied = true;
    }
}

void KailleraPlaybackDialog::syncSpeedCombo()
{
    if (m_speedCombo == nullptr)
    {
        return;
    }
    int index = m_speedCombo->findData(m_speed);
    const QSignalBlocker blocker(m_speedCombo);
    if (index < 0)
    {
        // a speed from the main window's menu or hotkeys that isn't listed
        index = 0;
        while (index < m_speedCombo->count() && m_speedCombo->itemData(index).toInt() < m_speed)
        {
            index++;
        }
        m_speedCombo->insertItem(index, QString("%1%").arg(m_speed), m_speed);
    }
    m_speedCombo->setCurrentIndex(index);
}

bool KailleraPlaybackDialog::loadReplayMetadata(const QString& krecPath, QJsonObject& metadata)
{
    std::string json;
    if (!KailleraExport::ReadKrecMetadata(std::filesystem::path(krecPath.toStdU32String()), json))
    {
        return false;
    }
    metadata = QJsonDocument::fromJson(QByteArray::fromStdString(json)).object();
    return metadata.value("schema").toInt() == 1;
}

bool KailleraPlaybackDialog::editBookmarks(const QString& krecPath, const std::function<void(QJsonArray&)>& edit)
{
    const std::filesystem::path path(krecPath.toStdU32String());
    QJsonObject metadata;
    std::string json;
    if (KailleraExport::ReadKrecMetadata(path, json))
    {
        // keep everything else in it (a ranked replay's module and journal)
        QJsonParseError parseError;
        const QJsonDocument document = QJsonDocument::fromJson(QByteArray::fromStdString(json), &parseError);
        if (parseError.error != QJsonParseError::NoError || !document.isObject() ||
            document.object().value("schema").toInt() != 1)
        {
            QMessageBox::warning(this, tr("Bookmarks"),
                tr("This recording's extra data comes from a newer version of RMG-K, so its bookmarks can't be changed here."));
            return false;
        }
        metadata = document.object();
    }
    else
    {
        metadata.insert("schema", 1);
    }

    QJsonArray marks = metadata.value("bookmarks").toArray();
    edit(marks);
    // in playback order
    QList<QJsonValue> sorted(marks.begin(), marks.end());
    std::stable_sort(sorted.begin(), sorted.end(), [](const QJsonValue& a, const QJsonValue& b) {
        return a.toObject().value("record").toInt() < b.toObject().value("record").toInt();
    });
    marks = QJsonArray();
    for (const QJsonValue& mark : sorted)
    {
        marks.append(mark);
    }
    metadata.insert("bookmarks", marks);

    std::string error;
    if (!KailleraExport::WriteKrecMetadata(path, QJsonDocument(metadata).toJson(QJsonDocument::Compact).toStdString(), &error))
    {
        QMessageBox::warning(this, tr("Bookmarks"),
            tr("The bookmarks couldn't be saved: %1").arg(QString::fromStdString(error)));
        return false;
    }
    return true;
}

void KailleraPlaybackDialog::onPlaybackAddBookmark()
{
    if (m_activeRecordingPath.isEmpty() || playingMatchFile())
    {
        return;
    }

    // where a jump is heading, else where playback is
    const int record = m_restartSeekTarget >= 0 ? m_restartSeekTarget
        : m_seekTarget >= 0 ? m_seekTarget : n02::playbackGetCurrentFrame();
    const QString path = m_activeRecordingPath;

    int userMarks = 0;
    for (const Bookmark& bookmark : m_bookmarks)
    {
        userMarks += bookmark.kind == "user" ? 1 : 0;
    }
    const QString suggested = tr("Bookmark %1").arg(userMarks + 1);

    QInputDialog input(this);
    input.setWindowTitle(tr("Add Bookmark"));
    input.setLabelText(tr("Name the bookmark at %1:").arg(PlaybackTimeText(record)));
    input.setTextValue(suggested);
    input.setOkButtonText(tr("Add"));
    if (auto* edit = input.findChild<QLineEdit*>())
    {
        edit->setMaxLength(kBookmarkLabelMaxLength);
    }
    if (input.exec() != QDialog::Accepted)
    {
        return;
    }
    QString label = input.textValue().simplified();
    if (label.isEmpty())
    {
        label = suggested;
    }

    if (editBookmarks(path, [record, &label](QJsonArray& marks) {
            QJsonObject mark;
            mark.insert("record", record);
            mark.insert("label", label);
            mark.insert("kind", "user");
            marks.append(mark);
        }))
    {
        refreshBookmarks();
    }
}

// the stored bookmark still matches what the row shows (the file may have
// changed since)
static bool sameBookmark(const QJsonArray& marks, int index, int record, const QString& kind)
{
    if (index < 0 || index >= marks.size())
    {
        return false;
    }
    const QJsonObject mark = marks[index].toObject();
    return mark.value("record").toInt(-1) == record && mark.value("kind").toString() == kind;
}

void KailleraPlaybackDialog::renameBookmark(const Bookmark& bookmark)
{
    QInputDialog input(this);
    input.setWindowTitle(tr("Rename Bookmark"));
    input.setLabelText(tr("Name the bookmark at %1:").arg(PlaybackTimeText(bookmark.record)));
    input.setTextValue(bookmark.label);
    if (auto* edit = input.findChild<QLineEdit*>())
    {
        edit->setMaxLength(kBookmarkLabelMaxLength);
    }
    if (input.exec() != QDialog::Accepted)
    {
        return;
    }
    const QString label = input.textValue().simplified();
    if (label.isEmpty() || label == bookmark.label)
    {
        return;
    }

    bool found = false;
    const bool saved = editBookmarks(m_bookmarksPath, [&](QJsonArray& marks) {
        if (sameBookmark(marks, bookmark.index, bookmark.record, bookmark.kind))
        {
            QJsonObject mark = marks[bookmark.index].toObject();
            mark.insert("label", label);
            marks[bookmark.index] = mark;
            found = true;
        }
    });
    if (saved && !found)
    {
        QMessageBox::information(this, tr("Bookmarks"), tr("The recording's bookmarks changed; they're shown again."));
    }
    refreshBookmarks();
}

void KailleraPlaybackDialog::deleteBookmark(const Bookmark& bookmark)
{
    // Yes deletes, drawn as the lobby draws a destructive button; No stays
    // the one Enter presses, without the main action's fill
    QMessageBox confirm(QMessageBox::Question, tr("Delete Bookmark"),
                        tr("Delete the bookmark \"%1\" at %2?").arg(bookmark.label, PlaybackTimeText(bookmark.record)),
                        QMessageBox::Yes | QMessageBox::No, this);
    confirm.setDefaultButton(QMessageBox::No);
    setMessageBoxButtonKind(confirm.button(QMessageBox::Yes), "danger");
    setMessageBoxButtonKind(confirm.button(QMessageBox::No), "secondary");
    if (confirm.exec() != QMessageBox::Yes)
    {
        return;
    }

    editBookmarks(m_bookmarksPath, [&](QJsonArray& marks) {
        if (sameBookmark(marks, bookmark.index, bookmark.record, bookmark.kind))
        {
            marks.removeAt(bookmark.index);
        }
    });
    refreshBookmarks();
}

QString KailleraPlaybackDialog::timelineRecordingPath() const
{
    const bool playing = m_playbackWasActive || n02::isPlaybackActive() || m_restartSeekTarget >= 0;
    if (playing && !m_activeRecordingPath.isEmpty())
    {
        return m_activeRecordingPath;
    }
    const QString match = selectedMatchFile();
    return match.isEmpty() ? getSelectedRecordingPath() : match;
}

int KailleraPlaybackDialog::selectedRecordingFrames() const
{
    const QTreeWidgetItem* entry = selectedPlaybackItem(m_playbackList);
    if (!selectedMatchFile().isEmpty())
    {
        return entry->data(ColumnDate, kLengthRole).toInt();
    }
    const QTreeWidgetItem* item = recordingRow(selectedPlaybackItem(m_playbackList));
    return item != nullptr ? item->data(ColumnDuration, Qt::UserRole).toInt() : 0;
}

void KailleraPlaybackDialog::onPlaybackSelectionChanged()
{
    // while playing, the bookmarks and timeline stay the playing recording's
    if (timelineRecordingPath() != m_bookmarksPath)
    {
        refreshBookmarks();
    }
    updateTimeline();
    updateListState();
    updateNowShowing();
}

void KailleraPlaybackDialog::refreshBookmarks()
{
    if (m_bookmarkLayout == nullptr || m_bookmarkScroll == nullptr)
    {
        return;
    }

    m_bookmarksPath = timelineRecordingPath();
    m_bookmarks.clear();
    QJsonObject metadata;
    if (!m_bookmarksPath.isEmpty() && !isMatchFile(m_bookmarksPath) && loadReplayMetadata(m_bookmarksPath, metadata))
    {
        const QJsonArray marks = metadata.value("bookmarks").toArray();
        for (int i = 0; i < marks.size(); i++)
        {
            const QJsonObject mark = marks[i].toObject();
            Bookmark bookmark;
            bookmark.record = mark.value("record").toInt(-1);
            bookmark.kind = mark.value("kind").toString();
            bookmark.index = i;
            // a game's end is the next one's start
            if (bookmark.record < 0 || bookmark.kind == "game_end")
            {
                continue;
            }
            // game starts are labelled here (translated); other bookmarks keep their label
            const int game = mark.value("game").toInt();
            bookmark.label = game > 0 && bookmark.kind == "game_start"
                ? tr("Match %1").arg(game) : mark.value("label").toString();
            if (bookmark.label.isEmpty())
            {
                bookmark.label = tr("Bookmark");
            }
            m_bookmarks.append(bookmark);
        }
    }

    while (QLayoutItem* item = m_bookmarkLayout->takeAt(0))
    {
        delete item->widget();
        delete item;
    }
    auto addButton = [this](const QString& text, const QString& tip, int record) {
        QPushButton* button = makePlaybackButton(text, LobbyButton::Kind::Secondary, QString(), m_bookmarkRow,
                                                 LobbyButton::Size::Small);
        button->setToolTip(tip);
        connect(button, &QPushButton::clicked, this, [this, record]() { seekTo(record); });
        m_bookmarkLayout->addWidget(button);
        return button;
    };

    QVector<PlaybackTimeline::Mark> marks;
    if (!m_bookmarks.isEmpty())
    {
        // level with the small buttons (28 px, a 2 px lip)
        m_bookmarkLayout->addWidget(makePlaybackCaption(tr("Jump to:"), 28, 2, m_bookmarkRow));
        addButton(tr("Start"), QString(), 0);
        for (const Bookmark& bookmark : m_bookmarks)
        {
            const QString time = PlaybackTimeText(bookmark.record);
            // the button says where it jumps; only a bookmark of one's own
            // has more to say
            QPushButton* button = addButton(bookmark.label + "  " + time,
                bookmark.kind == "user" ? tr("Right-click to rename or delete this bookmark") : QString(),
                bookmark.record);
            if (bookmark.kind == "user")
            {
                button->setContextMenuPolicy(Qt::CustomContextMenu);
                connect(button, &QWidget::customContextMenuRequested, this, [this, button, bookmark](const QPoint& pos) {
                    QMenu menu(this);
                    QAction* rename = menu.addAction(tr("Rename..."));
                    QAction* remove = menu.addAction(tr("Delete"));
                    QAction* chosen = menu.exec(button->mapToGlobal(pos));
                    // the row is rebuilt after either, deleting this button: leave the lambda first
                    if (chosen == rename)
                    {
                        QTimer::singleShot(0, this, [this, bookmark]() { renameBookmark(bookmark); });
                    }
                    else if (chosen == remove)
                    {
                        QTimer::singleShot(0, this, [this, bookmark]() { deleteBookmark(bookmark); });
                    }
                });
            }
            marks.append({bookmark.record, bookmark.label});
        }
        m_bookmarkLayout->addStretch();
    }
    m_bookmarkScroll->setVisible(!m_bookmarks.isEmpty());
    // Widgets added to a shown row stay hidden until Qt shows them later, and
    // a layout leaves hidden widgets out of its size: show them now so the
    // row measures them (polished, with the style sheet's size).
    for (QWidget* widget : m_bookmarkRow->findChildren<QWidget*>(Qt::FindDirectChildrenOnly))
    {
        widget->show();
    }
    m_bookmarkRow->ensurePolished();
    m_bookmarkLayout->activate();
    m_bookmarkScroll->setFixedHeight(m_bookmarkRow->sizeHint().height() +
        m_bookmarkScroll->horizontalScrollBar()->sizeHint().height());
    if (m_timeline != nullptr)
    {
        m_timeline->setMarks(marks);
    }
    updateTimeline();
    updateNowShowing();
}

void KailleraPlaybackDialog::updateTimeline()
{
    if (m_timeline == nullptr)
    {
        return;
    }

    // Always there, so the card keeps its size: an empty groove until a
    // recording is picked
    const bool playing = n02::isPlaybackActive();
    const bool restarting = m_restartSeekTarget >= 0;

    if (playing || restarting || m_playbackWasActive)
    {
        // a match file's covers its match only
        const int base = timelineBase();
        m_timeline->setTotal(playingMatchFile() ? m_matchSource->end - base : m_playbackTotal);
        if (!m_timeline->isDragging())
        {
            m_timeline->setPosition(playing ? std::max(0, n02::playbackGetCurrentFrame() - base) : 0);
        }
        const int target = restarting ? m_restartSeekTarget : m_seekTarget;
        m_timeline->setSeekTarget(target < 0 ? -1 : std::max(0, target - base));
    }
    else
    {
        // the selected recording: a click starts it from there
        m_timeline->setTotal(selectedRecordingFrames());
        if (!m_timeline->isDragging())
        {
            m_timeline->setPosition(0);
        }
        m_timeline->setSeekTarget(-1);
    }

    const QTreeWidgetItem* match = shownMatch();
    // (a match file's timeline is all its match)
    const bool span = match != nullptr && !playingMatchFile() && selectedMatchFile().isEmpty();
    const int start = span ? match->data(ColumnDate, kStartRole).toInt() : 0;
    m_timeline->setSpan(start, span ? start + match->data(ColumnDate, kLengthRole).toInt() : 0);
    if (matchKey(match) != m_shownMatchKey)
    {
        updateNowShowing();
    }
}

void KailleraPlaybackDialog::onPlaybackPause()
{
    if (!n02::isPlaybackActive()) return;

    // takes effect once the match has started
    if (isMatchStarting() && !m_isPaused)
    {
        m_seekPause = !m_seekPause;
        if (m_seekTarget < 0)
        {
            m_seekTarget = m_matchSource->first;
        }
        updatePlaybackControls();
        return;
    }

    if (!m_isPaused)
    {
        if (CorePauseEmulation())
        {
            m_isPaused = true;
            updatePlaybackControls();
        }
    }
    else
    {
        if (CoreResumeEmulation())
        {
            m_isPaused = false;
            updatePlaybackControls();
        }
    }
}

void KailleraPlaybackDialog::onPlaybackStepForward()
{
    if (!n02::isPlaybackActive() || m_stepping) return;

    // no frame advance on the way to the match, which would show the menus:
    // as pressing Pause does there
    if (isMatchStarting())
    {
        if (!m_isPaused && !m_seekPause) onPlaybackPause();
        return;
    }

    // Pause first if running
    if (!m_isPaused)
    {
        CorePauseEmulation();
        m_isPaused = true;
        updatePlaybackControls();
        return;
    }

    // Use M64CMD_ADVANCE_FRAME for precise single-frame stepping,
    // then nudge with resume+pause to force the display to update.
    m_stepping = true;
    CoreAdvanceFrame();
    QTimer::singleShot(50, this, [this]() {
        CoreResumeEmulation();
        QTimer::singleShot(17, this, [this]() {
            CorePauseEmulation();
            m_stepping = false;
        });
    });
}

void KailleraPlaybackDialog::onPlaybackDelete()
{
    auto* selected = selectedPlaybackItem(m_playbackList);
    auto* session = recordingRow(selected);
    if (!session || !m_btnPBDelete->isEnabled())
        return;

    // Snapshot only the listed files. A scan may replace rows during exec().
    const bool single = selected != session;
    const bool recorded = !session->data(0, kLooseRole).toBool();
    const QString recording = recorded ? session->data(0, kPathRole).toString() : QString();
    const bool damaged = !recorded && !session->childCount();
    QStringList matches;
    int copied = 0;
    int unreadable = 0;
    auto includeMatch = [&](const QTreeWidgetItem* item) {
        matches << item->data(0, kPathRole).toString();
        if (item->data(0, kUnreadableRole).toBool())
            ++unreadable;
        const auto copies = item->data(0, kCopiesRole).toStringList();
        if (!copies.isEmpty())
            ++copied;
        matches << copies;
    };
    if (single || damaged)
        includeMatch(selected);
    else
        for (int i = 0; i < session->childCount(); ++i)
            includeMatch(session->child(i));
    matches.removeDuplicates();
    const int count = single || damaged ? 1 : session->childCount();
    const QSet<QString> pathsToCheck(matches.begin(), matches.end());
    bool shared = false;
    for (int i = 0; i < m_playbackList->topLevelItemCount() && !shared; ++i)
    {
        const auto* other = m_playbackList->topLevelItem(i);
        if (other == session)
            continue;
        for (int j = 0; j < other->childCount() && !shared; ++j)
        {
            auto* item = other->child(j);
            shared = pathsToCheck.contains(item->data(0, kPathRole).toString());
            const auto copies = item->data(0, kCopiesRole).toStringList();
            for (const auto& copy : copies)
                shared |= pathsToCheck.contains(copy);
        }
    }

    QDialog dialog(this);
    const QString title = single || damaged ? tr("Delete Match") : tr("Delete Session");
    dialog.setWindowTitle(title);
    dialog.setMinimumWidth(520);
    auto* layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(makePlaybackDialogHeader(new PlaybackBadge(QStringLiteral(":/icons/white/svg/delete-bin-line.svg"), nullptr),
        title, tr("%1  ·  %2").arg(session->text(ColumnPlayers), session->text(ColumnDate)), &dialog));
    layout->addWidget(makePlaybackRule(&dialog));
    auto* body = new QVBoxLayout();
    body->setContentsMargins(18, 16, 18, 16);
    body->setSpacing(12);
    layout->addLayout(body);
    body->addWidget(makePlaybackFieldLabel(tr("Move to Trash"), &dialog));

    auto* recordingBox = new QCheckBox(&dialog);
    auto* matchesBox = new QCheckBox(&dialog);
    const bool choice = recorded && !single && !matches.isEmpty();
    QHash<QString, QFileInfo> snapshots;
    auto option = [&](QCheckBox* box, const QString& label, const QStringList& paths) {
        if (paths.isEmpty())
        {
            box->hide();
            return;
        }
        qint64 size = 0;
        for (const auto& path : paths)
        {
            QFileInfo file(path);
            if (!file.isFile() || file.isSymLink())
            {
                QMessageBox warning(QMessageBox::Warning, title,
                    file.isSymLink() ? tr("This file is a symbolic link. Nothing was moved.")
                                     : tr("This file is missing. Refresh the list before deleting."),
                    QMessageBox::Ok, this);
                warning.setTextFormat(Qt::PlainText);
                warning.setInformativeText(QDir::toNativeSeparators(path));
                warning.exec();
                return;
            }
            size += file.size();
            file.lastModified();
            snapshots.insert(path, file);
        }
        box->setText(tr("%1  ·  %2").arg(label, QLocale().formattedDataSize(size)));
        box->setToolTip(plainToolTip(paths.join(QLatin1Char('\n'))));
        if (choice)
            body->addWidget(box);
        else
        {
            box->setChecked(true);
            box->hide();
            auto* detail = new QLabel(box->text(), &dialog);
            detail->setToolTip(box->toolTip());
            body->addWidget(detail);
        }
    };
    const QStringList recordings = recorded && !single ? QStringList{recording} : QStringList{};
    option(recordingBox, tr("Session recording (.krec)"), recordings);
    QString matchLabel = count == 1 ? tr("1 match replay (.rmgr)") : tr("%1 match replays (.rmgr)").arg(count);
    if (unreadable)
        matchLabel = count == 1 ? tr("1 unreadable file (.rmgr)") : tr("%1 match files (.rmgr), %2 unreadable").arg(count).arg(unreadable);
    option(matchesBox, matchLabel, matches);
    if (copied)
    {
        const int extra = matches.size() - count;
        auto* copies = new QLabel(extra == 1
            ? tr("Includes one extra copy (%1 files total).").arg(matches.size())
            : tr("Includes %1 extra copies of %2 match replays (%3 files total).").arg(extra).arg(copied).arg(matches.size()), &dialog);
        copies->setWordWrap(true);
        copies->setToolTip(matchesBox->toolTip());
        body->addWidget(copies);
    }
    if (shared)
    {
        auto* warning = new QLabel(tr("Another session uses these match files. Moving them removes them from both sessions."), &dialog);
        warning->setWordWrap(true);
        body->addWidget(warning);
    }
    if (snapshots.isEmpty() || snapshots.size() != recordings.size() + matches.size())
        return;
    if (single || damaged)
    {
        auto* file = new QLabel(&dialog);
        file->setTextFormat(Qt::PlainText);
        file->setWordWrap(true);
        file->setText(QFileInfo(matches.first()).fileName());
        body->addWidget(file);
    }
    auto* note = new QLabel(&dialog);
    note->setTextFormat(Qt::PlainText);
    note->setWordWrap(true);
    note->setMinimumHeight(42);
    body->addWidget(note);
    layout->addWidget(makePlaybackRule(&dialog));
    auto* footer = new QHBoxLayout();
    footer->setContentsMargins(18, 12, 18, 14);
    footer->setSpacing(10);
    auto* cancel = makePlaybackButton(tr("Cancel"), LobbyButton::Kind::Secondary, {}, &dialog);
    auto* trash = makePlaybackButton(tr("Move to Trash"), LobbyButton::Kind::Danger, {}, &dialog);
    trash->setAutoDefault(false);
    cancel->setDefault(true);
    cancel->setFocus();
    footer->addStretch();
    footer->addWidget(cancel);
    footer->addWidget(trash);
    layout->addLayout(footer);
    const bool rebuild = recorded && QFileInfo(session->data(0, kRomRole).toString()).isFile();
    auto explain = [=]() {
        const bool rec = recordingBox->isChecked();
        const bool files = matchesBox->isChecked();
        trash->setEnabled(rec || files);
        if (!rec && !files)
            note->setText(tr("Choose which files to move to the Trash."));
        else if (rec && files)
            note->setText(tr("The session recording and all listed match replays will move to the Trash."));
        else if (rec)
            note->setText(matches.isEmpty() ? tr("This is the only recording listed for this session.")
                : tr("The match files will stay listed. This version needs the session recording to play them."));
        else if (recorded)
            note->setText(rebuild ? tr("The session recording stays playable. You can build the match replays again.")
                                  : tr("The session recording stays playable."));
        else
            note->setText(tr("Only the selected match files will move to the Trash. The folder stays in place."));
    };
    connect(recordingBox, &QCheckBox::toggled, &dialog, explain);
    connect(matchesBox, &QCheckBox::toggled, &dialog, explain);
    connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
    connect(trash, &QPushButton::clicked, &dialog, &QDialog::accept);
    explain();
    if (dialog.exec() != QDialog::Accepted)
        return;

    QStringList paths, failed, changed;
    if (recordingBox->isChecked())
        paths << recordings;
    if (matchesBox->isChecked())
        paths << matches;
    auto unchanged = [&](const QString& path) {
        const QFileInfo now(path);
        const auto before = snapshots.value(path);
        return now.isFile() && !now.isSymLink() && now.size() == before.size() && now.lastModified() == before.lastModified();
    };
    for (const auto& path : paths)
    {
        if (!unchanged(path))
            changed << path;
        else if (!QFile::moveToTrash(path))
            failed << path;
    }
    if (!failed.isEmpty())
    {
        QMessageBox warning(QMessageBox::Warning, title,
            tr("%1 file(s) could not be moved to the Trash. Permanently deleting them cannot be undone.").arg(failed.size()),
            QMessageBox::Cancel, this);
        warning.setDetailedText(failed.join(QLatin1Char('\n')));
        auto* erase = warning.addButton(tr("Delete Permanently"), QMessageBox::DestructiveRole);
        warning.setDefaultButton(QMessageBox::Cancel);
        warning.exec();
        if (warning.clickedButton() == erase)
            for (const auto& path : failed)
                if (!unchanged(path) || !QFile::remove(path))
                    changed << path;
    }
    if (!changed.isEmpty())
        QMessageBox::warning(this, title, tr("%1 file(s) changed, went missing or could not be removed.").arg(changed.size()));
    m_refreshView = m_playbackList->saveView();
    m_refreshView->selected = single ? recording : QString();
    populatePlaybackList();
}

void KailleraPlaybackDialog::onPlaybackRefresh()
{
    m_refreshView = m_playbackList->saveView();
    populatePlaybackList();
}

void KailleraPlaybackDialog::showSelectedFile()
{
    const auto* entry = selectedPlaybackItem(m_playbackList);
    if (!entry || (!entry->parent() && entry->data(0, kLooseRole).toBool() && entry->text(ColumnFile).isEmpty()))
    {
        onPlaybackOpenFolder();
        return;
    }
    const QFileInfo file(entry->data(0, kPathRole).toString());
    if (!file.isFile())
    {
        QMessageBox::warning(this, tr("Show File"), tr("This file is no longer available. Refresh the list and try again."));
        return;
    }
    const QString path = file.absoluteFilePath();
    auto openParent = [this, file]() {
        if (!QDesktopServices::openUrl(QUrl::fromLocalFile(file.absolutePath())))
            QMessageBox::warning(this, tr("Show File"), tr("Could not open the folder containing this file."));
    };
#if defined(Q_OS_WIN)
    if (QProcess::startDetached(QStringLiteral("explorer.exe"), {QStringLiteral("/select,"), QDir::toNativeSeparators(path)}))
        return;
#elif defined(Q_OS_MACOS)
    if (QProcess::startDetached(QStringLiteral("/usr/bin/open"), {QStringLiteral("-R"), path}))
        return;
#elif defined(Q_OS_LINUX)
    auto call = QDBusMessage::createMethodCall(QStringLiteral("org.freedesktop.FileManager1"),
        QStringLiteral("/org/freedesktop/FileManager1"), QStringLiteral("org.freedesktop.FileManager1"),
        QStringLiteral("ShowItems"));
    call << QStringList{QUrl::fromLocalFile(path).toString(QUrl::FullyEncoded)} << QString();
    auto* watcher = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(call, 3000), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [openParent](QDBusPendingCallWatcher* reply) {
        reply->deleteLater();
        if (reply->isError())
            openParent();
    });
    return;
#endif
    openParent();
}

void KailleraPlaybackDialog::onPlaybackOpenFolder()
{
    const auto* session = recordingRow(selectedPlaybackItem(m_playbackList));
    const bool loose = session && session->data(0, kLooseRole).toBool();
    const QString recordsPath = loose ? session->data(0, kPathRole).toString() : getKailleraRecordsDirectory();
    if (!loose)
        QDir().mkpath(recordsPath);
    if (!QDir(recordsPath).exists())
    {
        QMessageBox::warning(this, tr("Open Folder"), tr("This folder is no longer available."));
        return;
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(QDir(recordsPath).absolutePath()));
}

void KailleraPlaybackDialog::onPlaybackExport()
{
    if (m_exportProcess != nullptr)
    {
        return;
    }

    if (CoreIsEmulationRunning() || n02::isPlaybackActive())
    {
        QMessageBox::information(this,
                                 "Export MP4",
                                 "Stop playback before exporting a recording.");
        return;
    }

    QString recordingPath;
    int totalFrames = 0;
    const QString gameName = getSelectedRecordingGameName(&recordingPath, &totalFrames);
    if (recordingPath.isEmpty())
    {
        QMessageBox::information(this, "Export MP4", "Select a recording to export first.");
        return;
    }

    if (gameName.isEmpty())
    {
        QMessageBox::warning(this, "Export MP4", "Failed to read the selected recording.");
        return;
    }

    auto* mainWindow = qobject_cast<UserInterface::MainWindow*>(parentWidget());
    if (mainWindow == nullptr)
    {
        QMessageBox::warning(this, "Export MP4", "Unable to resolve the current ROM directory.");
        return;
    }

    const QString romPath = mainWindow->ResolveKailleraRomByName(gameName);
    if (romPath.isEmpty())
    {
        QMessageBox::warning(this,
                             "Export MP4",
                             "Could not find a ROM for:\n" + gameName +
                             "\n\nMake sure the ROM is in the selected ROM directory and the ROM list is refreshed.");
        return;
    }

    const QFileInfo recordingFileInfo(recordingPath);
    QString defaultOutputPath = QDir::toNativeSeparators(
        recordingFileInfo.absoluteDir().filePath(recordingFileInfo.completeBaseName() + ".mp4"));
    // the export window's heading: who played, and the game as the list names it
    QString recordingTitle = gameName;
    if (const QTreeWidgetItem* item = itemForRecording(recordingPath))
    {
        recordingTitle = QStringLiteral("%1  ·  %2").arg(item->text(ColumnPlayers), item->text(ColumnGame));
    }
    ExportSettings exportSettings;
    if (const auto* entry = selectedPlaybackItem(m_playbackList))
    {
        const auto append = [&](const QTreeWidgetItem* match) {
            if (match->data(0, kUnreadableRole).toBool())
                return;
            if (!match->data(0, kStartRole).isValid())
            {
                exportSettings.leftOut++;
                return;
            }
            const auto* session = match->parent();
            const int index = match->data(0, kEntryRole).toInt() - 1;
            const int start = match->data(0, kStartRole).toInt();
            qint64 end = std::min<qint64>(totalFrames, qint64(start) + match->data(0, kLengthRole).toInt() + kMatchTailRecords);
            // up to the next match that has a position
            for (int next = index + 1; next < session->childCount(); ++next)
            {
                if (session->child(next)->data(0, kStartRole).isValid())
                {
                    end = std::min(end, session->child(next)->data(0, kStartRole).toLongLong());
                    break;
                }
            }
            // The first match input still displays the stage selection
            // screen. Cut picture and sound together at the following read.
            const int first = end - start > 1 ? start + 1 : start;
            exportSettings.matches.append({index + 1, first, int(end - first)});
        };
        exportSettings.singleMatch = entry->parent() != nullptr;
        if (exportSettings.singleMatch)
        {
            append(entry);
            if (exportSettings.matches.isEmpty())
                return;
            defaultOutputPath.chop(4);
            defaultOutputPath += tr(" - Match %1.mp4").arg(exportSettings.matches.first().number);
        }
        else
            for (int i = 0; i < entry->childCount(); ++i)
                append(entry->child(i));
    }
    if (!promptForExportSettings(defaultOutputPath, recordingTitle, gameName, exportSettings))
    {
        return;
    }

    const QString ffmpegPath = resolveExportFfmpegPath();
    if (ffmpegPath.isEmpty())
    {
        return;
    }

    startExportProcess(recordingPath, romPath, exportSettings, ffmpegPath, totalFrames);
}

void KailleraPlaybackDialog::updateBuildAction(QTreeWidgetItem* session)
{
    const QString path = session->data(0, kPathRole).toString();
    const QString game = session->data(0, kRomNameRole).toString();
    QString action, label, reason, rom;
    const auto job = m_replayExports->status(path);
    if (job.state == ReplayBuildQueue::Waiting || job.state == ReplayBuildQueue::Building)
    {
        label = job.state == ReplayBuildQueue::Waiting ? tr("Waiting")
              : job.percent < 0 ? tr("Building…") : tr("Building… %1%").arg(job.percent);
        action = tr("Cancel");
    }
    else if (session->data(0, kScanningRole).toBool())
        label = tr("Finding matches…");
    else if (job.state == ReplayBuildQueue::Finished && !ReplayMatchScanner::isAvailable())
    {
        label = tr("Replays built");
        reason = tr("This build can save match files but cannot list them.");
    }
    else if (!session->data(0, kLooseRole).toBool()
             && CoreSettingsGetBoolValue(SettingsID::Replay_MatchRecordingEnabled))
    {
        resolveRom(game);
        rom = m_buildRoms.value(game);
        if (rom.isNull() && !session->childCount())
            label = tr("ROM needed: %1").arg(game);
        else if (!rom.isEmpty())
        {
            action = tr("Build Replays");
            if (job.state == ReplayBuildQueue::Failed)
            {
                label = session->childCount() ? tr("Build incomplete") : tr("Build failed");
                action = tr("Retry");
                reason = job.reason;
            }
            else if (job.state == ReplayBuildQueue::Finished && !session->childCount())
            {
                label = tr("No matches linked");
                reason = tr("No match files are linked to this recording. You can try building them again.");
                action = tr("Retry");
            }
            else if (job.state == ReplayBuildQueue::NoGames && !session->childCount())
            {
                action.clear();
                label = tr("No matches found");
                reason = tr("No matches were found in this recording.");
            }
            else if (job.state == ReplayBuildQueue::Canceled)
                label = tr("Canceled");
            else if (session->childCount())
                action.clear(); // it has its replays
        }
    }
    session->setData(0, kBuildLabelRole, label);
    session->setData(0, kBuildActionRole, action);
    session->setData(0, kBuildReasonRole, reason);
    session->setData(0, kRomRole, rom);
    static_cast<PlaybackItem*>(session)->updateDescription();
}

void KailleraPlaybackDialog::resolveRom(const QString& game)
{
    // Resolve each distinct ROM at most once per refresh. A name alone
    // is insufficient evidence that this ROM can produce match files.
    if (m_buildRoms.contains(game))
        return;
    auto* main = qobject_cast<UserInterface::MainWindow*>(parentWidget());
    const QString found = main && !game.isEmpty() ? main->ResolveKailleraRomByName(game) : QString();
    if (found.isEmpty() || !QFileInfo(found).isFile())
    {
        m_buildRoms.insert(game, QString());
        return;
    }
    CoreRomSettings settings;
    std::string name;
    if (CoreGetCachedRomHeaderAndSettings(std::filesystem::path(found.toStdU16String()), nullptr, nullptr, nullptr,
                                          &settings))
    {
        name = CoreGetRecordableRomName(settings.MD5);
        m_recordableNames.insert(game, QString::fromStdString(name));
    }
    m_buildRoms.insert(game, name.empty() ? QStringLiteral("") : found);
}

void KailleraPlaybackDialog::buildReplays(QTreeWidgetItem* session)
{
    if (!session || session->parent() || session->data(0, kLooseRole).toBool())
        return;
    const QString path = session->data(0, kPathRole).toString();
    const auto state = m_replayExports->status(path).state;
    if (state == ReplayBuildQueue::Building || state == ReplayBuildQueue::Waiting)
    {
        m_replayExports->cancel(path);
        return;
    }
    const QString rom = session->data(0, kRomRole).toString();
    if (rom.isEmpty() || session->data(0, kBuildActionRole).toString().isEmpty())
        return;
    if (!QFileInfo(path).isFile() || !QFileInfo(rom).isFile())
    {
        QMessageBox::warning(this, tr("Build Replays"), tr("The recording or ROM has moved. Refresh the list and try again."));
        return;
    }
    m_replayExports->add(path, rom);
}

void KailleraPlaybackDialog::onExportProcessOutput()
{
    if (m_exportProcess == nullptr)
    {
        return;
    }

    processExportOutputText(QString::fromLocal8Bit(m_exportProcess->readAll()));
    updateExportProgressDialog();
}

void KailleraPlaybackDialog::onExportProcessFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    onExportProcessOutput();
    processExportOutputText(QString(), true);
    updateExportProgressDialog();

    const bool canceled = m_exportCanceled;
    const QString outputPath = m_exportOutputPath;
    const QString incomplete = m_exportIncomplete;
    const QString logSummary = summarizeExportLog(m_exportLog);

    resetExportUi();

    if (canceled)
    {
        QMessageBox::information(this, tr("Export MP4"), m_exportVideoCount > 1
            ? tr("Export canceled. Any finished videos were kept.") : tr("Export canceled."));
        return;
    }

    if (exitStatus == QProcess::NormalExit && exitCode == 0)
    {
        showExportFinishedDialog(outputPath, incomplete);
        return;
    }

    QString message = m_exportVideoCount > 1 ? tr("Export failed. Any finished videos were kept.") : tr("Export failed.");
    if (m_exportLog.contains("No space left on device", Qt::CaseInsensitive) ||
        m_exportLog.contains("not enough space on the disk", Qt::CaseInsensitive))
    {
        message += tr("\n\nThe export drive is full. Free some space or choose a different drive.");
    }
    else if (!logSummary.isEmpty())
    {
        message += "\n\n" + logSummary;
    }

    QMessageBox::warning(this, "Export MP4", message);
}

void KailleraPlaybackDialog::processExportOutputText(const QString& text, bool finalizePartialLine)
{
    QString normalizedText = text;
    normalizedText.replace('\r', '\n');
    if (!normalizedText.isEmpty())
    {
        m_exportLog += normalizedText;
        m_exportPendingOutput += normalizedText;
    }

    for (;;)
    {
        const int newlineIndex = m_exportPendingOutput.indexOf('\n');
        if (newlineIndex < 0)
        {
            break;
        }

        const QString line = m_exportPendingOutput.left(newlineIndex);
        m_exportPendingOutput.remove(0, newlineIndex + 1);
        processExportOutputLine(line);
    }

    if (finalizePartialLine && !m_exportPendingOutput.trimmed().isEmpty())
    {
        processExportOutputLine(m_exportPendingOutput);
        m_exportPendingOutput.clear();
    }
}

void KailleraPlaybackDialog::processExportOutputLine(const QString& rawLine)
{
    const QString line = rawLine.trimmed();
    if (line.isEmpty() || isExportNoiseLine(line))
    {
        return;
    }

    static const QRegularExpression matchProgress(R"(^Match progress: (\d+) (\d+) (\d+) ([01]) (\d+) (\d+)$)");
    const auto progress = matchProgress.match(line);
    if (progress.hasMatch())
    {
        m_exportCapturedFrames = progress.captured(5).toInt();
        m_exportTotalFrames = progress.captured(6).toInt();
        if (progress.captured(4) == "0")
            m_matchExportPhase = tr("Getting to match %1…").arg(progress.captured(1));
        else if (progress.captured(3) == "1")
            m_matchExportPhase = tr("Writing match %1…").arg(progress.captured(1));
        else
            m_matchExportPhase = tr("Writing match %1 of %2…").arg(progress.captured(2), progress.captured(3));
        m_exportStatusLine.clear();
        return;
    }

    static const QRegularExpression progressWithTotalRegex("^Captured\\s+(\\d+)\\s*/\\s*(\\d+)\\s+frames\\.\\.\\.$");
    static const QRegularExpression progressWithoutTotalRegex("^Captured\\s+(\\d+)\\s+frames\\.\\.\\.$");

    const QRegularExpressionMatch totalMatch = progressWithTotalRegex.match(line);
    if (totalMatch.hasMatch())
    {
        m_exportCapturedFrames = totalMatch.captured(1).toInt();
        m_exportTotalFrames = std::max(m_exportTotalFrames, totalMatch.captured(2).toInt());
        m_exportStatusLine = "Capturing frames...";
        return;
    }

    const QRegularExpressionMatch partialMatch = progressWithoutTotalRegex.match(line);
    if (partialMatch.hasMatch())
    {
        m_exportCapturedFrames = std::max(m_exportCapturedFrames, partialMatch.captured(1).toInt());
        m_exportStatusLine = "Capturing frames...";
        return;
    }

    if (line.startsWith("Using FFmpeg video encoder: "))
    {
        m_exportVideoEncoder = normalizeStatusLine(line.mid(QString("Using FFmpeg video encoder: ").size()));
        return;
    }

    static const QRegularExpression incompleteRegex("^Replay export incomplete: (\\d+) of (\\d+) inputs$");
    const QRegularExpressionMatch incompleteMatch = incompleteRegex.match(line);
    if (incompleteMatch.hasMatch())
    {
        m_exportIncomplete = tr("The game stopped reading its controllers after %1 of %2 inputs, so the video "
                                "ends there. The replay probably didn't play as the match did.")
                                 .arg(QLocale().toString(incompleteMatch.captured(1).toInt()),
                                      QLocale().toString(incompleteMatch.captured(2).toInt()));
        return;
    }

    if (line.startsWith("Replay export finished: "))
    {
        m_exportStatusLine = "Finalizing MP4...";
        return;
    }

    m_exportStatusLine = normalizeStatusLine(line);
}

double KailleraPlaybackDialog::estimateExportFinalizeSeconds() const
{
    if (!m_exportElapsedTimer.isValid())
    {
        return kExportMinFinalizeSeconds;
    }

    const double elapsedSeconds =
        static_cast<double>(m_exportElapsedTimer.elapsed()) / 1000.0;

    return std::clamp(elapsedSeconds * kExportFinalizeEstimateRatio,
                      kExportMinFinalizeSeconds,
                      kExportMaxFinalizeSeconds);
}

bool KailleraPlaybackDialog::isExportCaptureComplete() const
{
    return m_exportTotalFrames > 0 && m_exportCapturedFrames >= m_exportTotalFrames;
}

bool KailleraPlaybackDialog::isExportFinalizing() const
{
    return isExportCaptureComplete()
        && m_exportProcess != nullptr
        && m_exportProcess->state() != QProcess::NotRunning;
}

double KailleraPlaybackDialog::exportProgressFraction() const
{
    if (m_exportProcess != nullptr && m_exportProcess->state() == QProcess::NotRunning)
    {
        return 1.0;
    }

    if (m_exportTotalFrames <= 0)
    {
        return 0.0;
    }

    const int boundedFrames = std::clamp(m_exportCapturedFrames, 0, m_exportTotalFrames);
    const double captureFraction =
        static_cast<double>(boundedFrames) / static_cast<double>(m_exportTotalFrames);

    if (!isExportFinalizing() || m_exportCaptureCompleteElapsedMs < 0)
    {
        return std::clamp(captureFraction * kExportCapturePhaseFraction, 0.0, 1.0);
    }

    const qint64 finalizingElapsedMs =
        std::max<qint64>(0, m_exportElapsedTimer.elapsed() - m_exportCaptureCompleteElapsedMs);
    const double finalizeFraction = std::clamp(
        static_cast<double>(finalizingElapsedMs) / (estimateExportFinalizeSeconds() * 1000.0),
        0.0,
        1.0);

    const double finalizingRange = kExportFinalizingMaxFraction - kExportCapturePhaseFraction;
    return kExportCapturePhaseFraction + finalizingRange * finalizeFraction;
}

QString KailleraPlaybackDialog::buildExportProgressSummary() const
{
    QStringList lines;
    lines << (m_matchExportPhase.isEmpty() ? tr("Exporting recording to MP4...") : m_matchExportPhase) << "";

    const double elapsedSeconds = m_exportElapsedTimer.isValid()
        ? static_cast<double>(m_exportElapsedTimer.elapsed()) / 1000.0
        : 0.0;

    if (m_exportTotalFrames > 0)
    {
        const int boundedFrames = std::clamp(m_exportCapturedFrames, 0, m_exportTotalFrames);
        const double percent = exportProgressFraction() * 100.0;
        lines << (m_matchExportPhase.isEmpty() ? tr("Progress: %1 / %2 frames (%3%)")
                                               : tr("Progress: %1 / %2 inputs (%3%)"))
                     .arg(boundedFrames)
                     .arg(m_exportTotalFrames)
                     .arg(QString::number(percent, 'f', 1));
    }
    else if (m_exportCapturedFrames > 0)
    {
        lines << QString("Progress: %1 frames").arg(m_exportCapturedFrames);
    }
    else
    {
        lines << "Progress: starting...";
    }

    lines << QString("Elapsed: %1").arg(formatExportDuration(elapsedSeconds));

    if (elapsedSeconds >= 0.25 && m_exportCapturedFrames > 0)
    {
        const double exportFps = static_cast<double>(m_exportCapturedFrames) / elapsedSeconds;
        const double realtimeMultiplier = exportFps / 60.0;
        lines << QString("Actual rate: %1 fps (%2x realtime)")
                     .arg(QString::number(exportFps, 'f', 1))
                     .arg(QString::number(realtimeMultiplier, 'f', 2));

        if (isExportFinalizing())
        {
            const double finalizeSeconds = estimateExportFinalizeSeconds();
            const double finalizingElapsedSeconds =
                std::max(0.0,
                         elapsedSeconds -
                             (static_cast<double>(m_exportCaptureCompleteElapsedMs) / 1000.0));
            const double etaSeconds = std::max(0.0, finalizeSeconds - finalizingElapsedSeconds);
            lines << QString("ETA: %1").arg(formatExportDuration(etaSeconds));
        }
        else if (m_exportTotalFrames > 0 && m_exportCapturedFrames < m_exportTotalFrames)
        {
            const double remainingFrames = static_cast<double>(m_exportTotalFrames - m_exportCapturedFrames);
            const double etaSeconds = (remainingFrames / exportFps) + estimateExportFinalizeSeconds();
            lines << QString("ETA: %1").arg(formatExportDuration(etaSeconds));
        }
        else if (m_exportTotalFrames > 0)
        {
            lines << QString("ETA: %1").arg(formatExportDuration(estimateExportFinalizeSeconds()));
        }
        else
        {
            lines << "ETA: calculating...";
        }
    }
    else
    {
        lines << "Actual rate: measuring...";
        lines << "ETA: calculating...";
    }

    if (!m_exportVideoEncoder.isEmpty())
    {
        lines << "Encoder: " + m_exportVideoEncoder;
    }

    QString statusLine = m_exportStatusLine;
    if (isExportFinalizing() && (statusLine.isEmpty() || statusLine == "Capturing frames..."))
    {
        statusLine = "Finalizing MP4...";
    }

    if (!statusLine.isEmpty())
    {
        lines << "Status: " + statusLine;
    }
    else
    {
        lines << "Status: Working...";
    }

    return lines.join('\n');
}

void KailleraPlaybackDialog::updateExportProgressDialog()
{
    if (m_exportProgressDialog == nullptr)
    {
        return;
    }

    if (m_exportCaptureCompleteElapsedMs < 0 && isExportCaptureComplete() && m_exportElapsedTimer.isValid())
    {
        m_exportCaptureCompleteElapsedMs = m_exportElapsedTimer.elapsed();
    }

    if (m_exportTotalFrames > 0)
    {
        const int boundedValue = static_cast<int>(std::llround(
            exportProgressFraction() * static_cast<double>(m_exportTotalFrames)));
        if (m_exportProgressDialog->maximum() != m_exportTotalFrames)
        {
            m_exportProgressDialog->setRange(0, m_exportTotalFrames);
        }
        if (m_exportProgressDialog->value() != boundedValue)
        {
            m_exportProgressDialog->setValue(boundedValue);
            // Modal setValue processes events, including worker completion.
            if (!m_exportProgressDialog)
                return;
        }
    }
    else if (m_exportProgressDialog->maximum() != 0)
    {
        m_exportProgressDialog->setRange(0, 0);
    }

    const QString summary = exportSummaryHtml(buildExportProgressSummary());
    if (m_exportProgressDialog->labelText() != summary)
    {
        m_exportProgressDialog->setLabelText(summary);
    }
}

#endif // NETPLAY
