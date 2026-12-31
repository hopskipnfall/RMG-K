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
#include "ReplayMatches.hpp"
#include "UserInterface/Dialog/Lobby/LobbyTheme.hpp"

#include <QComboBox>
#include <QHeaderView>
#include <QScrollBar>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QMenu>
#include <QContextMenuEvent>
#include <QPainter>
#include <QStyledItemDelegate>
#include <QTextLayout>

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
    if (column == ColumnPlayers)
    {
        auto names = [](const QTreeWidgetItem& item) {
            const QStringList sides = item.data(0, kScoreNamesRole).toStringList();
            return sides.isEmpty() ? item.text(ColumnPlayers) : sides.join(QLatin1Char(' '));
        };
        return QString::localeAwareCompare(names(*this).toCaseFolded(), names(other).toCaseFolded()) < 0;
    }
    if (column == ColumnDate || column == ColumnDuration)
        return data(column, Qt::UserRole).toLongLong() < other.data(column, Qt::UserRole).toLongLong();
    return QTreeWidgetItem::operator<(other);
}

namespace
{
QColor playerInk(int player)
{
    const auto& t = Theme::appTokens();
    if (player < 0)
        return t.ink;
    // Start with blue and amber. Mix towards the theme ink for contrast
    // against both the panel and its selection tint.
    const QColor base[] = {t.port2, t.port3, t.port1, t.port4};
    const QColor hue = player < 4 ? base[player] : QColor::fromHsl((285 + (player - 4) * 137) % 360, 178, 134);
    return Theme::mix(hue, t.ink, t.dark ? 0.63 : 0.55);
}

QString disclosure(int games, bool includesUnreadable)
{
    if (includesUnreadable)
        return games == 1 ? PlaybackList::tr("1 file") : PlaybackList::tr("%1 files").arg(games);
    return games == 1 ? PlaybackList::tr("1 match") : PlaybackList::tr("%1 matches").arg(games);
}

QRect disclosureRect(const QRect& row, const QString& caption)
{
    const int width = QFontMetrics(Theme::uiFont(12, QFont::DemiBold)).horizontalAdvance(caption) + 44;
    return QRect(row.right() - width - 14, row.center().y() - 15, width, 31);
}

QRect buildRect(const QRect& row, const QString& disclosureText, const QString& caption)
{
    const int width = qMin(row.width() / 2, QFontMetrics(Theme::uiFont(12, QFont::DemiBold)).horizontalAdvance(caption) + 24);
    const int end = disclosureText.isEmpty() ? row.right() - 14 : disclosureRect(row, disclosureText).left() - 9;
    return QRect(end - width, row.center().y() - 15, width, 31);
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

        const QStringList roster = (number ? index.parent() : index).data(kRosterRole).toStringList();
        const QStringList names = index.data(number ? kWinnersRole : kScoreNamesRole).toStringList();
        auto label = [&](QRect box, const QString& text, const QFont& font, QColor color,
                         Qt::Alignment align = Qt::AlignLeft, bool colourNames = false) {
            if (box.width() <= 0)
                return;
            p->setPen(color);
            p->setFont(font);
            const QString visible = p->fontMetrics().elidedText(text, Qt::ElideRight, box.width());
            if (!colourNames || names.isEmpty())
            {
                p->drawText(box, align | Qt::AlignVCenter, visible);
                return;
            }
            // Format plain text in place. Names may contain markup or be
            // prefixes of one another. The tally supplies their display order.
            QList<QTextLayout::FormatRange> ranges;
            int from = 0;
            for (const auto& name : names)
            {
                const int offset = visible.indexOf(name, from);
                if (offset < 0 || name.isEmpty())
                    continue;
                QTextCharFormat format;
                format.setForeground(playerInk(roster.indexOf(name)));
                ranges.append({offset, int(name.size()), format});
                from = offset + name.size();
            }
            QTextLayout layout(visible, font);
            layout.setFormats(ranges);
            layout.beginLayout();
            auto line = layout.createLine();
            if (line.isValid())
                line.setLineWidth(box.width());
            layout.endLayout();
            if (line.isValid())
            {
                const qreal x = align == Qt::AlignRight ? box.right() - line.naturalTextWidth() : box.left();
                line.draw(p, QPointF(x, box.top() + (box.height() - line.height()) / 2));
            }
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
            label(QRect(row.left() + 16, row.top(), 36, row.height()), index.data(kUnreadableRole).toBool() ? QStringLiteral("⚠") : QString::number(number), bold, t.muted, Qt::AlignCenter);
            title = index.data(kLineupRole).toString();
            if (!index.data(kDesyncRole).toString().isEmpty())
                info.prepend(QStringLiteral("⚠  ") + index.data(kDesyncRole).toString());
            QString outcome = field(ColumnResult);
            if (index.data(kRatingRole).toInt() == int(ReplayMatches::Match::Rating::Unsupported))
                info.prepend(QStringLiteral("⚠  ") + PlaybackList::tr("Unsupported"));
            const QString stocks = index.data(kStocksRole).toString();
            const QFontMetrics metrics(bold);
            const int needed = metrics.horizontalAdvance(outcome) + 28;
            // Give long lineups both lines at full width. Put the result
            // alongside the stage and duration in that case.
            const bool below = QFontMetrics(heading).horizontalAdvance(title) + needed > right - left;
            if (below && !stocks.isEmpty())
                outcome += QStringLiteral("  ·  ") + stocks;
            const int width = qMin((right - left) * 3 / 4, metrics.horizontalAdvance(outcome) + 4);
            const int y = below ? row.top() + 37 : top;
            label(QRect(right - width, y, width, !below && stocks.isEmpty() ? 40 : 21), outcome, bold,
                  names.size() == 1 ? playerInk(roster.indexOf(names.first())) : t.ink2,
                  Qt::AlignRight, names.size() > 1);
            const int x = right - width;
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
            if (index.data(kLooseRole).toBool())
                info << PlaybackList::tr("Match files only");
            QString disclosureText;
            if (games)
            {
                disclosureText = disclosure(games, index.model()->index(games - 1, 0, index).data(kUnreadableRole).toBool());
                const QRect box = disclosureRect(row, disclosureText);
                end = box.left();
                p->setPen(expanded ? t.accent : t.line2);
                p->setBrush(expanded ? t.accentTint : t.panel2);
                p->drawRoundedRect(box, 7, 7);
                p->setBrush(Qt::NoBrush);
                label(box.adjusted(11, 0, -23, 0), disclosureText, bold, t.ink);
                const QPoint c(box.right() - 15, box.center().y());
                const int dy = expanded ? -2 : 2;
                p->setPen(QPen(t.ink2, 1.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
                p->drawPolyline(QPolygon({c + QPoint(-4, -dy), c + QPoint(0, dy), c + QPoint(4, -dy)}));
            }
            const QString action = index.data(kBuildActionRole).toString();
            QString status = index.data(kBuildLabelRole).toString();
            if (index.data(kUnreadableRole).toBool())
                status = PlaybackList::tr("Can’t read");
            else if (!games && status.isEmpty() && action.isEmpty())
                status = index.data(kScanningRole).toBool() ? PlaybackList::tr("Finding matches…")
                                                            : PlaybackList::tr("Whole recording only");
            if (!action.isEmpty() && (!games || !status.isEmpty()))
            {
                const QRect box = buildRect(row, disclosureText, action);
                end = box.left() - 6;
                p->setPen(t.line2);
                p->setBrush(t.panel2);
                p->drawRoundedRect(box, 7, 7);
                p->setBrush(Qt::NoBrush);
                label(box, action, bold, t.accentInk, Qt::AlignCenter);
            }
            if (!status.isEmpty())
            {
                const int w = qMin(row.width() / 3, QFontMetrics(small).horizontalAdvance(status) + 10);
                end -= w;
                label(QRect(end, row.top(), w - 4, row.height()), status, small, t.ink2, Qt::AlignRight);
            }
        }
        if (!field(ColumnDuration).isEmpty())
            info << field(ColumnDuration);
        const int width = end - left - 14;
        const bool score = !number && index.data(kScoreRole).toBool();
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
                label(QRect(left, row.top() + 4, width, 17), title.left(split), compact, t.ink, Qt::AlignLeft, score);
                label(QRect(left, row.top() + 21, width, 17), title.mid(split + 1), compact, t.ink, Qt::AlignLeft, score);
                metadataTop = row.top() + 38;
            }
            else
                label(QRect(left, top, width, 21), title, compact, t.ink, Qt::AlignLeft, score);
        }
        else
            label(QRect(left, top, width, 21), title, heading, t.ink, Qt::AlignLeft, score);
        label(QRect(left, metadataTop, qMin(end, metadataEnd) - left - 14, 19), info.join(QStringLiteral("   ·   ")), small, t.ink2);
        p->restore();
    }
};
} // namespace

static QString disclosureText(const QTreeWidgetItem* item)
{
    const int n = item->childCount();
    return n ? disclosure(n, item->child(n - 1)->data(0, kUnreadableRole).toBool()) : QString();
}

void PlaybackItem::updateDescription()
{
    QStringList lines;
    for (int column : {ColumnDate, ColumnPlayers, ColumnGame, ColumnResult, ColumnDuration})
        if (!text(column).isEmpty())
            lines << text(column);
    if (childCount())
        lines << disclosureText(this);
    if (data(0, kStocksRole).isValid())
        lines << data(0, kStocksRole).toString();
    for (int column : {ColumnPlayers, ColumnDuration})
        if (!toolTip(column).isEmpty())
            lines << toolTip(column);
    if (data(0, kRatingRole).isValid())
    {
        using Rating = ReplayMatches::Match::Rating;
        const auto rating = Rating(data(0, kRatingRole).toInt());
        lines << (rating == Rating::Replayable ? PlaybackList::tr("Replayable")
                : rating == Rating::Unsupported ? PlaybackList::tr("Unsupported") : PlaybackList::tr("Unknown"));
    }
    for (int role : {kBuildLabelRole, kBuildActionRole, kBuildReasonRole, kReasonRole, kDesyncRole})
        if (!data(0, role).toString().isEmpty())
            lines << data(0, role).toString();
    if (!text(ColumnFile).isEmpty())
        lines << text(ColumnFile) + QStringLiteral("  ·  ") + text(ColumnSize);
    setData(0, Qt::AccessibleTextRole, lines.join(QStringLiteral(", ")));
    setToolTip(0, QStringLiteral("<div>") + lines.join('\n').toHtmlEscaped().replace('\n', QStringLiteral("<br>")) + QStringLiteral("</div>"));
}

// Several groups can share a folder, and two recordings can share a
// match file. Identify a row by its session and its own file together.
static QString rowKey(const QTreeWidgetItem* item)
{
    if (!item)
        return {};
    const auto* session = item->parent() ? item->parent() : item;
    QString key = session->data(0, kPathRole).toString();
    if (session->data(0, kLooseRole).toBool() && session->childCount())
        key += QChar(0) + session->child(0)->data(0, kPathRole).toString();
    if (item->parent())
        key += QChar(0) + item->data(0, kPathRole).toString();
    return key;
}

PlaybackList::ViewState PlaybackList::saveView() const
{
    ViewState state;
    state.selected = rowKey(selectedItems().value(0));
    state.scroll = verticalScrollBar()->value();
    if (auto* top = itemAt(QPoint(1, 0)))
    {
        state.top = rowKey(top);
        state.offset = visualItemRect(top).top();
    }
    for (int i = 0; i < topLevelItemCount(); ++i)
        if (topLevelItem(i)->isExpanded())
            state.expanded.insert(rowKey(topLevelItem(i)));
    return state;
}

void PlaybackList::restoreView(const ViewState& state)
{
    QTreeWidgetItem* selected = nullptr;
    QTreeWidgetItem* top = nullptr;
    for (int i = 0; i < topLevelItemCount(); ++i)
    {
        auto* session = topLevelItem(i);
        session->setExpanded(session->childCount() && state.expanded.contains(rowKey(session)));
        for (int j = -1; j < (session->isExpanded() ? session->childCount() : 0); ++j)
        {
            auto* item = j < 0 ? session : session->child(j);
            const QString key = rowKey(item);
            if (!key.isEmpty() && key == state.selected)
                selected = item;
            if (key == state.top)
                top = item;
        }
    }
    if (!selected)
        clearSelection();
    setCurrentItem(selected);
    doItemsLayout();
    auto* bar = verticalScrollBar();
    bar->setValue(top ? bar->value() + visualItemRect(top).top() - state.offset : state.scroll);
}

PlaybackList::PlaybackList(QWidget* parent) : QTreeWidget(parent)
{
    setObjectName("KailleraSurface");
    setProperty("playbackList", true);
    setAccessibleName(tr("Play sessions"));
    setAccessibleDescription(tr("Right expands a session. Left collapses it. Enter plays the selected session or match."));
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
    return item && item->childCount() && disclosureRect(visualItemRect(item), disclosureText(item)).contains(pos);
}

bool PlaybackList::onBuild(const QPoint& pos) const
{
    auto* item = itemAt(pos);
    if (!item || (item->childCount() && item->data(0, kBuildLabelRole).toString().isEmpty()))
        return false;
    const QString action = item->data(0, kBuildActionRole).toString();
    return !action.isEmpty() && buildRect(visualItemRect(item), disclosureText(item), action).contains(pos);
}

void PlaybackList::contextMenuEvent(QContextMenuEvent* event)
{
    auto* item = event->reason() == QContextMenuEvent::Keyboard ? currentItem() : itemAt(event->pos());
    if (!item)
        return;
    auto* session = item->parent() ? item->parent() : item;
    const QString action = session->data(0, kBuildActionRole).toString();
    if (action.isEmpty())
        return;
    setCurrentItem(item);
    QMenu menu(this);
    auto* build = menu.addAction(action);
    const QPoint at = event->reason() == QContextMenuEvent::Keyboard
        ? viewport()->mapToGlobal(visualItemRect(item).center()) : event->globalPos();
    const QPersistentModelIndex target(indexFromItem(session));
    if (menu.exec(at) == build && target.isValid() && target.data(kBuildActionRole).toString() == action)
        emit buildRequested(itemFromIndex(target));
}

void PlaybackList::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton && onBuild(event->pos()))
    {
        auto* item = itemAt(event->pos());
        setCurrentItem(item);
        emit buildRequested(item);
        return;
    }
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
    if (onDisclosure(event->pos()))
        mousePressEvent(event);
    else if (!onBuild(event->pos()))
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
    if (item && event->key() == Qt::Key_Space && !item->childCount() && !item->data(0, kBuildActionRole).toString().isEmpty())
    {
        if (!event->isAutoRepeat())
            emit buildRequested(item);
        return;
    }
    if (item && event->key() == Qt::Key_Space && item->childCount())
    {
        item->setExpanded(!item->isExpanded());
        return;
    }
    QTreeWidget::keyPressEvent(event);
}
