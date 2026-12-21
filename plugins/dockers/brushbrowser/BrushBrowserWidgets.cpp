/*
 *  SPDX-FileCopyrightText: 2026
 *  SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "BrushBrowserWidgets.h"

#include "BrushBrowserStore.h"
#include "BrushEmblems.h"

#include <QColor>
#include <QDrag>
#include <QDragEnterEvent>
#include <QDragLeaveEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QFont>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QPixmap>
#include <QSizePolicy>
#include <QWheelEvent>
#include <algorithm>
#include <cmath>

namespace BrushDragMime {

QByteArray encode(const BrushDragPayload &payload)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("source_folder"), payload.sourceFolder);
    obj.insert(QStringLiteral("source_slot"), payload.sourceSlot);

    QJsonArray nids;
    for (const QString &s : payload.nodeIds) nids.append(s);
    obj.insert(QStringLiteral("node_ids"), nids);

    QJsonArray vp;
    for (const QString &s : payload.virtualPresetNames) vp.append(s);
    obj.insert(QStringLiteral("virtual_preset_names"), vp);

    QJsonArray ap;
    for (const QString &s : payload.allPresetNames) ap.append(s);
    obj.insert(QStringLiteral("all_preset_names"), ap);

    QJsonArray apn;
    for (const QString &s : payload.allPresetNodeIds) apn.append(s);
    obj.insert(QStringLiteral("all_preset_node_ids"), apn);

    return QJsonDocument(obj).toJson(QJsonDocument::Compact);
}

bool decode(const QMimeData *mime, BrushDragPayload *out)
{
    if (!mime || !mime->hasFormat(QString::fromLatin1(kMimeType))) {
        return false;
    }
    const QJsonDocument doc = QJsonDocument::fromJson(mime->data(QString::fromLatin1(kMimeType)));
    if (!doc.isObject()) {
        return false;
    }
    const QJsonObject obj = doc.object();
    if (!out) {
        return true;
    }
    out->sourceFolder = obj.value(QStringLiteral("source_folder")).toString();
    out->sourceSlot = obj.value(QStringLiteral("source_slot")).toInt(-1);
    out->nodeIds.clear();
    for (const QJsonValue &v : obj.value(QStringLiteral("node_ids")).toArray()) {
        const QString s = v.toString();
        if (!s.isEmpty()) out->nodeIds.append(s);
    }
    out->virtualPresetNames.clear();
    for (const QJsonValue &v : obj.value(QStringLiteral("virtual_preset_names")).toArray()) {
        const QString s = v.toString();
        if (!s.isEmpty()) out->virtualPresetNames.append(s);
    }
    out->allPresetNames.clear();
    for (const QJsonValue &v : obj.value(QStringLiteral("all_preset_names")).toArray()) {
        const QString s = v.toString();
        if (!s.isEmpty()) out->allPresetNames.append(s);
    }
    out->allPresetNodeIds.clear();
    for (const QJsonValue &v : obj.value(QStringLiteral("all_preset_node_ids")).toArray()) {
        out->allPresetNodeIds.append(v.toString());
    }
    return true;
}

} // namespace BrushDragMime

// ------------------------------------------------------------------
// BrushListModel
// ------------------------------------------------------------------

BrushListModel::BrushListModel(QObject *parent)
    : QAbstractListModel(parent)
    , m_sourceFolder(BrushBrowserStore::kRootId)
{
}

void BrushListModel::setEntries(const QVector<BrowserEntry> &entries, const QString &sourceFolder)
{
    beginResetModel();
    m_entries = entries;
    m_sourceFolder = sourceFolder;
    endResetModel();
}

const BrowserEntry *BrushListModel::entryAt(int row) const
{
    if (row >= 0 && row < m_entries.size()) {
        return &m_entries[row];
    }
    return nullptr;
}

int BrushListModel::rowOfNode(const QString &nodeId) const
{
    if (nodeId.isEmpty()) return -1;
    for (int i = 0; i < m_entries.size(); ++i) {
        if (m_entries[i].nodeId == nodeId) return i;
    }
    return -1;
}

int BrushListModel::rowOfPreset(const QString &presetName) const
{
    if (presetName.isEmpty()) return -1;
    for (int i = 0; i < m_entries.size(); ++i) {
        if (!m_entries[i].isFolder && m_entries[i].presetName == presetName) return i;
    }
    return -1;
}

int BrushListModel::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid()) return 0;
    return m_entries.size();
}

QVariant BrushListModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_entries.size()) {
        return {};
    }
    const BrowserEntry &e = m_entries[index.row()];
    switch (role) {
    case Qt::DisplayRole:
        return e.label;
    case Qt::ToolTipRole: {
        if (e.isFolder) {
            return QStringLiteral("%1 (%2 items)").arg(e.label).arg(e.itemCount);
        }
        QString tip = e.label;
        if (!e.presetName.isEmpty() && e.presetName != e.label) {
            tip += QStringLiteral("\nKrita preset: %1").arg(e.presetName);
        }
        if (!e.subtitle.isEmpty()) {
            tip += QStringLiteral("\nIn: %1").arg(e.subtitle);
        }
        if (!e.hotkeySlots.isEmpty()) {
            QStringList hkParts;
            for (int s : e.hotkeySlots) {
                hkParts.append(QStringLiteral("#%1 %2 (%3)")
                                   .arg(s + 1)
                                   .arg(BrushBrowserStore::slotCode(s),
                                        BrushBrowserStore::slotHumanTrigger(s)));
            }
            tip += QStringLiteral("\nHotkey: %1").arg(hkParts.join(QStringLiteral(", ")));
        }
        if (e.missing) {
            tip += QStringLiteral("\n(Preset not currently loaded in Krita)");
        }
        if (const PresetEmblemSpec *spec = BrushEmblems::findEmblem(e.iconId)) {
            tip += QStringLiteral("\nIcon: %1 %2").arg(spec->glyph, spec->label);
        }
        return tip;
    }
    case RoleEntry:
        return QVariant::fromValue(e);
    case RoleNodeId:
        return e.nodeId;
    case RolePresetName:
        return e.presetName;
    case RoleIsFolder:
        return e.isFolder;
    case RoleCount:
        return e.itemCount;
    case RoleSubtitle:
        return e.subtitle;
    case RoleMissing:
        return e.missing;
    case RoleIconId:
        return e.iconId;
    default:
        return {};
    }
}

Qt::ItemFlags BrushListModel::flags(const QModelIndex &index) const
{
    const Qt::ItemFlags base = QAbstractListModel::flags(index);
    if (!index.isValid()) {
        return base | Qt::ItemIsDropEnabled;
    }
    Qt::ItemFlags f = base | Qt::ItemIsDragEnabled;
    if (index.row() >= 0 && index.row() < m_entries.size() && m_entries[index.row()].isFolder) {
        f |= Qt::ItemIsDropEnabled;
    }
    return f;
}

Qt::DropActions BrushListModel::supportedDragActions() const
{
    return Qt::MoveAction | Qt::CopyAction;
}

Qt::DropActions BrushListModel::supportedDropActions() const
{
    return Qt::MoveAction | Qt::CopyAction;
}

QStringList BrushListModel::mimeTypes() const
{
    return {QString::fromLatin1(BrushDragMime::kMimeType)};
}

QMimeData *BrushListModel::mimeData(const QModelIndexList &indexes) const
{
    QVector<int> rows;
    QSet<int> seen;
    for (const QModelIndex &idx : indexes) {
        if (idx.isValid() && !seen.contains(idx.row())) {
            seen.insert(idx.row());
            rows.append(idx.row());
        }
    }
    std::sort(rows.begin(), rows.end());

    BrushDragPayload payload;
    payload.sourceFolder = m_sourceFolder;
    for (int r : rows) {
        if (r < 0 || r >= m_entries.size()) continue;
        const BrowserEntry &e = m_entries[r];
        if (!e.nodeId.isEmpty()) {
            payload.nodeIds.append(e.nodeId);
        } else if (!e.presetName.isEmpty()) {
            payload.virtualPresetNames.append(e.presetName);
        }
        if (!e.isFolder && !e.presetName.isEmpty()) {
            payload.allPresetNames.append(e.presetName);
            payload.allPresetNodeIds.append(e.nodeId);
        }
    }

    auto *mime = new QMimeData();
    mime->setData(QString::fromLatin1(BrushDragMime::kMimeType), BrushDragMime::encode(payload));
    return mime;
}

// ------------------------------------------------------------------
// BrushItemDelegate
// ------------------------------------------------------------------

BrushItemDelegate::BrushItemDelegate(PixmapProvider provider, QObject *parent)
    : QStyledItemDelegate(parent)
    , m_provider(std::move(provider))
{
}

QSize BrushItemDelegate::tileSize() const
{
    if (listMode) {
        const int rowH = qBound(28, int(iconSize * 0.68), 96);
        return QSize(220, rowH);
    }
    return QSize(iconSize + 26, iconSize + 38);
}

QSize BrushItemDelegate::sizeHint(const QStyleOptionViewItem &option, const QModelIndex & /*index*/) const
{
    if (listMode) {
        const QSize s = tileSize();
        const int w = option.rect.width() > 0 ? option.rect.width() : s.width();
        return QSize(w, s.height());
    }
    return tileSize();
}

void BrushItemDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    const QVariant var = index.data(RoleEntry);
    if (!var.canConvert<BrowserEntry>()) {
        return;
    }
    const BrowserEntry entry = var.value<BrowserEntry>();

    painter->save();
    painter->setRenderHint(QPainter::Antialiasing, true);

    const QRect rect = option.rect;
    const bool selected = bool(option.state & QStyle::State_Selected);
    const bool hovered = bool(option.state & QStyle::State_MouseOver);
    const bool isDropHover = (index.row() == dropHoverRow);
    const bool isCut = (!entry.nodeId.isEmpty() && cutNodeIds.contains(entry.nodeId));
    const bool presetMatches = (!entry.isFolder && !activePresetName.isEmpty() && entry.presetName == activePresetName);
    const bool isActiveBrush = presetMatches
                               && (activeNodeId.isEmpty() || entry.nodeId.isEmpty() || entry.nodeId == activeNodeId);

    if (isCut) {
        painter->setOpacity(0.42);
    }

    const QRect bgRect = rect.adjusted(2, 2, -2, -2);
    if (isDropHover) {
        painter->setBrush(QColor(72, 148, 232, 80));
        painter->setPen(QPen(QColor("#62b0ff"), 2.0));
        painter->drawRoundedRect(bgRect, 6, 6);
    } else if (selected) {
        painter->setBrush(QColor(68, 132, 212, 90));
        painter->setPen(QPen(QColor("#5ea2f0"), 1.5));
        painter->drawRoundedRect(bgRect, 6, 6);
    } else if (hovered) {
        painter->setBrush(QColor(255, 255, 255, 18));
        painter->setPen(Qt::NoPen);
        painter->drawRoundedRect(bgRect, 6, 6);
    }

    if (listMode) {
        paintListRow(painter, option, bgRect, entry, isActiveBrush, isDropHover);
    } else {
        paintIconTile(painter, option, bgRect, entry, isActiveBrush, isDropHover);
    }

    painter->restore();
}

void BrushItemDelegate::paintIconTile(QPainter *painter,
                                      const QStyleOptionViewItem &option,
                                      const QRect &bgRect,
                                      const BrowserEntry &entry,
                                      bool isActiveBrush,
                                      bool isDropHover) const
{
    const int sz = iconSize;
    const int iconX = bgRect.x() + (bgRect.width() - sz) / 2;
    const int iconY = bgRect.y() + 5;
    const QRect iconRect(iconX, iconY, sz, sz);

    if (entry.isFolder) {
        BrushEmblems::drawFolderIcon(painter, iconRect, entry.itemCount, isDropHover);
    } else {
        const QPixmap pm = m_provider ? m_provider(entry.presetName, sz) : QPixmap();
        drawPresetThumb(painter, iconRect, pm, isActiveBrush, entry.missing, entry.iconId, entry.hotkeySlots, showHotkeyBadges);
    }

    const QRect textRect(bgRect.x() + 3,
                         iconRect.bottom() + 3,
                         bgRect.width() - 6,
                         bgRect.bottom() - iconRect.bottom() - 4);
    QFont font = option.font;
    const int basePt = font.pointSize() > 8 ? font.pointSize() - 1 : 8;
    font.setPointSize(qBound(7, basePt, 9));
    if (isActiveBrush) {
        font.setBold(true);
    }
    painter->setFont(font);

    const QColor textColor = isActiveBrush
                                 ? QColor("#80d4ff")
                                 : (entry.missing ? QColor("#999999") : option.palette.text().color());
    painter->setPen(textColor);

    const QFontMetrics fm(font);
    const int lineH = fm.height();
    if (textRect.height() >= lineH * 2 - 2) {
        painter->drawText(textRect,
                          Qt::AlignHCenter | Qt::AlignTop | Qt::TextWrapAnywhere,
                          elideTwoLines(entry.label, fm, textRect.width()));
    } else {
        painter->drawText(textRect,
                          Qt::AlignHCenter | Qt::AlignVCenter,
                          fm.elidedText(entry.label, Qt::ElideRight, textRect.width()));
    }
}

void BrushItemDelegate::paintListRow(QPainter *painter,
                                     const QStyleOptionViewItem &option,
                                     const QRect &bgRect,
                                     const BrowserEntry &entry,
                                     bool isActiveBrush,
                                     bool isDropHover) const
{
    const int sz = qMax(20, bgRect.height() - 6);
    const QRect iconRect(bgRect.x() + 5, bgRect.y() + (bgRect.height() - sz) / 2, sz, sz);

    if (entry.isFolder) {
        BrushEmblems::drawFolderIcon(painter, iconRect, entry.itemCount, isDropHover);
    } else {
        const QPixmap pm = m_provider ? m_provider(entry.presetName, sz) : QPixmap();
        drawPresetThumb(painter, iconRect, pm, isActiveBrush, entry.missing, entry.iconId, entry.hotkeySlots, false);
    }

    const int rightMargin = 6;
    QString metaText;
    if (entry.isFolder) {
        metaText = QString::number(entry.itemCount);
    } else if (!entry.subtitle.isEmpty()) {
        metaText = entry.subtitle;
    }

    QFont font = option.font;
    if (isActiveBrush) {
        font.setBold(true);
    }
    painter->setFont(font);
    const QFontMetrics fm(font);

    // Reserve space for inline hotkey pill on the right in list mode
    int hkBadgeW = 0;
    QString hkText;
    if (showHotkeyBadges && !entry.isFolder && !entry.hotkeySlots.isEmpty()) {
        hkText = BrushBrowserStore::slotCode(entry.hotkeySlots.first());
        if (entry.hotkeySlots.size() > 1) {
            hkText += QStringLiteral("+%1").arg(entry.hotkeySlots.size() - 1);
        }
        QFont bf = font;
        bf.setPixelSize(10);
        bf.setBold(true);
        hkBadgeW = QFontMetrics(bf).horizontalAdvance(hkText) + 12;
    }

    int metaW = 0;
    if (!metaText.isEmpty()) {
        metaW = qMin(140, fm.horizontalAdvance(metaText) + 12);
    }

    const int reservedRight = rightMargin + (metaW > 0 ? metaW + 4 : 0) + (hkBadgeW > 0 ? hkBadgeW + 6 : 0);
    const QRect textRect(iconRect.right() + 8,
                         bgRect.y(),
                         qMax(10, bgRect.width() - (iconRect.right() - bgRect.x()) - 10 - reservedRight),
                         bgRect.height());

    const QColor textColor = isActiveBrush
                                 ? QColor("#80d4ff")
                                 : (entry.missing ? QColor("#999999") : option.palette.text().color());
    painter->setPen(textColor);
    painter->drawText(textRect,
                      Qt::AlignLeft | Qt::AlignVCenter,
                      fm.elidedText(entry.label, Qt::ElideRight, textRect.width()));

    int curRight = bgRect.right() - rightMargin;
    if (!metaText.isEmpty() && metaW > 0) {
        const QRect metaRect(curRight - metaW, bgRect.y(), metaW, bgRect.height());
        painter->setPen(QColor(150, 155, 165));
        painter->drawText(metaRect,
                          Qt::AlignRight | Qt::AlignVCenter,
                          fm.elidedText(metaText, Qt::ElideLeft, metaW));
        curRight -= metaW + 6;
    }

    if (hkBadgeW > 0) {
        const int bh = qMin(18, bgRect.height() - 6);
        const QRect pill(curRight - hkBadgeW, bgRect.y() + (bgRect.height() - bh) / 2, hkBadgeW, bh);
        drawHotkeyBadge(painter, pill, entry.hotkeySlots);
    }
}

void BrushItemDelegate::drawHotkeyBadge(QPainter *painter, const QRect &rect, const QVector<int> &slotsList)
{
    if (slotsList.isEmpty() || rect.width() < 14 || rect.height() < 11) {
        return;
    }
    QString text = BrushBrowserStore::slotCode(slotsList.first());
    if (slotsList.size() > 1) {
        text += QStringLiteral("+%1").arg(slotsList.size() - 1);
    }

    painter->save();
    painter->setRenderHint(QPainter::Antialiasing, true);
    QFont bf = painter->font();
    bf.setBold(true);
    bf.setPixelSize(qBound(8, rect.height() - 4, 11));
    painter->setFont(bf);

    const QFontMetrics fm(bf);
    const int pw = qMin(rect.width(), fm.horizontalAdvance(text) + 8);
    const QRect pill(rect.x(), rect.y(), pw, rect.height());

    painter->setBrush(QColor(16, 24, 34, 220));
    painter->setPen(QPen(QColor("#38bdf8"), 1.0));
    painter->drawRoundedRect(pill, 4, 4);
    painter->setPen(QColor("#e0f2fe"));
    painter->drawText(pill, Qt::AlignCenter, text);
    painter->restore();
}

void BrushItemDelegate::drawPresetThumb(QPainter *painter,
                                        const QRect &iconRect,
                                        const QPixmap &pm,
                                        bool isActiveBrush,
                                        bool missing,
                                        const QString &iconId,
                                        const QVector<int> &hotkeySlots,
                                        bool drawBadgeOnThumb) const
{
    QPainterPath clip;
    clip.addRoundedRect(iconRect, 4.0, 4.0);
    painter->save();
    painter->setClipPath(clip);
    painter->fillRect(iconRect, QColor(42, 42, 46));
    if (!pm.isNull()) {
        const int px = iconRect.x() + (iconRect.width() - pm.width()) / 2;
        const int py = iconRect.y() + (iconRect.height() - pm.height()) / 2;
        painter->drawPixmap(px, py, pm);
    }
    painter->restore();

    if (isActiveBrush) {
        painter->setPen(QPen(QColor("#38c6ff"), 2.2));
        painter->setBrush(Qt::NoBrush);
        painter->drawRoundedRect(iconRect.adjusted(0, 0, -1, -1), 4, 4);
        const QRect dot(iconRect.right() - 8, iconRect.top() + 2, 7, 7);
        painter->setPen(QPen(QColor("#0b2230"), 1.0));
        painter->setBrush(QColor("#38c6ff"));
        painter->drawEllipse(dot);
    } else {
        const QColor border = missing ? QColor(120, 70, 70) : QColor(255, 255, 255, 32);
        painter->setPen(QPen(border, 1.0));
        painter->setBrush(Qt::NoBrush);
        painter->drawRoundedRect(iconRect.adjusted(0, 0, -1, -1), 4, 4);
    }

    if (drawBadgeOnThumb && !hotkeySlots.isEmpty() && iconRect.width() >= 36) {
        const int bh = qBound(13, int(iconRect.height() * 0.22), 17);
        const QRect badgeArea(iconRect.left() + 2, iconRect.top() + 2, iconRect.width() - 12, bh);
        drawHotkeyBadge(painter, badgeArea, hotkeySlots);
    }

    if (!iconId.isEmpty()) {
        const int base = qMin(iconRect.width(), iconRect.height());
        const int sz = qMin(qMax(16, base - 4), qBound(20, int(std::lround(base * 0.56)), 48));
        const QRect badgeRect(iconRect.right() - sz + 2, iconRect.bottom() - sz + 2, sz, sz);
        BrushEmblems::drawPresetEmblem(painter, badgeRect, iconId);
    }
}

QString BrushItemDelegate::elideTwoLines(const QString &text, const QFontMetrics &fm, int width)
{
    if (width <= 4 || fm.horizontalAdvance(text) <= width) {
        return text;
    }
    int cut = text.size();
    while (cut > 1 && fm.horizontalAdvance(text.left(cut)) > width) {
        --cut;
    }
    int best = cut;
    static const QChar seps[] = {QLatin1Char(' '), QLatin1Char('_'), QLatin1Char('-'), QLatin1Char(')')};
    for (QChar sep : seps) {
        const int pos = text.lastIndexOf(sep, cut);
        if (pos >= qMax(2, cut / 2)) {
            best = pos + (sep == QLatin1Char(' ') ? 0 : 1);
            break;
        }
    }
    const QString line1 = text.left(best).trimmed();
    const QString rest = text.mid(best).trimmed();
    const QString line2 = fm.elidedText(rest, Qt::ElideRight, width);
    return line2.isEmpty() ? line1 : (line1 + QLatin1Char('\n') + line2);
}

// ------------------------------------------------------------------
// BrushListView
// ------------------------------------------------------------------

BrushListView::BrushListView(BrushItemDelegate *delegate, QWidget *parent)
    : QListView(parent)
    , m_delegate(delegate)
{
    setItemDelegate(delegate);
    setMouseTracking(true);
    setSelectionMode(QAbstractItemView::ExtendedSelection);
    setSelectionRectVisible(true);
    setDropIndicatorShown(false);
    setDefaultDropAction(Qt::MoveAction);
    setDragDropMode(QAbstractItemView::DragDrop);
    setDragEnabled(true);
    setAcceptDrops(true);
    setResizeMode(QListView::Adjust);
    setWrapping(true);
    setUniformItemSizes(false);
    setSpacing(4);
    setContextMenuPolicy(Qt::CustomContextMenu);

    applyViewMode(false, 72);
}

void BrushListView::applyViewMode(bool listMode, int iconSize)
{
    m_delegate->listMode = listMode;
    m_delegate->iconSize = iconSize;
    if (listMode) {
        setViewMode(QListView::ListMode);
        setFlow(QListView::TopToBottom);
        setWrapping(false);
        setGridSize(QSize());
        setSpacing(1);
    } else {
        setViewMode(QListView::IconMode);
        setFlow(QListView::LeftToRight);
        setWrapping(true);
        setGridSize(m_delegate->tileSize());
        setSpacing(4);
    }
    setMovement(QListView::Snap);
    setDragDropMode(QAbstractItemView::DragDrop);
    setDragEnabled(true);
    setAcceptDrops(true);
    setDefaultDropAction(Qt::MoveAction);
    scheduleDelayedItemsLayout();
    viewport()->update();
}

void BrushListView::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton) {
        m_pressPos = event->position().toPoint();
        m_hasPressPos = true;
        m_pressModifiers = event->modifiers();
        m_pressIndex = indexAt(m_pressPos);
        m_dragStarted = false;
    }
    QListView::mousePressEvent(event);
}

void BrushListView::mouseReleaseEvent(QMouseEvent *event)
{
    QListView::mouseReleaseEvent(event);
    if (event->button() == Qt::LeftButton && !m_dragStarted && m_pressModifiers == Qt::NoModifier) {
        const QModelIndex idx = indexAt(event->position().toPoint());
        if (idx.isValid() && idx == m_pressIndex) {
            const QVariant var = idx.data(RoleEntry);
            if (var.canConvert<BrowserEntry>()) {
                const BrowserEntry entry = var.value<BrowserEntry>();
                if (!entry.isFolder && !entry.presetName.isEmpty()) {
                    Q_EMIT presetClicked(entry.presetName, entry.nodeId);
                }
            }
        }
    }
    m_hasPressPos = false;
    m_dragStarted = false;
}

void BrushListView::mouseDoubleClickEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton) {
        const QModelIndex idx = indexAt(event->position().toPoint());
        if (idx.isValid()) {
            const QVariant var = idx.data(RoleEntry);
            if (var.canConvert<BrowserEntry>()) {
                const BrowserEntry entry = var.value<BrowserEntry>();
                if (entry.isFolder && !entry.nodeId.isEmpty()) {
                    Q_EMIT folderActivated(entry.nodeId);
                    return;
                }
                if (!entry.isFolder && !entry.presetName.isEmpty()) {
                    Q_EMIT presetDoubleClicked(entry.presetName);
                    return;
                }
            }
        }
    }
    QListView::mouseDoubleClickEvent(event);
}

void BrushListView::wheelEvent(QWheelEvent *event)
{
    if (event->modifiers() & Qt::ControlModifier) {
        const int delta = event->angleDelta().y();
        if (delta != 0) {
            Q_EMIT zoomDelta(delta > 0 ? 8 : -8);
            event->accept();
            return;
        }
    }
    QListView::wheelEvent(event);
}

void BrushListView::startDrag(Qt::DropActions /*supportedActions*/)
{
    const QModelIndexList indexes = selectedIndexes();
    if (indexes.isEmpty() || !model()) {
        return;
    }
    m_dragStarted = true;
    QMimeData *mime = model()->mimeData(indexes);
    auto *drag = new QDrag(this);
    drag->setMimeData(mime);

    const int count = indexes.size();
    QPixmap badge(128, 28);
    badge.fill(Qt::transparent);
    QPainter p(&badge);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setBrush(QColor(36, 56, 84, 225));
    p.setPen(QPen(QColor("#62b0ff"), 1.2));
    p.drawRoundedRect(1, 1, 126, 26, 6, 6);
    p.setPen(QColor(240, 246, 255));
    const QString label = (count == 1)
                              ? indexes.first().data(Qt::DisplayRole).toString()
                              : QStringLiteral("%1 items").arg(count);
    p.drawText(QRect(8, 0, 112, 28),
               Qt::AlignCenter,
               p.fontMetrics().elidedText(label, Qt::ElideRight, 112));
    p.end();
    drag->setPixmap(badge);
    drag->setHotSpot(QPoint(12, 14));
    drag->exec(Qt::MoveAction | Qt::CopyAction, Qt::MoveAction);
}

void BrushListView::clearDropVisuals()
{
    const bool changed = (m_dropInsertIndex != -1 || m_dropTargetFolderRow != -1 || m_delegate->dropHoverRow != -1);
    m_dropInsertIndex = -1;
    m_dropIndicatorRect = QRect();
    m_dropTargetFolderRow = -1;
    m_delegate->dropHoverRow = -1;
    if (changed) {
        viewport()->update();
    }
}

BrushListView::DropTarget BrushListView::computeDropTarget(const QPoint &pos) const
{
    DropTarget out;
    const QModelIndex idx = indexAt(pos);
    const int count = model() ? model()->rowCount() : 0;

    if (idx.isValid()) {
        const QRect rect = visualRect(idx);
        const bool isFolder = idx.data(RoleIsFolder).toBool();

        if (m_delegate->listMode) {
            const int edge = isFolder ? qMax(6, int(rect.height() * 0.24)) : rect.height() / 2;
            if (allowReorder && pos.y() < rect.top() + edge) {
                out.insertIndex = idx.row();
                out.indicatorRect = QRect(rect.left() + 4, rect.top() - 1, rect.width() - 8, 3);
                return out;
            }
            if (allowReorder && pos.y() > rect.bottom() - edge) {
                out.insertIndex = idx.row() + 1;
                out.indicatorRect = QRect(rect.left() + 4, rect.bottom() - 1, rect.width() - 8, 3);
                return out;
            }
            if (isFolder) {
                out.folderRow = idx.row();
                return out;
            }
            if (allowReorder) {
                out.insertIndex = idx.row() + 1;
                out.indicatorRect = QRect(rect.left() + 4, rect.bottom() - 1, rect.width() - 8, 3);
            }
            return out;
        } else {
            const int edge = isFolder ? qMax(10, int(rect.width() * 0.22)) : rect.width() / 2;
            if (allowReorder && pos.x() < rect.left() + edge) {
                out.insertIndex = idx.row();
                out.indicatorRect = QRect(rect.left() - 2, rect.top() + 4, 3, rect.height() - 8);
                return out;
            }
            if (allowReorder && pos.x() > rect.right() - edge) {
                out.insertIndex = idx.row() + 1;
                out.indicatorRect = QRect(rect.right() - 1, rect.top() + 4, 3, rect.height() - 8);
                return out;
            }
            if (isFolder) {
                out.folderRow = idx.row();
                return out;
            }
            if (allowReorder) {
                out.insertIndex = idx.row() + 1;
                out.indicatorRect = QRect(rect.right() - 1, rect.top() + 4, 3, rect.height() - 8);
            }
            return out;
        }
    }

    if (!allowReorder) {
        return out;
    }
    if (count > 0) {
        const QRect lastRect = visualRect(model()->index(count - 1, 0));
        out.insertIndex = count;
        out.indicatorRect = m_delegate->listMode
                                ? QRect(lastRect.left() + 4, lastRect.bottom() + 1, lastRect.width() - 8, 3)
                                : QRect(lastRect.right() + 1, lastRect.top() + 4, 3, lastRect.height() - 8);
        return out;
    }
    out.insertIndex = 0;
    return out;
}

void BrushListView::acceptDropAction(QDropEvent *event)
{
    if (event->modifiers() & Qt::ControlModifier) {
        event->setDropAction(Qt::CopyAction);
    } else {
        event->setDropAction(Qt::MoveAction);
    }
    event->accept();
}

void BrushListView::dragEnterEvent(QDragEnterEvent *event)
{
    if (BrushDragMime::decode(event->mimeData(), nullptr)) {
        acceptDropAction(event);
    } else {
        event->ignore();
    }
}

void BrushListView::dragMoveEvent(QDragMoveEvent *event)
{
    BrushDragPayload payload;
    if (!BrushDragMime::decode(event->mimeData(), &payload)) {
        event->ignore();
        return;
    }
    const DropTarget t = computeDropTarget(event->position().toPoint());

    if (t.folderRow >= 0) {
        const auto *m = qobject_cast<BrushListModel *>(model());
        const BrowserEntry *e = m ? m->entryAt(t.folderRow) : nullptr;
        if (e && payload.nodeIds.contains(e->nodeId)) {
            clearDropVisuals();
            event->ignore();
            return;
        }
    }
    if (t.folderRow < 0 && t.insertIndex < 0) {
        clearDropVisuals();
        event->ignore();
        return;
    }

    m_dropTargetFolderRow = t.folderRow;
    m_delegate->dropHoverRow = t.folderRow;
    m_dropInsertIndex = t.insertIndex;
    m_dropIndicatorRect = t.indicatorRect;
    viewport()->update();
    acceptDropAction(event);
}

void BrushListView::dragLeaveEvent(QDragLeaveEvent *event)
{
    clearDropVisuals();
    QListView::dragLeaveEvent(event);
}

void BrushListView::dropEvent(QDropEvent *event)
{
    BrushDragPayload payload;
    const bool ok = BrushDragMime::decode(event->mimeData(), &payload);
    const int folderRow = m_dropTargetFolderRow;
    const int insIdx = m_dropInsertIndex;
    clearDropVisuals();
    if (!ok) {
        event->ignore();
        return;
    }

    const bool isCopy = bool(event->modifiers() & Qt::ControlModifier);
    if (folderRow >= 0) {
        const auto *m = qobject_cast<BrushListModel *>(model());
        const BrowserEntry *e = m ? m->entryAt(folderRow) : nullptr;
        if (e && !e->nodeId.isEmpty()) {
            Q_EMIT droppedOnFolder(e->nodeId, payload, isCopy);
            acceptDropAction(event);
            return;
        }
    }
    if (insIdx >= 0 && allowReorder) {
        Q_EMIT droppedAtIndex(insIdx, payload, isCopy);
        acceptDropAction(event);
        return;
    }
    event->ignore();
}

void BrushListView::paintEvent(QPaintEvent *event)
{
    QListView::paintEvent(event);
    if (m_dropInsertIndex >= 0 && !m_dropIndicatorRect.isNull()) {
        QPainter painter(viewport());
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.fillRect(m_dropIndicatorRect, QColor("#38c6ff"));
    }
}

// ------------------------------------------------------------------
// BreadcrumbButton & BreadcrumbBar
// ------------------------------------------------------------------

BreadcrumbButton::BreadcrumbButton(const QString &folderId, const QString &label, bool current, QWidget *parent)
    : QPushButton(label, parent)
    , m_folderId(folderId)
    , m_current(current)
{
    setFlat(true);
    setCursor(Qt::PointingHandCursor);
    setAcceptDrops(!BrushBrowserStore::isVirtualPlace(folderId));
    setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    updateStyle();
    connect(this, &QPushButton::clicked, this, [this]() { Q_EMIT folderClicked(m_folderId); });
}

void BreadcrumbButton::updateStyle()
{
    if (m_dragHover) {
        setStyleSheet(QStringLiteral(
            "QPushButton { background: rgba(56, 198, 255, 70); "
            "border: 1px solid #38c6ff; border-radius: 4px; padding: 2px 7px; font-weight: bold; }"));
    } else if (m_current) {
        setStyleSheet(QStringLiteral(
            "QPushButton { background: rgba(255, 255, 255, 22); "
            "border: 1px solid rgba(255, 255, 255, 28); border-radius: 4px; "
            "padding: 2px 7px; font-weight: bold; }"));
    } else {
        setStyleSheet(QStringLiteral(
            "QPushButton { background: transparent; border: 1px solid transparent; "
            "border-radius: 4px; padding: 2px 6px; }"
            "QPushButton:hover { background: rgba(255, 255, 255, 16); }"));
    }
}

void BreadcrumbButton::dragEnterEvent(QDragEnterEvent *event)
{
    if (!BrushBrowserStore::isVirtualPlace(m_folderId) && BrushDragMime::decode(event->mimeData(), nullptr)) {
        m_dragHover = true;
        updateStyle();
        event->acceptProposedAction();
    } else {
        event->ignore();
    }
}

void BreadcrumbButton::dragLeaveEvent(QDragLeaveEvent * /*event*/)
{
    m_dragHover = false;
    updateStyle();
}

void BreadcrumbButton::dropEvent(QDropEvent *event)
{
    m_dragHover = false;
    updateStyle();
    BrushDragPayload payload;
    if (!BrushBrowserStore::isVirtualPlace(m_folderId) && BrushDragMime::decode(event->mimeData(), &payload)) {
        const bool isCopy = bool(event->modifiers() & Qt::ControlModifier);
        Q_EMIT droppedOnFolder(m_folderId, payload, isCopy);
        event->acceptProposedAction();
    } else {
        event->ignore();
    }
}

BreadcrumbBar::BreadcrumbBar(QWidget *parent)
    : QWidget(parent)
{
    m_layout = new QHBoxLayout(this);
    m_layout->setContentsMargins(2, 0, 2, 0);
    m_layout->setSpacing(2);
    m_layout->addStretch(1);
}

void BreadcrumbBar::setCrumbs(const QVector<QPair<QString, QString>> &crumbs)
{
    while (m_layout->count() > 0) {
        QLayoutItem *item = m_layout->takeAt(0);
        if (QWidget *w = item->widget()) {
            w->deleteLater();
        }
        delete item;
    }
    for (int i = 0; i < crumbs.size(); ++i) {
        if (i > 0) {
            auto *sep = new QLabel(QStringLiteral("▸"), this);
            sep->setStyleSheet(QStringLiteral("color: rgba(180, 185, 195, 140); padding: 0 1px;"));
            m_layout->addWidget(sep);
        }
        auto *btn = new BreadcrumbButton(crumbs[i].first, crumbs[i].second, i == crumbs.size() - 1, this);
        connect(btn, &BreadcrumbButton::folderClicked, this, &BreadcrumbBar::folderClicked);
        connect(btn, &BreadcrumbButton::droppedOnFolder, this, &BreadcrumbBar::droppedOnFolder);
        m_layout->addWidget(btn);
    }
    m_layout->addStretch(1);
}

// ------------------------------------------------------------------
// FolderTreeWidget
// ------------------------------------------------------------------

FolderTreeWidget::FolderTreeWidget(QWidget *parent)
    : QTreeWidget(parent)
{
    setHeaderHidden(true);
    setIndentation(14);
    setAnimated(true);
    setAcceptDrops(true);
    setDragEnabled(true);
    setDragDropMode(QAbstractItemView::DragDrop);
    setDefaultDropAction(Qt::MoveAction);
    setDropIndicatorShown(true);
    setExpandsOnDoubleClick(false);
    setContextMenuPolicy(Qt::CustomContextMenu);
    setMinimumWidth(0);

    m_expandTimer.setSingleShot(true);
    m_expandTimer.setInterval(450);
    connect(&m_expandTimer, &QTimer::timeout, this, &FolderTreeWidget::expandHoveredItem);
    connect(this, &QTreeWidget::itemClicked, this, &FolderTreeWidget::onItemClicked);
}

void FolderTreeWidget::onItemClicked(QTreeWidgetItem *item, int /*col*/)
{
    if (!item) return;
    const QString locId = item->data(0, TreeRoleId).toString();
    if (!locId.isEmpty()) {
        Q_EMIT locationSelected(locId);
    }
}

void FolderTreeWidget::expandHoveredItem()
{
    if (m_hoverItem) {
        m_hoverItem->setExpanded(true);
    }
}

void FolderTreeWidget::selectLocation(const QString &locId)
{
    const bool prev = blockSignals(true);
    if (QTreeWidgetItem *match = findItemById(locId)) {
        setCurrentItem(match);
        QTreeWidgetItem *parent = match->parent();
        while (parent) {
            parent->setExpanded(true);
            parent = parent->parent();
        }
    }
    blockSignals(prev);
}

QTreeWidgetItem *FolderTreeWidget::findItemById(const QString &locId) const
{
    QVector<QTreeWidgetItem *> queue;
    for (int i = 0; i < topLevelItemCount(); ++i) {
        queue.append(topLevelItem(i));
    }
    while (!queue.isEmpty()) {
        QTreeWidgetItem *item = queue.takeFirst();
        if (!item) continue;
        if (item->data(0, TreeRoleId).toString() == locId) {
            return item;
        }
        for (int i = 0; i < item->childCount(); ++i) {
            queue.append(item->child(i));
        }
    }
    return nullptr;
}

QSet<QString> FolderTreeWidget::expandedFolderIds() const
{
    QSet<QString> expanded;
    QVector<QTreeWidgetItem *> stack;
    for (int i = 0; i < topLevelItemCount(); ++i) {
        stack.append(topLevelItem(i));
    }
    while (!stack.isEmpty()) {
        QTreeWidgetItem *item = stack.takeLast();
        if (!item) continue;
        const QString locId = item->data(0, TreeRoleId).toString();
        if (!locId.isEmpty() && item->isExpanded()) {
            expanded.insert(locId);
        }
        for (int i = 0; i < item->childCount(); ++i) {
            stack.append(item->child(i));
        }
    }
    return expanded;
}

void FolderTreeWidget::startDrag(Qt::DropActions /*supportedActions*/)
{
    QTreeWidgetItem *item = currentItem();
    if (!item) return;
    const QString locId = item->data(0, TreeRoleId).toString();
    if (locId.isEmpty() || BrushBrowserStore::isVirtualPlace(locId)
        || locId == BrushBrowserStore::kRootId || locId == BrushBrowserStore::kTrashId) {
        return;
    }
    QTreeWidgetItem *parentItem = item->parent();
    const QString parentId = parentItem ? parentItem->data(0, TreeRoleId).toString() : BrushBrowserStore::kRootId;
    BrushDragPayload payload;
    payload.sourceFolder = parentId.isEmpty() ? BrushBrowserStore::kRootId : parentId;
    payload.nodeIds = {locId};

    auto *mime = new QMimeData();
    mime->setData(QString::fromLatin1(BrushDragMime::kMimeType), BrushDragMime::encode(payload));
    auto *drag = new QDrag(this);
    drag->setMimeData(mime);
    drag->exec(Qt::MoveAction | Qt::CopyAction, Qt::MoveAction);
}

void FolderTreeWidget::dragEnterEvent(QDragEnterEvent *event)
{
    if (BrushDragMime::decode(event->mimeData(), nullptr)) {
        event->acceptProposedAction();
    } else {
        event->ignore();
    }
}

void FolderTreeWidget::dragMoveEvent(QDragMoveEvent *event)
{
    BrushDragPayload payload;
    if (!BrushDragMime::decode(event->mimeData(), &payload)) {
        event->ignore();
        return;
    }
    QTreeWidgetItem *item = itemAt(event->position().toPoint());
    if (!item) {
        m_hoverItem = nullptr;
        m_expandTimer.stop();
        event->ignore();
        return;
    }
    const QString targetId = item->data(0, TreeRoleId).toString();
    if (targetId.isEmpty() || BrushBrowserStore::isVirtualPlace(targetId)) {
        m_hoverItem = nullptr;
        m_expandTimer.stop();
        event->ignore();
        return;
    }
    if (payload.nodeIds.contains(targetId)) {
        event->ignore();
        return;
    }
    if (item != m_hoverItem) {
        m_hoverItem = item;
        if (item->childCount() > 0 && !item->isExpanded()) {
            m_expandTimer.start();
        } else {
            m_expandTimer.stop();
        }
    }
    if (event->modifiers() & Qt::ControlModifier) {
        event->setDropAction(Qt::CopyAction);
    } else {
        event->setDropAction(Qt::MoveAction);
    }
    event->accept();
}

void FolderTreeWidget::dragLeaveEvent(QDragLeaveEvent *event)
{
    m_hoverItem = nullptr;
    m_expandTimer.stop();
    QTreeWidget::dragLeaveEvent(event);
}

void FolderTreeWidget::dropEvent(QDropEvent *event)
{
    m_expandTimer.stop();
    m_hoverItem = nullptr;
    BrushDragPayload payload;
    QTreeWidgetItem *item = itemAt(event->position().toPoint());
    if (!item || !BrushDragMime::decode(event->mimeData(), &payload)) {
        event->ignore();
        return;
    }
    const QString targetId = item->data(0, TreeRoleId).toString();
    if (targetId.isEmpty() || BrushBrowserStore::isVirtualPlace(targetId)) {
        event->ignore();
        return;
    }
    const bool isCopy = bool(event->modifiers() & Qt::ControlModifier);
    Q_EMIT droppedOnFolder(targetId, payload, isCopy);
    event->acceptProposedAction();
}
