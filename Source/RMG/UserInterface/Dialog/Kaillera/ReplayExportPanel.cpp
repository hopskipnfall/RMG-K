/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 * Copyright (C) 2020 Rosalie Wanders <rosalie@mailbox.org>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 3.
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "ReplayExportPanel.hpp"

#ifdef NETPLAY

#include <RMG-Core/Directories.hpp>

#include "UserInterface/Dialog/Lobby/LobbyTheme.hpp"
#include "UserInterface/Dialog/Lobby/LobbyWidgets.hpp"

#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QProgressBar>
#include <QRegularExpression>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>

namespace LobbyTheme = UserInterface::Dialog::LobbyTheme;
using UserInterface::Dialog::ElidedLabel;
using UserInterface::Dialog::LobbyButton;

static constexpr int kMaxHistory = 20;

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

ReplayExportPanel::ReplayExportPanel(QWidget* parent) : QFrame(parent)
{
    setObjectName("ReplayExportPanel");
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(14, 10, 14, 10);
    layout->setSpacing(8);

    auto* statusRow = new QHBoxLayout();
    statusRow->setSpacing(10);
    m_statusLabel = new ElidedLabel(LobbyTheme::Role::Ink, this);
    m_statusLabel->setFont(LobbyTheme::uiFont(12, QFont::DemiBold));
    statusRow->addWidget(m_statusLabel, 1);
    m_queueLabel = new QLabel(this);
    m_queueLabel->setFont(LobbyTheme::uiFont(11));
    m_queueLabel->setProperty("role", "muted");
    statusRow->addWidget(m_queueLabel);

    auto makeButton = [this](const QString& text) {
        auto* button = new LobbyButton(text, LobbyButton::Kind::Secondary, this);
        button->setAppChrome(true);
        button->setButtonSize(LobbyButton::Size::Small);
        return button;
    };
    m_cancelButton = makeButton(tr("Cancel"));
    connect(m_cancelButton, &QPushButton::clicked, this, &ReplayExportPanel::cancelAll);
    statusRow->addWidget(m_cancelButton);
    auto* openButton = makeButton(tr("Open Match Replays"));
    openButton->setToolTip(tr("Open the folder that match replays are saved in"));
    connect(openButton, &QPushButton::clicked, this, []() {
        QDir().mkpath(replaysDirectory());
        QDesktopServices::openUrl(QUrl::fromLocalFile(replaysDirectory()));
    });
    statusRow->addWidget(openButton);
    layout->addLayout(statusRow);

    m_progressBar = new QProgressBar(this);
    m_progressBar->setFixedHeight(18);
    layout->addWidget(m_progressBar);

    m_history = new QListWidget(this);
    m_history->setFrameShape(QFrame::NoFrame);
    m_history->setSelectionMode(QAbstractItemView::NoSelection);
    m_history->setFocusPolicy(Qt::NoFocus);
    m_history->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_history->setFixedHeight(72);
    m_history->hide();
    layout->addWidget(m_history);

    hide();
}

ReplayExportPanel::~ReplayExportPanel()
{
    if (m_process != nullptr)
    {
        m_process->disconnect(this);
        m_process->kill();
        m_process->waitForFinished(1000);
    }
}

void ReplayExportPanel::add(const QString& krecPath, const QString& romPath)
{
    const bool queued = (m_process != nullptr && m_current.krecPath == krecPath) ||
        std::any_of(m_queue.cbegin(), m_queue.cend(),
                    [&krecPath](const Export& item) { return item.krecPath == krecPath; });
    if (!queued)
    {
        m_queue.append({krecPath, romPath});
    }
    show();
    if (m_process == nullptr)
    {
        startNext();
    }
    updateLabels();
}

void ReplayExportPanel::setRecordedStarts(std::function<QList<qint64>(const QString&)> starts)
{
    m_recordedStarts = std::move(starts);
}

void ReplayExportPanel::startNext()
{
    if (m_process != nullptr || m_queue.isEmpty())
    {
        updateLabels();
        return;
    }

    m_current = m_queue.takeFirst();
    m_pendingOutput.clear();
    m_error.clear();
    m_incomplete = false;
    m_written = 0;
    m_alreadyThere = 0;
    m_progressBar->setRange(0, 0);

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
    connect(m_process, &QProcess::readyRead, this, &ReplayExportPanel::onOutput);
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
                finish(m_error.isEmpty() ? tr("the export stopped unexpectedly") : m_error);
            });
    updateLabels();
    m_process->start();
}

void ReplayExportPanel::cancelAll()
{
    m_queue.clear();
    if (m_process != nullptr)
    {
        m_process->disconnect(this);
        m_process->kill();
        finish(tr("canceled"));
    }
}

void ReplayExportPanel::onOutput()
{
    m_pendingOutput += QString::fromUtf8(m_process->readAll());
    for (qsizetype end; (end = m_pendingOutput.indexOf('\n')) >= 0;)
    {
        readLine(m_pendingOutput.left(end).trimmed());
        m_pendingOutput.remove(0, end + 1);
    }
}

// What RunRmgrExportFromCommandLine prints.
void ReplayExportPanel::readLine(const QString& line)
{
    static const QRegularExpression progress("^Captured (\\d+) / (\\d+) frames");
    static const QRegularExpression matches("^Replay export matches: (\\d+) new, (\\d+) already there$");
    static const QString failed = QStringLiteral("Replay export failed: ");

    if (const auto match = progress.match(line); match.hasMatch())
    {
        m_progressBar->setRange(0, std::max(1, match.captured(2).toInt()));
        m_progressBar->setValue(match.captured(1).toInt());
    }
    else if (const auto match = matches.match(line); match.hasMatch())
    {
        m_written = match.captured(1).toInt();
        m_alreadyThere = match.captured(2).toInt();
    }
    else if (line.startsWith(QStringLiteral("Replay export incomplete: ")))
    {
        m_incomplete = true;
    }
    else if (line.startsWith(failed))
    {
        m_error = line.mid(failed.size());
    }
}

void ReplayExportPanel::finish(const QString& problem)
{
    m_process->deleteLater();
    m_process = nullptr;

    if (!problem.isEmpty())
    {
        log("error-warning-line", m_current.krecPath, problem);
    }
    else
    {
        QStringList parts;
        if (m_written > 0)
        {
            parts << (m_written == 1 ? tr("1 match saved") : tr("%1 matches saved").arg(m_written));
        }
        if (m_alreadyThere > 0)
        {
            parts << tr("%1 already there").arg(m_alreadyThere);
        }
        if (parts.isEmpty())
        {
            // older versions didn't put the save in the recording, and without its
            // unlocked characters the inputs lead somewhere else in the menus
            parts << tr("no matches found (it may lack the save data it was played with)");
        }
        if (m_incomplete)
        {
            parts << tr("ended early, so it probably didn't play as the match did");
        }
        const bool good = !m_incomplete && m_written + m_alreadyThere > 0;
        log(good ? "check-line" : "error-warning-line", m_current.krecPath, parts.join(QStringLiteral(", ")));
    }
    // a canceled or failed export may have written some too
    emit exported();
    startNext();
}

void ReplayExportPanel::log(const char* icon, const QString& krecPath, const QString& text)
{
    const QString line = QStringLiteral("%1: %2").arg(QFileInfo(krecPath).fileName(), text);
    const QString theme = LobbyTheme::appIsDark() ? QStringLiteral("white") : QStringLiteral("black");
    auto* item = new QListWidgetItem(
        QIcon(QStringLiteral(":/icons/%1/svg/%2.svg").arg(theme, QLatin1String(icon))), line, m_history);
    item->setToolTip(line.toHtmlEscaped());
    while (m_history->count() > kMaxHistory)
    {
        delete m_history->takeItem(0);
    }
    m_history->show();
    m_history->scrollToBottom();
}

void ReplayExportPanel::updateLabels()
{
    const bool running = m_process != nullptr;
    m_statusLabel->setText(running ? tr("Exporting %1").arg(QFileInfo(m_current.krecPath).fileName())
                                   : tr("Exports finished"));
    m_queueLabel->setText(tr("%1 more queued").arg(m_queue.size()));
    m_queueLabel->setVisible(!m_queue.isEmpty());
    m_progressBar->setVisible(running);
    m_cancelButton->setVisible(running);
    m_cancelButton->setText(m_queue.isEmpty() ? tr("Cancel") : tr("Cancel All"));
}

#endif // NETPLAY
