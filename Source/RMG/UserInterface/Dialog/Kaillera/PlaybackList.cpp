/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 * Copyright (C) 2020 Rosalie Wanders <rosalie@mailbox.org>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 3.
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "PlaybackList.hpp"
#include "UserInterface/Dialog/Lobby/LobbyTheme.hpp"

#include <QComboBox>
#include <QHeaderView>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QStyledItemDelegate>

namespace Theme = UserInterface::Dialog::LobbyTheme;

bool PlaybackItem::operator<(const QTreeWidgetItem& other) const
{
    if (!treeWidget())
        return QTreeWidgetItem::operator<(other);

    if (parent())
    {
        // QTreeWidget reverses the children too when sorting descending.
        const int game = data(0, kEntryRole).toInt();
        const int next = other.data(0, kEntryRole).toInt();
        return treeWidget()->header()->sortIndicatorOrder() == Qt::AscendingOrder ? game < next : game > next;
    }
    const int column = treeWidget()->sortColumn();
    if (column == ColumnDate || column == ColumnDuration)
        return data(column, Qt::UserRole).toLongLong() < other.data(column, Qt::UserRole).toLongLong();
    return QTreeWidgetItem::operator<(other);
}

namespace
{
QString disclosure(int games)
{
    return games == 1 ? PlaybackList::tr("1 game") : PlaybackList::tr("%1 games").arg(games);
}

QRect disclosureRect(const QRect& row, int games)
{
    const int width = QFontMetrics(Theme::uiFont(12, QFont::DemiBold)).horizontalAdvance(disclosure(games)) + 44;
    return QRect(row.right() - width - 14, row.center().y() - 15, width, 31);
}

class SessionDelegate final : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QSize sizeHint(const QStyleOptionViewItem&, const QModelIndex&) const override
    {
        return QSize(0, 60);
    }

    void paint(QPainter* p, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        const auto& t = Theme::appTokens();
        const QRect row = option.rect;
        const int number = index.data(kEntryRole).toInt();
        const bool selected = option.state & QStyle::State_Selected;
        const bool expanded = option.state & QStyle::State_Open;
        const auto field = [&](int column) { return index.siblingAtColumn(column).data().toString(); };
        p->save();
        p->setClipRect(row, Qt::IntersectClip);
        p->setRenderHint(QPainter::Antialiasing);
        if (number)
            p->fillRect(row, t.well);
        if (selected || (option.state & QStyle::State_MouseOver))
            p->fillRect(row, selected ? t.accentTint : t.tint);
        if (selected)
            p->fillRect(QRect(row.left(), row.top() + 6, 3, row.height() - 12), t.accent);
        if (option.state & QStyle::State_HasFocus)
        {
            p->setPen(t.accent);
            p->drawRoundedRect(row.adjusted(2, 1, -2, -2), 5, 5);
        }
        const int left = row.left() + (number ? 65 : 16);
        const int ruleStart = number ? left : row.left();
        p->fillRect(QRect(ruleStart, row.bottom(), row.right() - ruleStart + 1, 1), t.line);

        auto label = [&](QRect box, const QString& text, const QFont& font, QColor color, Qt::Alignment align = Qt::AlignLeft) {
            if (box.width() <= 0)
                return;
            p->setPen(color);
            p->setFont(font);
            p->drawText(box, align | Qt::AlignVCenter, p->fontMetrics().elidedText(text, Qt::ElideRight, box.width()));
        };
        const QFont bold = Theme::uiFont(12, QFont::DemiBold);
        const QFont small = Theme::uiFont(12);
        const int right = row.right() - 16;
        const int top = row.top() + 9;
        int end = right;
        int metadataEnd = right;
        const QFont heading = Theme::uiFont(number ? 13 : 15, QFont::Bold);
        QString title = field(ColumnPlayers);
        QStringList info = {field(ColumnGame)};
        if (number)
        {
            label(QRect(row.left() + 16, row.top(), 36, row.height()), QString::number(number), bold, t.muted, Qt::AlignCenter);
            title = index.data(kLineupRole).toString();
            QString outcome = field(ColumnResult);
            const QString stocks = index.data(kStocksRole).toString();
            const auto ports = index.data(kWinnerPortsRole).value<QList<int>>();
            const QFontMetrics metrics(bold);
            const int needed = metrics.horizontalAdvance(outcome) + ports.size() * 11 + 28;
            // Give long lineups both lines at full width. Put the result
            // alongside the stage and duration in that case.
            const bool below = QFontMetrics(heading).horizontalAdvance(title) + needed > right - left;
            if (below && !stocks.isEmpty())
                outcome += QStringLiteral("  ·  ") + stocks;
            const int width = qMin((right - left) * 3 / 4, metrics.horizontalAdvance(outcome) + 4);
            const int y = below ? row.top() + 37 : top;
            label(QRect(right - width, y, width, !below && stocks.isEmpty() ? 40 : 21), outcome, bold,
                  stocks.isEmpty() ? t.ink2 : t.ink, Qt::AlignRight);
            // The text identifies winners independently of port colours.
            int x = right - width - 6;
            p->setPen(Qt::NoPen);
            for (auto port = ports.crbegin(); port != ports.crend(); ++port)
            {
                p->setBrush(Theme::portColor(*port));
                p->drawEllipse(QPoint(x, y + 10), 4, 4);
                x -= 11;
            }
            if (below)
                metadataEnd = x;
            else
            {
                end = qMin(x, right - QFontMetrics(small).horizontalAdvance(stocks) - 4);
                label(QRect(end, top + 21, right - end, 19), stocks, small, t.ink2, Qt::AlignRight);
            }
        }
        else
        {
            const int games = index.model()->rowCount(index);
            if (title.isEmpty() || title == QStringLiteral("?"))
            {
                title = info.takeFirst();
                if (title.isEmpty())
                    title = field(ColumnFile);
            }
            if (index.data(kScoreRole).toBool())
                title = field(ColumnResult);
            else if (!field(ColumnResult).isEmpty())
                info << field(ColumnResult);
            info << field(ColumnDate);
            if (games)
            {
                const QRect box = disclosureRect(row, games);
                end = box.left();
                p->setPen(expanded ? t.accent : t.line2);
                p->setBrush(expanded ? t.accentTint : t.panel2);
                p->drawRoundedRect(box, 7, 7);
                p->setBrush(Qt::NoBrush);
                label(box.adjusted(11, 0, -23, 0), disclosure(games), bold, t.ink);
                const QPoint c(box.right() - 15, box.center().y());
                const int dy = expanded ? -2 : 2;
                p->setPen(QPen(t.ink2, 1.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
                p->drawPolyline(QPolygon({c + QPoint(-4, -dy), c + QPoint(0, dy), c + QPoint(4, -dy)}));
            }
            else
            {
                const QString status = index.data(kScanningRole).toBool() ? PlaybackList::tr("Finding games…")
                                                                          : PlaybackList::tr("Whole recording only");
                end -= qMin(row.width() / 3, QFontMetrics(small).horizontalAdvance(status) + 4);
                label(QRect(end, row.top(), right - end, row.height()), status, small, t.ink2, Qt::AlignRight);
            }
        }
        info << field(ColumnDuration);
        const int width = end - left - 14;
        int metadataTop = metadataEnd < right ? row.top() + 38 : top + 21;
        if (width > 0 && QFontMetrics(heading).horizontalAdvance(title) > width)
        {
            // Keep predictable scrolling even for four 32-byte names. Allow
            // two lines in the same row, breaking at spaces where possible.
            const QFont compact = Theme::uiFont(13, QFont::Bold);
            const QFontMetrics metrics(compact);
            int split = title.size();
            while (split > 0 && metrics.horizontalAdvance(title.left(split)) > width)
                split = title.lastIndexOf(QLatin1Char(' '), split - 1);
            if (split > 0 && split < title.size())
            {
                label(QRect(left, row.top() + 4, width, 17), title.left(split), compact, t.ink);
                label(QRect(left, row.top() + 21, width, 17), title.mid(split + 1), compact, t.ink);
                metadataTop = row.top() + 38;
            }
            else
                label(QRect(left, top, width, 21), title, compact, t.ink);
        }
        else
            label(QRect(left, top, width, 21), title, heading, t.ink);
        label(QRect(left, metadataTop, qMin(end, metadataEnd) - left - 14, 19), info.join(QStringLiteral("   ·   ")), small, t.ink2);
        p->restore();
    }
};
} // namespace

void PlaybackItem::updateDescription()
{
    QStringList lines;
    for (int column : {ColumnDate, ColumnPlayers, ColumnGame, ColumnResult, ColumnDuration})
        if (!text(column).isEmpty())
            lines << text(column);
    if (childCount())
        lines << disclosure(childCount());
    if (data(0, kStocksRole).isValid())
        lines << data(0, kStocksRole).toString();
    for (int column : {ColumnPlayers, ColumnDuration})
        if (!toolTip(column).isEmpty())
            lines << toolTip(column);
    lines << text(ColumnFile) + QStringLiteral("  ·  ") + text(ColumnSize);
    setData(0, Qt::AccessibleTextRole, lines.join(QStringLiteral(", ")));
    setToolTip(0, QStringLiteral("<div>") + lines.join('\n').toHtmlEscaped().replace('\n', QStringLiteral("<br>")) + QStringLiteral("</div>"));
}

PlaybackList::PlaybackList(QWidget* parent) : QTreeWidget(parent)
{
    setObjectName("KailleraSurface");
    setProperty("playbackList", true);
    setAccessibleName(tr("Play sessions"));
    setAccessibleDescription(tr("Right expands a session. Left collapses it. Enter plays the selected session or game."));
    setColumnCount(ColumnCount);
    setHeaderHidden(true);
    for (int i = 1; i < ColumnCount; ++i)
        setColumnHidden(i, true);
    setRootIsDecorated(false);
    setIndentation(0);
    setUniformRowHeights(true);
    setExpandsOnDoubleClick(false);
    setSelectionBehavior(SelectRows);
    setSelectionMode(SingleSelection);
    setEditTriggers(NoEditTriggers);
    setVerticalScrollMode(ScrollPerPixel);
    setMouseTracking(true);
    setItemDelegate(new SessionDelegate(this));
    connect(this, &QTreeWidget::itemDoubleClicked, this, &PlaybackList::playRequested);
    sortByColumn(ColumnDate, Qt::DescendingOrder);
    setSortingEnabled(true);
}

QComboBox* PlaybackList::makeSortBox(QWidget* parent)
{
    auto* sort = new QComboBox(parent);
    sort->setAccessibleName(tr("Sort sessions"));
    sort->addItems({tr("Newest first"), tr("Oldest first"), tr("Longest first"), tr("Shortest first"), tr("Players A–Z")});
    connect(sort, &QComboBox::currentIndexChanged, this, [this](int choice) {
        const int column = choice < 2 ? ColumnDate : choice < 4 ? ColumnDuration : ColumnPlayers;
        sortByColumn(column, choice == 0 || choice == 2 ? Qt::DescendingOrder : Qt::AscendingOrder);
    });
    return sort;
}

bool PlaybackList::onDisclosure(const QPoint& pos) const
{
    auto* item = itemAt(pos);
    return item && item->childCount() && disclosureRect(visualItemRect(item), item->childCount()).contains(pos);
}

void PlaybackList::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton && onDisclosure(event->pos()))
    {
        auto* item = itemAt(event->pos());
        setCurrentItem(item);
        item->setExpanded(!item->isExpanded());
        return;
    }
    QTreeWidget::mousePressEvent(event);
}

void PlaybackList::mouseDoubleClickEvent(QMouseEvent* event)
{
    if (!onDisclosure(event->pos()))
        QTreeWidget::mouseDoubleClickEvent(event);
}

void PlaybackList::keyPressEvent(QKeyEvent* event)
{
    auto* item = currentItem();
    if (item && (event->key() == Qt::Key_Enter || event->key() == Qt::Key_Return))
    {
        emit playRequested();
        return;
    }
    if (item && event->key() == Qt::Key_Space && item->childCount())
    {
        item->setExpanded(!item->isExpanded());
        return;
    }
    QTreeWidget::keyPressEvent(event);
}
