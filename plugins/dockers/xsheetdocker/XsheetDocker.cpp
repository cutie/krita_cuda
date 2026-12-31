/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "XsheetDocker.h"

#include <QComboBox>
#include <QContextMenuEvent>
#include <QDoubleSpinBox>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QKeyEvent>
#include <QLabel>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QToolButton>
#include <QUuid>
#include <QVBoxLayout>
#include <functional>

#include <KoDockFactoryBase.h>
#include <KoDockRegistry.h>
#include <kconfiggroup.h>
#include <klocalizedstring.h>
#include <ksharedconfig.h>
#include <kpluginfactory.h>
#include <kundo2command.h>

#include <KisLevelCast.h>
#include <KisSpriteDrawingMenu.h>
#include <KisSpriteLayer.h>
#include <KisViewManager.h>
#include <KisXsheetTimingOps.h>
#include <animation/KisFrameDisplayProxy.h>
#include <canvas/KisCanvasAnimationState.h>
#include <kis_action.h>
#include <kis_action_manager.h>
#include <kis_paint_device_frames_interface.h>
#include <kis_command_utils.h>
#include <kis_group_layer.h>
#include <kis_image.h>
#include <kis_image_animation_interface.h>
#include <kis_keyframe_channel.h>
#include <kis_layer_utils.h>
#include <kis_node_manager.h>
#include <kis_paint_layer.h>
#include <kis_processing_applicator.h>
#include <kis_raster_keyframe_channel.h>
#include <kis_scalar_keyframe_channel.h>
#include <kis_time_span.h>

namespace {

int activeDisplayTime(KisCanvas2 *canvas)
{
    if (!canvas) return 0;
    if (KisCanvasAnimationState *st = canvas->animationState()) {
        if (st->playbackState() == PlaybackState::PLAYING && st->displayProxy()) {
            return st->displayProxy()->activeFrame();
        }
    }
    KisImageSP img = canvas->image();
    return (img && img->animationInterface()) ? img->animationInterface()->currentUITime() : 0;
}

KisGroupLayer *activeOpenSubXsheet(KisImageSP img)
{
    if (!img || !KisLevelViewController::instance()->isInLevelView(img)) return nullptr;
    KisNodeSP lvl = KisLevelViewController::instance()->activeLevel(img);
    return qobject_cast<KisGroupLayer *>(lvl.data());
}

bool isIgnoredXsheetGuide(const KisNode *node)
{
    if (!node) return true;
    const QString name = node->name();
    return name.contains(QStringLiteral("[crop]"), Qt::CaseInsensitive)
        || name.contains(QStringLiteral("[bubble]"), Qt::CaseInsensitive)
        || name.contains(QStringLiteral("[foil]"), Qt::CaseInsensitive)
        || name.contains(QStringLiteral("[censor]"), Qt::CaseInsensitive)
        || name.contains(QStringLiteral("[ignore]"), Qt::CaseInsensitive)
        || name.contains(QStringLiteral("[fx:"), Qt::CaseInsensitive);
}

void collectSceneColumns(const KisNode *parent, QVector<KisNodeSP> &out)
{
    if (!parent) return;
    for (KisNodeSP c = parent->firstChild(); c; c = c->nextSibling()) {
        if (KisLevelCast::isLevelsRoot(c.data()) || isIgnoredXsheetGuide(c.data())) continue;
        if (qobject_cast<KisSpriteLayer *>(c.data()) || qobject_cast<KisPaintLayer *>(c.data())) {
            out.append(c);
        } else if (qobject_cast<KisGroupLayer *>(c.data())) {
            collectSceneColumns(c.data(), out);
        }
    }
}

quint64 nodeContentSig(const KisNode *node, int depth = 0)
{
    if (!node || depth >= 8) return 0;
    quint64 h = 1469598103934665603ULL;
    if (const auto *sp = qobject_cast<const KisSpriteLayer *>(node)) {
        if (KisNodeSP set = sp->drawingSet()) {
            h ^= nodeContentSig(set.data(), depth + 1) + 0x9e3779b97f4a7c15ULL;
        }
    } else if (KisPaintDeviceSP dev = node->paintDevice()) {
        h ^= quint64(dev->sequenceNumber()) + 0x9e3779b97f4a7c15ULL;
    }
    for (KisNodeSP c = node->firstChild(); c; c = c->nextSibling()) {
        h ^= nodeContentSig(c.data(), depth + 1) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    }
    return h;
}

QColor columnFillColor(const KisNode *node)
{
    if (auto *sp = qobject_cast<const KisSpriteLayer *>(node)) {
        return sp->isSymbolGroup() ? QColor(140, 96, 152, 110) : QColor(86, 148, 96, 110);
    }
    return QColor(82, 132, 144, 95);
}

QColor columnHeaderColor(const KisNode *node)
{
    if (auto *sp = qobject_cast<const KisSpriteLayer *>(node)) {
        return sp->isSymbolGroup() ? QColor(112, 74, 128) : QColor(64, 118, 72);
    }
    return QColor(64, 102, 116);
}

} // namespace

// =========================================================================
// XsheetGridWidget
// =========================================================================

XsheetGridWidget::XsheetGridWidget(QWidget *parent)
    : QWidget(parent)
{
    setAcceptDrops(true);
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);

    m_inlineEdit = new QLineEdit(this);
    m_inlineEdit->hide();
    connect(m_inlineEdit, &QLineEdit::returnPressed, this, &XsheetGridWidget::commitInlineEdit);
    connect(m_inlineEdit, &QLineEdit::editingFinished, this, [this]() {
        if (m_inlineEdit->isVisible()) cancelInlineEdit();
    });

    m_hoverTimer.setSingleShot(true);
    m_hoverTimer.setInterval(300);
    connect(&m_hoverTimer, &QTimer::timeout, this, &XsheetGridWidget::showScheduledHoverPreview);
}

void XsheetGridWidget::setCanvas(KisCanvas2 *canvas)
{
    m_canvas = canvas;
    m_selCol = -1;
    m_selCols.clear();
    m_selRowStart = -1;
    m_selRowEnd = -1;
    m_headerThumbCache.clear();
    m_hoverThumbCache.clear();
    hideHoverPreview();
    rebuildColumns();
}

void XsheetGridWidget::clearThumbnailCache()
{
    m_headerThumbCache.clear();
    m_hoverThumbCache.clear();
    m_levelDrawingsCache.clear();
    m_drawingLabelCache.clear();
    invalidateGridCache();
}

void XsheetGridWidget::invalidateGridCache()
{
    m_gridCacheDirty = true;
}

QRect XsheetGridWidget::rowRect(int row) const
{
    if (row < 0) return QRect();
    return QRect(0, HEADER_H + row * ROW_H, width(), ROW_H);
}

void XsheetGridWidget::updatePlayhead()
{
    const int cur = activeDisplayTime(m_canvas);
    if (cur == m_lastPlayheadRow) return;
    const int oldRow = m_lastPlayheadRow;
    m_lastPlayheadRow = cur;
    if (oldRow >= 0) update(rowRect(oldRow));
    if (cur >= 0) update(rowRect(cur));
}

bool XsheetGridWidget::selectedRowSpan(int &startRow, int &endRow, KisNodeSP &node) const
{
    node.clear();
    if (m_selCol >= 0 && m_selCol < m_columns.size()) {
        node = m_columns[m_selCol];
    } else if (viewManager() && viewManager()->activeNode()) {
        node = viewManager()->activeNode();
    }
    if (!node) return false;

    if (m_selRowStart >= 0 && m_selRowEnd >= 0 && m_selRowStart != m_selRowEnd) {
        startRow = qMin(m_selRowStart, m_selRowEnd);
        endRow = qMax(m_selRowStart, m_selRowEnd);
        return true;
    }
    if (auto *ch = dynamic_cast<KisRasterKeyframeChannel *>(node->getKeyframeChannel(KisKeyframeChannel::Raster.id()))) {
        const QSet<int> times = ch->allKeyframeTimes();
        if (!times.isEmpty()) {
            startRow = *std::min_element(times.begin(), times.end());
            endRow = *std::max_element(times.begin(), times.end());
            return endRow >= startRow;
        }
    }
    return false;
}

QString XsheetGridWidget::cachedDrawingLabel(KisImageSP img, KisNodeSP set, int drawingId) const
{
    if (!set) return QString::number(drawingId + 1);
    const QString setUuid = set->uuid().toString();
    const QString key = setUuid + QLatin1Char(':') + QString::number(drawingId);
    auto it = m_drawingLabelCache.constFind(key);
    if (it != m_drawingLabelCache.constEnd()) {
        return it.value();
    }
    auto dit = m_levelDrawingsCache.constFind(setUuid);
    if (dit == m_levelDrawingsCache.constEnd()) {
        dit = m_levelDrawingsCache.insert(setUuid, KisLevelCast::levelDrawings(set));
    }
    const int ord = dit.value().indexOf(drawingId);
    const QString lbl = KisLevelCast::drawingLabel(img, set, drawingId, ord);
    m_drawingLabelCache.insert(key, lbl);
    return lbl;
}

QPixmap XsheetGridWidget::columnHeaderThumb(KisNodeSP node, int curTime)
{
    if (!node) return QPixmap();
    const QString key = node->uuid().toString();
    KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(node.data());
    const int d = sp ? sp->drawingAt(curTime) : -1;
    const quint64 sig = nodeContentSig(node.data()) ^ (quint64(d + 16) << 32) ^ quint64(curTime);

    auto it = m_headerThumbCache.constFind(key);
    if (it != m_headerThumbCache.constEnd() && it.value().first == sig) {
        return it.value().second;
    }

    QImage imgThumb;
    constexpr int tw = COL_W - 8;
    constexpr int th = 40;
    if (sp) {
        int showD = d;
        if (showD < 0) {
            const QList<int> drws = sp->drawings();
            if (!drws.isEmpty()) showD = drws.first();
        }
        if (showD >= 0) {
            imgThumb = sp->drawingThumbnail(showD, tw);
        }
    } else if (KisPaintDeviceSP dev = node->paintDevice()) {
        const QRect b = dev->exactBounds();
        if (!b.isEmpty()) {
            const qreal k = qMin<qreal>(1.0, qreal(tw) / qMax(b.width(), b.height()));
            imgThumb = dev->createThumbnailUncached(qMax(1, qRound(b.width() * k)),
                                                    qMax(1, qRound(b.height() * k)), b, 4.0);
        }
    } else {
        imgThumb = node->createThumbnail(tw, th, Qt::KeepAspectRatio);
    }

    QPixmap pm(tw, th);
    pm.fill(QColor(230, 232, 236));
    QPainter tp(&pm);
    // Light animation-paper checkerboard (OpenToonz / Krita Layers style) so black ink & light colors both pop!
    for (int y = 0; y < th; y += 6) {
        for (int x = 0; x < tw; x += 6) {
            if (((x / 6) + (y / 6)) & 1) tp.fillRect(x, y, 6, 6, QColor(204, 208, 216));
        }
    }
    if (!imgThumb.isNull()) {
        QImage scaled = imgThumb.scaled(tw - 2, th - 2, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        tp.drawImage((tw - scaled.width()) / 2, (th - scaled.height()) / 2, scaled);
    }
    tp.end();
    m_headerThumbCache.insert(key, qMakePair(sig, pm));
    return pm;
}

void XsheetGridWidget::hideHoverPreview()
{
    m_hoverTimer.stop();
    m_pendingHoverRow = -1;
    m_pendingHoverCol = -1;
    m_hoverRow = -1;
    m_hoverCol = -1;
    m_hoverDrawingId = -999;
    if (m_hoverPopup) {
        m_hoverPopup->hide();
    }
}

void XsheetGridWidget::scheduleHoverPreview(const QPoint &localPos)
{
    const int r = rowAtY(localPos.y());
    const int c = colAtX(localPos.x());
    if (r < 0 || c < 0 || c >= m_columns.size()) {
        hideHoverPreview();
        return;
    }
    if (r == m_pendingHoverRow && c == m_pendingHoverCol) {
        return;
    }
    m_pendingHoverRow = r;
    m_pendingHoverCol = c;
    // Only restart debounce timer — never move/repaint X11 popup while cursor is sweeping!
    m_hoverTimer.start();
}

void XsheetGridWidget::showScheduledHoverPreview()
{
    const int r = m_pendingHoverRow;
    const int c = m_pendingHoverCol;
    if (r < 0 || c < 0 || c >= m_columns.size()) {
        hideHoverPreview();
        return;
    }

    KisImageSP img = image();
    if (!img) return;
    KisNodeSP node = m_columns[c];
    KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(node.data());
    int drawingId = -1;
    QString caption;

    if (sp) {
        drawingId = sp->drawingAt(r);
        if (drawingId < 0) {
            hideHoverPreview();
            return;
        }
        KisNodeSP set = sp->drawingSet();
        const QList<int> allD = set ? KisLevelCast::levelDrawings(set) : QList<int>();
        const QString lbl = set ? KisLevelCast::drawingLabel(img, set, drawingId, allD.indexOf(drawingId)) : QString::number(drawingId + 1);
        caption = QStringLiteral("%1 · %2").arg(node->name(), lbl);
    } else if (auto *rch = dynamic_cast<KisRasterKeyframeChannel *>(node->getKeyframeChannel(KisKeyframeChannel::Raster.id()))) {
        KisRasterKeyframeSP kf = rch->activeKeyframeAt<KisRasterKeyframe>(r);
        if (!kf || !node->paintDevice() || !node->paintDevice()->framesInterface()) {
            hideHoverPreview();
            return;
        }
        drawingId = kf->frameID();
        caption = QStringLiteral("%1 · #%2").arg(node->name()).arg(drawingId + 1);
    } else {
        hideHoverPreview();
        return;
    }

    // If still hovering the exact same drawing (e.g. held frames in the same column), don't move or redraw!
    if (c == m_hoverCol && drawingId == m_hoverDrawingId && m_hoverPopup && m_hoverPopup->isVisible()) {
        m_hoverRow = r;
        return;
    }
    m_hoverRow = r;
    m_hoverCol = c;
    m_hoverDrawingId = drawingId;

    const QString cacheKey = QStringLiteral("%1:%2:%3").arg(node->uuid().toString()).arg(drawingId).arg(nodeContentSig(node.data()));
    QPixmap card = m_hoverThumbCache.value(cacheKey);
    if (card.isNull()) {
        QImage thumb;
        if (sp) {
            thumb = sp->drawingThumbnail(drawingId, 112);
        } else if (node->paintDevice() && node->paintDevice()->framesInterface()) {
            KisPaintDeviceSP tmp = new KisPaintDevice(node->paintDevice()->colorSpace());
            node->paintDevice()->framesInterface()->writeFrameToDevice(drawingId, tmp);
            const QRect b = tmp->exactBounds();
            if (!b.isEmpty()) {
                const qreal k = qMin<qreal>(1.0, 112.0 / qMax(b.width(), b.height()));
                thumb = tmp->createThumbnailUncached(qMax(1, qRound(b.width() * k)), qMax(1, qRound(b.height() * k)), b, 4.0);
            }
        }
        if (thumb.isNull()) {
            hideHoverPreview();
            return;
        }
        card = QPixmap(120, 134);
        card.fill(QColor(34, 37, 43));
        QPainter cp(&card);
        cp.fillRect(0, 0, 120, 116, QColor(230, 232, 236));
        for (int y = 0; y < 116; y += 8) {
            for (int x = 0; x < 120; x += 8) {
                if (((x / 8) + (y / 8)) & 1) cp.fillRect(x, y, 8, 8, QColor(204, 208, 216));
            }
        }
        QImage scaled = thumb.scaled(112, 112, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        cp.drawImage((120 - scaled.width()) / 2, (116 - scaled.height()) / 2, scaled);
        cp.setPen(QColor(225, 230, 240));
        QFont f = cp.font();
        f.setPointSize(8);
        cp.setFont(f);
        cp.drawText(QRect(2, 117, 116, 16), Qt::AlignCenter, cp.fontMetrics().elidedText(caption, Qt::ElideRight, 116));
        cp.end();
        if (m_hoverThumbCache.size() > 64) m_hoverThumbCache.clear();
        m_hoverThumbCache.insert(cacheKey, card);
    }

    if (!m_hoverPopup) {
        m_hoverPopup = new QLabel(nullptr, Qt::ToolTip | Qt::FramelessWindowHint);
        m_hoverPopup->setAttribute(Qt::WA_ShowWithoutActivating);
        m_hoverPopup->setStyleSheet(QStringLiteral(
            "QLabel { background: #22252b; border: 1px solid #5a6270; border-radius: 4px; padding: 4px; }"));
    }

    m_hoverPopup->setPixmap(card);
    m_hoverPopup->adjustSize();
    // Anchor discretely to the cell's top-right edge (never chases cursor pixels)
    const QRect cr = cellRect(r, c);
    const QPoint anchor = mapToGlobal(QPoint(cr.right() + 8, cr.top()));
    if (!m_hoverPopup->isVisible() || (m_hoverPopup->pos() - anchor).manhattanLength() > 40) {
        m_hoverPopup->move(anchor);
    }
    m_hoverPopup->show();
}

KisImageSP XsheetGridWidget::image() const
{
    return m_canvas ? KisImageSP(m_canvas->image()) : KisImageSP();
}

KisViewManager *XsheetGridWidget::viewManager() const
{
    return m_canvas ? m_canvas->imageView()->viewManager() : nullptr;
}

void XsheetGridWidget::rebuildColumns()
{
    m_columns.clear();
    if (KisImageSP img = image()) {
        if (KisGroupLayer *sub = activeOpenSubXsheet(img)) {
            collectSceneColumns(sub, m_columns);
        } else {
            collectSceneColumns(img->rootLayer().data(), m_columns);
        }
    }
    if (m_selCol >= m_columns.size()) {
        m_selCol = m_columns.size() - 1;
    }
    for (auto it = m_selCols.begin(); it != m_selCols.end();) {
        if (*it < 0 || *it >= m_columns.size()) it = m_selCols.erase(it);
        else ++it;
    }
    m_levelDrawingsCache.clear();
    m_drawingLabelCache.clear();
    invalidateGridCache();
    updateGeometrySize();
    update();
}

int XsheetGridWidget::totalRows() const
{
    int maxRow = 48;
    if (KisImageSP img = image()) {
        const KisTimeSpan span = img->animationInterface()->documentPlaybackRange();
        if (span.isValid() && !span.isInfinite()) {
            maxRow = qMax(maxRow, span.end() + 24);
        }
        maxRow = qMax(maxRow, img->animationInterface()->currentUITime() + 24);
        for (const KisNodeSP &n : m_columns) {
            if (auto *ch = dynamic_cast<KisRasterKeyframeChannel *>(n->getKeyframeChannel(KisKeyframeChannel::Raster.id()))) {
                maxRow = qMax(maxRow, ch->lastKeyframeTime() + 24);
            }
        }
    }
    return maxRow;
}

void XsheetGridWidget::updateGeometrySize()
{
    // Include one extra right-hand "+" drop column for spawning new sprite columns
    const int w = GUTTER_W + (m_columns.size() + 1) * COL_W + 12;
    const int h = HEADER_H + totalRows() * ROW_H + 12;
    setMinimumSize(w, h);
    resize(w, h);
}

int XsheetGridWidget::rowAtY(int y) const
{
    if (y < HEADER_H) return -1;
    return (y - HEADER_H) / ROW_H;
}

int XsheetGridWidget::colAtX(int x) const
{
    if (x < GUTTER_W) return -1;
    return (x - GUTTER_W) / COL_W;
}

QRect XsheetGridWidget::cellRect(int row, int col) const
{
    return QRect(GUTTER_W + col * COL_W, HEADER_H + row * ROW_H, COL_W, ROW_H);
}

QRect XsheetGridWidget::extenderHandleRect() const
{
    if (m_selCol < 0 || m_selCol >= m_columns.size() || m_selRowStart < 0) return QRect();
    const int r1 = qMax(m_selRowStart, m_selRowEnd);
    const QRect r = cellRect(r1, m_selCol);
    return QRect(r.right() - 16, r.bottom() - 5, 16, 10);
}

QRect XsheetGridWidget::upperExtenderHandleRect() const
{
    if (m_selCol < 0 || m_selCol >= m_columns.size() || m_selRowStart < 0) return QRect();
    const int r0 = qMin(m_selRowStart, m_selRowEnd);
    if (r0 <= 0) return QRect();
    const QRect r = cellRect(r0, m_selCol);
    return QRect(r.right() - 16, r.top() - 5, 16, 10);
}

QRect XsheetGridWidget::moveHandleRect() const
{
    if (m_selCol < 0 || m_selCol >= m_columns.size() || m_selRowStart < 0) return QRect();
    const int r0 = qMin(m_selRowStart, m_selRowEnd);
    const int r1 = qMax(m_selRowStart, m_selRowEnd);
    const QRect top = cellRect(r0, m_selCol);
    const QRect bot = cellRect(r1, m_selCol);
    return QRect(top.left(), top.top(), 8, bot.bottom() - top.top() + 1);
}

void XsheetGridWidget::renderStaticGrid(QPainter &p, const QRect &clip, KisImageSP img, int rows, const KisTimeSpan &clipSpan)
{
    p.fillRect(clip, QColor(36, 38, 42));

    const int rStart = qMax(0, (clip.top() - HEADER_H) / ROW_H - 1);
    const int rEnd = qMin(rows - 1, (clip.bottom() - HEADER_H) / ROW_H + 1);

    // 1. Draw Columns (Cells)
    for (int col = 0; col < m_columns.size(); ++col) {
        const int x0 = GUTTER_W + col * COL_W;
        if (x0 + COL_W < clip.left() || x0 > clip.right()) continue;

        KisNodeSP node = m_columns[col];
        KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(node.data());
        auto *rch = dynamic_cast<KisRasterKeyframeChannel *>(node->getKeyframeChannel(KisKeyframeChannel::Raster.id()));
        const QColor fillCol = columnFillColor(node.data());

        for (int r = rStart; r <= rEnd; ++r) {
            const QRect cr = cellRect(r, col);

            bool hasExposure = false;
            bool isKeyStart = false;
            bool isNoDrawing = false;
            QString label;

            if (sp) {
                const int d = sp->drawingAt(r);
                isKeyStart = rch && !rch->keyframeAt(r).isNull();
                if (d == KisSpriteLayer::NoDrawing) {
                    isNoDrawing = true;
                } else if (d >= 0) {
                    hasExposure = true;
                    if (isKeyStart || r == 0) {
                        label = cachedDrawingLabel(img, sp->drawingSet(), d);
                    }
                }
            } else if (rch) {
                isKeyStart = !rch->keyframeAt(r).isNull();
                KisRasterKeyframeSP active = rch->activeKeyframeAt<KisRasterKeyframe>(r);
                hasExposure = !active.isNull();
                if (isKeyStart && active) {
                    label = QStringLiteral("#%1").arg(active->frameID() + 1);
                }
            } else {
                hasExposure = true;
                if (r == 0) label = QStringLiteral("static");
            }

            // Cell background
            if (hasExposure) {
                p.fillRect(cr, fillCol);
            } else if (isNoDrawing) {
                p.fillRect(cr, QColor(42, 44, 48));
            } else {
                p.fillRect(cr, (r % 2 == 0) ? QColor(34, 36, 40) : QColor(38, 40, 44));
            }

            // Selection highlight
            if (col == m_selCol && m_selRowStart >= 0) {
                const int s0 = qMin(m_selRowStart, m_selRowEnd);
                const int s1 = qMax(m_selRowStart, m_selRowEnd);
                if (r >= s0 && r <= s1) {
                    p.fillRect(cr, QColor(100, 175, 255, 85));
                }
            }

            // Drop preview highlight
            if (col == m_dropCol && r == m_dropRow) {
                p.fillRect(cr, QColor(90, 220, 120, 110));
            }

            // Grid lines (bold every 6 & 12 frames like traditional Xsheets)
            const QColor gridCol = (r % 12 == 0) ? QColor(115, 120, 130)
                                 : (r % 6 == 0)  ? QColor(78, 82, 92)
                                                 : QColor(52, 55, 62);
            p.setPen(gridCol);
            p.drawLine(cr.left(), cr.top(), cr.right(), cr.top());
            p.setPen(QColor(58, 62, 70));
            p.drawLine(cr.right(), cr.top(), cr.right(), cr.bottom());

            // Drawing label on keyframe start, OR vertical hold line (|) through held frames!
            if (hasExposure) {
                if (isKeyStart || r == 0) {
                    p.setPen(QColor(235, 240, 245));
                    p.drawText(cr.adjusted(5, 0, -14, 0), Qt::AlignVCenter | Qt::AlignLeft, label);
                } else {
                    // Signature OpenToonz vertical hold line
                    p.setPen(QPen(QColor(220, 230, 235, 140), 1.2));
                    const int cx = cr.left() + 14;
                    p.drawLine(cx, cr.top(), cx, cr.bottom());
                }
            } else if (isNoDrawing && isKeyStart) {
                p.setPen(QColor(150, 155, 165));
                p.drawText(cr.adjusted(5, 0, -4, 0), Qt::AlignVCenter | Qt::AlignLeft, QStringLiteral("—"));
            }

            // Pose keyframe diamond on right edge for Sprite layers
            if (sp && sp->hasPoseKeyAt(r)) {
                const QPoint c(cr.right() - 7, cr.center().y());
                QPolygon diam;
                diam << QPoint(c.x(), c.y() - 4) << QPoint(c.x() + 4, c.y())
                     << QPoint(c.x(), c.y() + 4) << QPoint(c.x() - 4, c.y());
                p.setPen(Qt::NoPen);
                p.setBrush(QColor(255, 180, 50));
                p.drawPolygon(diam);
            }
        }
    }

    // Right-hand "+" drop column for creating a new Sprite column
    {
        const int plusX = GUTTER_W + m_columns.size() * COL_W;
        const QRect plusCol(plusX, HEADER_H, COL_W, rows * ROW_H);
        p.fillRect(plusCol, (m_dropCol == m_columns.size()) ? QColor(80, 175, 100, 80) : QColor(30, 32, 36));
        p.setPen(QPen(QColor(70, 74, 82), 1, Qt::DashLine));
        p.drawLine(plusX + COL_W, HEADER_H, plusX + COL_W, HEADER_H + rows * ROW_H);
    }

    // Smart-Tab Extender Handles (bottom-right + top-right) & Left-Edge Move Handle (OpenToonz style!)
    const QRect moveH = moveHandleRect();
    if (!moveH.isEmpty()) {
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(255, 200, 80, 210));
        p.drawRect(moveH);
        if (m_draggingMoveCells && m_moveTargetDelta != 0) {
            const int s0 = qMin(m_selRowStart, m_selRowEnd) + m_moveTargetDelta;
            const int s1 = qMax(m_selRowStart, m_selRowEnd) + m_moveTargetDelta;
            if (s0 >= 0) {
                QRect preview = cellRect(s0, m_selCol) | cellRect(s1, m_selCol);
                p.setPen(QPen(QColor(255, 200, 80), 1.5, Qt::DashLine));
                p.setBrush(QColor(255, 200, 80, 45));
                p.drawRect(preview);
            }
        }
    }

    const QRect ext = extenderHandleRect();
    if (!ext.isEmpty()) {
        p.setPen(QColor(255, 255, 255, 220));
        p.setBrush(QColor(70, 150, 235));
        p.drawRoundedRect(ext, 2, 2);
        if (m_draggingExtender && m_extenderTargetRow >= 0) {
            const int s1 = qMax(m_selRowStart, m_selRowEnd);
            if (m_extenderTargetRow > s1) {
                QRect preview = cellRect(s1 + 1, m_selCol) | cellRect(m_extenderTargetRow, m_selCol);
                p.setPen(QPen(QColor(110, 200, 255), 1.5, Qt::DashLine));
                p.setBrush(QColor(110, 200, 255, 45));
                p.drawRect(preview);
            }
        }
    }

    const QRect uext = upperExtenderHandleRect();
    if (!uext.isEmpty()) {
        p.setPen(QColor(255, 255, 255, 200));
        p.setBrush(QColor(70, 150, 235, 190));
        p.drawRoundedRect(uext, 2, 2);
        if (m_draggingUpperExtender && m_extenderTargetRow >= 0) {
            const int s0 = qMin(m_selRowStart, m_selRowEnd);
            if (m_extenderTargetRow < s0) {
                QRect preview = cellRect(m_extenderTargetRow, m_selCol) | cellRect(s0 - 1, m_selCol);
                p.setPen(QPen(QColor(110, 200, 255), 1.5, Qt::DashLine));
                p.setBrush(QColor(110, 200, 255, 45));
                p.drawRect(preview);
            }
        }
    }

    // 2. Left Frame Gutter (with OpenToonz Play Range bar + Start/End triangle markers!)
    const bool hasRange = clipSpan.isValid() && !clipSpan.isInfinite();
    const int pr0 = hasRange ? clipSpan.start() : 0;
    const int pr1 = hasRange ? clipSpan.end() : -1;
    for (int r = rStart; r <= rEnd; ++r) {
        const QRect gr(0, HEADER_H + r * ROW_H, GUTTER_W, ROW_H);
        const bool inRange = clipSpan.isValid() && clipSpan.contains(r);
        p.fillRect(gr, inRange ? QColor(52, 56, 64) : QColor(34, 36, 40));
        if (hasRange && r >= pr0 && r <= pr1) {
            p.fillRect(QRect(2, gr.top(), 8, ROW_H), QColor(85, 175, 110, 145));
        }
        if (hasRange && r == pr0) {
            QPolygon tri;
            tri << QPoint(2, gr.top() + 2) << QPoint(12, gr.top() + 2) << QPoint(7, gr.top() + 11);
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(110, 235, 140));
            p.drawPolygon(tri);
        }
        if (hasRange && r == pr1) {
            QPolygon tri;
            tri << QPoint(2, gr.bottom() - 2) << QPoint(12, gr.bottom() - 2) << QPoint(7, gr.bottom() - 11);
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(110, 235, 140));
            p.drawPolygon(tri);
        }
        p.setBrush(Qt::NoBrush);
        p.setPen(QColor(68, 72, 80));
        p.drawLine(gr.left(), gr.top(), gr.right(), gr.top());
        p.drawLine(gr.right(), gr.top(), gr.right(), gr.bottom());

        p.setPen(r % 6 == 0 ? QColor(225, 230, 240) : QColor(150, 155, 165));
        p.drawText(gr.adjusted(13, 0, -5, 0), Qt::AlignVCenter | Qt::AlignRight, QString::number(r));
    }
}

void XsheetGridWidget::renderPlayheadRow(QPainter &p, int row, const QRect &clip)
{
    if (row < 0) return;
    const QRect rr = rowRect(row).intersected(clip);
    if (rr.isEmpty()) return;

    // Translucent playhead tint across cells
    const int colsRight = GUTTER_W + m_columns.size() * COL_W;
    const QRect cellBand = QRect(GUTTER_W, HEADER_H + row * ROW_H, colsRight - GUTTER_W, ROW_H).intersected(clip);
    if (!cellBand.isEmpty()) {
        p.fillRect(cellBand, QColor(220, 165, 55, 55));
    }

    // Solid amber gutter marker for current frame
    const QRect gr(0, HEADER_H + row * ROW_H, GUTTER_W, ROW_H);
    if (gr.intersects(clip)) {
        p.fillRect(gr, QColor(205, 140, 35));
        p.setPen(QColor(68, 72, 80));
        p.drawLine(gr.left(), gr.top(), gr.right(), gr.top());
        p.drawLine(gr.right(), gr.top(), gr.right(), gr.bottom());
        p.setPen(Qt::black);
        p.drawText(gr.adjusted(13, 0, -5, 0), Qt::AlignVCenter | Qt::AlignRight, QString::number(row));
    }
}

void XsheetGridWidget::renderHeader(QPainter &p, const QRect &clip, int curTime)
{
    Q_UNUSED(clip);
    // 3. Top Column Headers (Title + Live Thumbnail + Opacity Bar + [V][L][O] pills)
    p.fillRect(QRect(0, 0, GUTTER_W, HEADER_H), QColor(42, 44, 50));
    p.setPen(QColor(165, 170, 180));
    p.drawText(QRect(0, 0, GUTTER_W, HEADER_H), Qt::AlignCenter, i18n("Frm"));

    KisNodeSP activeNode = viewManager() ? viewManager()->activeNode() : KisNodeSP();
    for (int col = 0; col < m_columns.size(); ++col) {
        const QRect hr(GUTTER_W + col * COL_W, 0, COL_W, HEADER_H);
        KisNodeSP node = m_columns[col];
        const bool isActive = (node == activeNode);
        const bool isMultiSel = m_selCols.contains(col);

        p.fillRect(hr, columnHeaderColor(node.data()));
        if (isActive || isMultiSel) {
            p.setPen(QPen(isActive ? QColor(255, 215, 90) : QColor(120, 195, 255), 2.0));
            p.drawRect(hr.adjusted(1, 1, -1, -1));
        } else {
            p.setPen(QColor(30, 32, 36));
            p.drawRect(hr);
        }

        // Column title (top 18px)
        p.setPen(Qt::white);
        const QString title = fontMetrics().elidedText(node->name(), Qt::ElideRight, COL_W - 8);
        p.drawText(QRect(hr.left() + 4, hr.top() + 2, COL_W - 8, 16), Qt::AlignLeft | Qt::AlignVCenter, title);

        // Live column thumbnail (OpenToonz ColumnArea::DrawHeader::drawThumbnail)
        const QPixmap thumb = columnHeaderThumb(node, curTime);
        if (!thumb.isNull()) {
            const QRect tr(hr.left() + 4, hr.top() + 19, COL_W - 8, 40);
            p.drawPixmap(tr.topLeft(), thumb);
            p.setPen(QColor(24, 26, 30));
            p.drawRect(tr);
        }

        // Thin opacity bar under thumbnail
        const QRect opTrack(hr.left() + 4, hr.top() + 61, COL_W - 8, 4);
        p.fillRect(opTrack, QColor(28, 30, 34));
        const int opW = qRound(opTrack.width() * (qreal(node->opacity()) / 255.0));
        p.fillRect(QRect(opTrack.left(), opTrack.top(), opW, opTrack.height()), QColor(120, 200, 245));

        // Mini toggle pills: [V] visible, [L] locked, [O] onion
        auto drawPill = [&](int idx, const QString &txt, bool on, const QColor &onCol) {
            const QRect pr(hr.left() + 4 + idx * 25, hr.bottom() - 20, 22, 16);
            p.fillRect(pr, on ? onCol : QColor(36, 38, 42, 170));
            p.setPen(on ? Qt::black : QColor(175, 180, 190));
            p.drawText(pr, Qt::AlignCenter, txt);
        };
        const auto *pl = qobject_cast<const KisPaintLayer *>(node.data());
        drawPill(0, QStringLiteral("V"), node->visible(), QColor(150, 225, 160));
        drawPill(1, QStringLiteral("L"), node->userLocked(), QColor(235, 115, 115));
        drawPill(2, QStringLiteral("O"), pl && pl->onionSkinEnabled(), QColor(245, 195, 95));
    }

    // "+" column header
    {
        const QRect hr(GUTTER_W + m_columns.size() * COL_W, 0, COL_W, HEADER_H);
        p.fillRect(hr, QColor(44, 48, 54));
        p.setPen(QColor(150, 160, 175));
        p.drawText(hr, Qt::AlignCenter, i18n("+ Drop\nLevel"));
    }
}

void XsheetGridWidget::paintEvent(QPaintEvent *event)
{
    QPainter p(this);
    const QRect clip = event->rect();

    KisImageSP img = image();
    const int curTime = activeDisplayTime(m_canvas);
    m_lastPlayheadRow = curTime;

    // Blit cached static grid for body rows (below HEADER_H) so playback moves only paint 2 thin strips!
    const QRect bodyClip = clip.intersected(QRect(0, HEADER_H, width(), qMax(0, height() - HEADER_H)));
    if (!bodyClip.isEmpty()) {
        const qreal dpr = devicePixelRatioF();
        const QRect wantRect = visibleRegion().boundingRect().intersected(QRect(0, HEADER_H, width(), qMax(0, height() - HEADER_H)));
        const bool needRebuild = m_gridCacheDirty
            || m_gridCache.isNull()
            || !qFuzzyCompare(m_gridCacheDpr, dpr)
            || !m_gridCacheRect.contains(bodyClip);

        if (needRebuild && !wantRect.isEmpty()) {
            const int rows = totalRows();
            const KisTimeSpan clipSpan = img ? img->animationInterface()->activePlaybackRange() : KisTimeSpan();
            m_gridCacheRect = wantRect;
            m_gridCacheDpr = dpr;
            m_gridCache = QPixmap(qRound(wantRect.width() * dpr), qRound(wantRect.height() * dpr));
            m_gridCache.setDevicePixelRatio(dpr);
            m_gridCache.fill(QColor(36, 38, 42));
            QPainter cp(&m_gridCache);
            cp.setFont(font());
            cp.translate(-wantRect.topLeft());
            renderStaticGrid(cp, wantRect, img, rows, clipSpan);
            cp.end();
            m_gridCacheDirty = false;
        }

        if (!m_gridCache.isNull() && m_gridCacheRect.intersects(bodyClip)) {
            const QRect src = bodyClip.translated(-m_gridCacheRect.topLeft());
            p.drawPixmap(bodyClip.topLeft(), m_gridCache,
                         QRectF(src.x() * dpr, src.y() * dpr, src.width() * dpr, src.height() * dpr));
        } else {
            const int rows = totalRows();
            const KisTimeSpan clipSpan = img ? img->animationInterface()->activePlaybackRange() : KisTimeSpan();
            renderStaticGrid(p, bodyClip, img, rows, clipSpan);
        }

        // Composite ONLY the active playhead highlight row on top
        renderPlayheadRow(p, curTime, bodyClip);
    }

    // Never redraw column headers or thumbnails when only frame rows were invalidated!
    if (clip.top() < HEADER_H) {
        renderHeader(p, clip, curTime);
    }
}

void XsheetGridWidget::selectCell(int row, int col, bool extendRange)
{
    if (row < 0) return;
    KisImageSP img = image();
    if (!img) return;

    // Clicking Xsheet exits Level View ONLY if viewing a flat Paint Level;
    // when stepped inside an open Sub-Xsheet, keep editing inside the Sub-Xsheet!
    if (!activeOpenSubXsheet(img) && KisLevelViewController::instance()->isInLevelView(img) && viewManager()) {
        KisLevelViewController::instance()->exitLevelView(viewManager(), false);
    }

    if (col >= 0 && col < m_columns.size()) {
        if (extendRange && m_selCol == col && m_selRowStart >= 0) {
            m_selRowEnd = row;
        } else {
            m_selCol = col;
            m_selCols.clear();
            m_selCols.insert(col);
            m_selRowStart = row;
            m_selRowEnd = row;
        }
        if (viewManager() && viewManager()->nodeManager()) {
            viewManager()->nodeManager()->slotNonUiActivatedNode(m_columns[col]);
        }
    }
    img->animationInterface()->switchCurrentTimeAsync(row);
    invalidateGridCache();
    update();
}

void XsheetGridWidget::mousePressEvent(QMouseEvent *event)
{
    if (m_inlineEdit->isVisible()) {
        commitInlineEdit();
    }

    const QPoint pos = event->position().toPoint();
    if (event->button() != Qt::LeftButton) return;

    // 1. Check Smart-Tab Extender Handles (bottom-right / top-right) & Left-Edge Move Handle first
    const QRect ext = extenderHandleRect();
    if (!ext.isEmpty() && ext.adjusted(-3, -3, 3, 3).contains(pos)) {
        m_draggingExtender = true;
        m_extenderTargetRow = qMax(m_selRowStart, m_selRowEnd);
        invalidateGridCache();
        update();
        return;
    }
    const QRect uext = upperExtenderHandleRect();
    if (!uext.isEmpty() && uext.adjusted(-3, -3, 3, 3).contains(pos)) {
        m_draggingUpperExtender = true;
        m_extenderTargetRow = qMin(m_selRowStart, m_selRowEnd);
        invalidateGridCache();
        update();
        return;
    }
    const QRect moveH = moveHandleRect();
    if (!moveH.isEmpty() && moveH.adjusted(-2, 0, 2, 0).contains(pos)) {
        m_draggingMoveCells = true;
        m_moveAnchorRow = rowAtY(pos.y());
        m_moveTargetDelta = 0;
        invalidateGridCache();
        update();
        return;
    }

    // 2. Column Header clicks (activate layer OR toggle V / L / O pills)
    if (pos.y() < HEADER_H && pos.x() >= GUTTER_W) {
        const int col = colAtX(pos.x());
        if (col >= 0 && col < m_columns.size()) {
            KisNodeSP node = m_columns[col];
            const int localX = pos.x() - (GUTTER_W + col * COL_W);
            const int localY = pos.y();
            if (localY >= HEADER_H - 22) {
                if (localX >= 4 && localX <= 26) {
                    node->setVisible(!node->visible());
                    node->setDirty();
                } else if (localX >= 29 && localX <= 51) {
                    node->setUserLocked(!node->userLocked());
                } else if (localX >= 54 && localX <= 76) {
                    if (auto *pl = qobject_cast<KisPaintLayer *>(node.data())) {
                        pl->setOnionSkinEnabled(!pl->onionSkinEnabled());
                    }
                }
            } else {
                // Multi-column selection via Ctrl+click or Shift+click on headers!
                if (event->modifiers() & Qt::ControlModifier) {
                    if (m_selCols.contains(col)) m_selCols.remove(col);
                    else m_selCols.insert(col);
                    m_selCol = col;
                } else if ((event->modifiers() & Qt::ShiftModifier) && m_selCol >= 0) {
                    const int c0 = qMin(m_selCol, col);
                    const int c1 = qMax(m_selCol, col);
                    for (int k = c0; k <= c1; ++k) m_selCols.insert(k);
                    m_selCol = col;
                } else {
                    m_selCols.clear();
                    m_selCols.insert(col);
                    m_selCol = col;
                    if (viewManager() && viewManager()->nodeManager()) {
                        viewManager()->nodeManager()->slotNonUiActivatedNode(node);
                    }
                }
            }
            invalidateGridCache();
            update();
        }
        return;
    }

    // 3. Left Frame Gutter: Play Range start/end marker drag OR playhead scrub
    if (pos.x() < GUTTER_W && pos.y() >= HEADER_H) {
        hideHoverPreview();
        const int r = rowAtY(pos.y());
        if (r >= 0) {
            if (pos.x() <= 14) {
                if (KisImageSP img = image()) {
                    const KisTimeSpan sp = img->animationInterface()->activePlaybackRange();
                    if (sp.isValid() && !sp.isInfinite()) {
                        if (r == sp.start()) { m_draggingRangeMarker = 1; return; }
                        if (r == sp.end()) { m_draggingRangeMarker = 2; return; }
                    }
                }
            }
            m_scrubbingGutter = true;
            selectCell(r, -1, false);
        }
        return;
    }

    // 4. Cell selection
    hideHoverPreview();
    const int r = rowAtY(pos.y());
    const int c = colAtX(pos.x());
    if (r >= 0 && c >= 0 && c < m_columns.size()) {
        m_selectingCells = true;
        selectCell(r, c, event->modifiers() & Qt::ShiftModifier);
    }
}

void XsheetGridWidget::mouseMoveEvent(QMouseEvent *event)
{
    const QPoint pos = event->position().toPoint();
    if (m_draggingExtender) {
        const int r = qMax(qMax(m_selRowStart, m_selRowEnd), rowAtY(pos.y()));
        if (r != m_extenderTargetRow) {
            m_extenderTargetRow = r;
            invalidateGridCache();
            update();
        }
        return;
    }
    if (m_draggingUpperExtender) {
        const int r = qBound(0, rowAtY(pos.y()), qMin(m_selRowStart, m_selRowEnd));
        if (r != m_extenderTargetRow) {
            m_extenderTargetRow = r;
            invalidateGridCache();
            update();
        }
        return;
    }
    if (m_draggingMoveCells) {
        const int r0 = qMin(m_selRowStart, m_selRowEnd);
        const int curRow = qMax(0, rowAtY(pos.y()));
        const int delta = qMax(-r0, curRow - m_moveAnchorRow);
        if (delta != m_moveTargetDelta) {
            m_moveTargetDelta = delta;
            invalidateGridCache();
            update();
        }
        return;
    }
    if (m_draggingRangeMarker != 0) {
        const int r = qMax(0, rowAtY(pos.y()));
        if (KisImageSP img = image()) {
            const KisTimeSpan sp = img->animationInterface()->activePlaybackRange();
            int r0 = (sp.isValid() && !sp.isInfinite()) ? sp.start() : 0;
            int r1 = (sp.isValid() && !sp.isInfinite()) ? sp.end() : 24;
            if (m_draggingRangeMarker == 1) r0 = qMin(r, r1);
            else r1 = qMax(r, r0);
            img->animationInterface()->setDocumentRange(KisTimeSpan::fromTimeToTime(r0, r1));
            invalidateGridCache();
            update();
        }
        return;
    }
    if (m_scrubbingGutter) {
        const int r = qMax(0, rowAtY(pos.y()));
        if (KisImageSP img = image()) {
            img->animationInterface()->switchCurrentTimeAsync(r);
            updatePlayhead();
        }
        return;
    }
    if (m_selectingCells) {
        const int r = qMax(0, rowAtY(pos.y()));
        if (r != m_selRowEnd) {
            m_selRowEnd = r;
            invalidateGridCache();
            update();
        }
        return;
    }

    const QRect ext = extenderHandleRect();
    const QRect uext = upperExtenderHandleRect();
    const QRect moveH = moveHandleRect();
    if ((!ext.isEmpty() && ext.adjusted(-3, -3, 3, 3).contains(pos)) ||
        (!uext.isEmpty() && uext.adjusted(-3, -3, 3, 3).contains(pos))) {
        setCursor(Qt::SizeVerCursor);
    } else if (!moveH.isEmpty() && moveH.adjusted(-2, 0, 2, 0).contains(pos)) {
        setCursor(Qt::SizeAllCursor);
    } else {
        setCursor(Qt::ArrowCursor);
    }
    scheduleHoverPreview(pos);
}

void XsheetGridWidget::leaveEvent(QEvent *event)
{
    hideHoverPreview();
    QWidget::leaveEvent(event);
}

void XsheetGridWidget::mouseReleaseEvent(QMouseEvent *event)
{
    if (event->button() != Qt::LeftButton) return;
    if (m_draggingRangeMarker != 0) {
        m_draggingRangeMarker = 0;
        return;
    }
    if (m_draggingExtender) {
        m_draggingExtender = false;
        const int target = m_extenderTargetRow;
        m_extenderTargetRow = -1;
        applyExtenderDrag(target, event->modifiers() & Qt::ControlModifier);
        invalidateGridCache();
        update();
        return;
    }
    if (m_draggingUpperExtender) {
        m_draggingUpperExtender = false;
        const int target = m_extenderTargetRow;
        m_extenderTargetRow = -1;
        applyUpperExtenderDrag(target, event->modifiers() & Qt::ControlModifier);
        invalidateGridCache();
        update();
        return;
    }
    if (m_draggingMoveCells) {
        m_draggingMoveCells = false;
        const int delta = m_moveTargetDelta;
        m_moveTargetDelta = 0;
        m_moveAnchorRow = -1;
        if (delta != 0) applyMoveCellsDrag(delta);
        invalidateGridCache();
        update();
        return;
    }
    m_scrubbingGutter = false;
    m_selectingCells = false;
}

void XsheetGridWidget::applyExtenderDrag(int targetRow, bool cycleMode)
{
    if (m_selCol < 0 || m_selCol >= m_columns.size() || m_selRowStart < 0) return;
    KisImageSP img = image();
    if (!img) return;
    const int r0 = qMin(m_selRowStart, m_selRowEnd);
    const int r1 = qMax(m_selRowStart, m_selRowEnd);
    if (targetRow <= r1) return;

    KisNodeSP node = m_columns[m_selCol];
    auto *rch = dynamic_cast<KisRasterKeyframeChannel *>(node->getKeyframeChannel(KisKeyframeChannel::Raster.id()));
    if (!rch) return;

    if (cycleMode) {
        // Ctrl+Drag Smart-Tab = OpenToonz auto-cycle repeat via stock clones!
        const int span = r1 - r0 + 1;
        const int repeats = qMax(1, (targetRow - r1 + span - 1) / span);
        KisXsheetTimingOps::runCycleFrames(img, node, r0, r1, repeats);
    } else {
        // Plain Drag Smart-Tab = extend hold of r1 down to targetRow (removing intervening keys)
        KUndo2Command *cmd = new KisCommandUtils::LambdaCommand(
            kundo2_i18n("Xsheet: Extend Hold"),
            [rch, r1, targetRow]() -> KUndo2Command * {
                KUndo2Command *parent = new KUndo2Command();
                for (int t = r1 + 1; t <= targetRow; ++t) {
                    if (rch->keyframeAt(t)) {
                        rch->removeKeyframe(t, parent);
                    }
                }
                return parent;
            });
        KisProcessingApplicator::runSingleCommandStroke(img, cmd,
                                                        KisStrokeJobData::BARRIER,
                                                        KisStrokeJobData::EXCLUSIVE);
    }
    m_selRowEnd = targetRow;
    m_levelDrawingsCache.clear();
    m_drawingLabelCache.clear();
    invalidateGridCache();
    updateGeometrySize();
    update();
}

void XsheetGridWidget::applyUpperExtenderDrag(int targetRow, bool cycleMode)
{
    Q_UNUSED(cycleMode);
    if (m_selCol < 0 || m_selCol >= m_columns.size() || m_selRowStart < 0) return;
    KisImageSP img = image();
    if (!img) return;
    const int r0 = qMin(m_selRowStart, m_selRowEnd);
    const int r1 = qMax(m_selRowStart, m_selRowEnd);
    if (targetRow < 0 || targetRow >= r0) return;

    KisNodeSP node = m_columns[m_selCol];
    auto *rch = dynamic_cast<KisRasterKeyframeChannel *>(node->getKeyframeChannel(KisKeyframeChannel::Raster.id()));
    if (!rch) return;

    // Copy the first drawing of the selection upward into targetRow (and clear intervening keys)
    KUndo2Command *cmd = new KisCommandUtils::LambdaCommand(
        kundo2_i18n("Xsheet: Extend Upward"),
        [rch, r0, r1, targetRow]() -> KUndo2Command * {
            KUndo2Command *parent = new KUndo2Command();
            if (rch->keyframeAt(r0)) {
                if (rch->keyframeAt(targetRow)) rch->removeKeyframe(targetRow, parent);
                rch->cloneKeyframe(r0, targetRow, parent);
                for (int t = targetRow + 1; t < r0; ++t) {
                    if (rch->keyframeAt(t)) rch->removeKeyframe(t, parent);
                }
            }
            Q_UNUSED(r1);
            return parent;
        });
    KisProcessingApplicator::runSingleCommandStroke(img, cmd,
                                                    KisStrokeJobData::BARRIER,
                                                    KisStrokeJobData::EXCLUSIVE);
    m_selRowStart = targetRow;
    m_selRowEnd = r1;
    m_levelDrawingsCache.clear();
    m_drawingLabelCache.clear();
    invalidateGridCache();
    updateGeometrySize();
    update();
}

void XsheetGridWidget::applyMoveCellsDrag(int deltaRows)
{
    if (deltaRows == 0 || m_selCol < 0 || m_selCol >= m_columns.size() || m_selRowStart < 0) return;
    KisImageSP img = image();
    if (!img) return;
    const int r0 = qMin(m_selRowStart, m_selRowEnd);
    const int r1 = qMax(m_selRowStart, m_selRowEnd);
    if (r0 + deltaRows < 0) return;

    KisNodeSP node = m_columns[m_selCol];
    auto *rch = dynamic_cast<KisRasterKeyframeChannel *>(node->getKeyframeChannel(KisKeyframeChannel::Raster.id()));
    if (!rch) return;

    QList<int> keys;
    for (int t = r0; t <= r1; ++t) {
        if (rch->keyframeAt(t)) keys.append(t);
    }
    if (keys.isEmpty()) return;

    // Move from the destination edge backward so adjacent keyframes never collide
    if (deltaRows > 0) std::sort(keys.begin(), keys.end(), std::greater<int>());
    else std::sort(keys.begin(), keys.end());

    KUndo2Command *cmd = new KisCommandUtils::LambdaCommand(
        kundo2_i18n("Xsheet: Move Frames"),
        [rch, keys, deltaRows]() -> KUndo2Command * {
            KUndo2Command *parent = new KUndo2Command();
            for (int t : keys) {
                const int dst = t + deltaRows;
                if (dst >= 0 && rch->keyframeAt(t)) {
                    if (rch->keyframeAt(dst)) rch->removeKeyframe(dst, parent);
                    rch->moveKeyframe(t, dst, parent);
                }
            }
            return parent;
        });
    KisProcessingApplicator::runSingleCommandStroke(img, cmd,
                                                    KisStrokeJobData::BARRIER,
                                                    KisStrokeJobData::EXCLUSIVE);
    m_selRowStart = r0 + deltaRows;
    m_selRowEnd = r1 + deltaRows;
    m_levelDrawingsCache.clear();
    m_drawingLabelCache.clear();
    invalidateGridCache();
    updateGeometrySize();
    update();
}

void XsheetGridWidget::mouseDoubleClickEvent(QMouseEvent *event)
{
    const QPoint pos = event->position().toPoint();
    const int r = rowAtY(pos.y());
    const int c = colAtX(pos.x());
    if (r >= 0 && c >= 0 && c < m_columns.size()) {
        beginInlineEdit(r, c);
    }
}

void XsheetGridWidget::keyPressEvent(QKeyEvent *event)
{
    if (event->key() == Qt::Key_F2 && m_selCol >= 0 && m_selCol < m_columns.size()) {
        KisNodeSP node = m_columns[m_selCol];
        if (node) {
            bool ok = false;
            const QString next = QInputDialog::getText(this, i18n("Rename Column / Sub-Xsheet"),
                                                       i18n("Name:"), QLineEdit::Normal, node->name(), &ok);
            if (ok && !next.trimmed().isEmpty()) {
                node->setName(next.trimmed());
                invalidateGridCache();
                update();
            }
        }
        return;
    }
    if ((event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) &&
        m_selCol >= 0 && m_selCol < m_columns.size() && m_selRowStart >= 0) {
        beginInlineEdit(m_selRowStart, m_selCol);
        return;
    }
    if (event->key() == Qt::Key_Up && m_selRowStart > 0) {
        selectCell(m_selRowStart - 1, m_selCol, event->modifiers() & Qt::ShiftModifier);
        return;
    }
    if (event->key() == Qt::Key_Down && m_selRowStart >= 0) {
        selectCell(m_selRowStart + 1, m_selCol, event->modifiers() & Qt::ShiftModifier);
        return;
    }
    QWidget::keyPressEvent(event);
}

void XsheetGridWidget::beginInlineEdit(int row, int col)
{
    if (col < 0 || col >= m_columns.size() || row < 0) return;
    KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(m_columns[col].data());
    if (!sp) return;

    m_editRow = row;
    m_editCol = col;
    const QRect cr = cellRect(row, col);
    m_inlineEdit->setGeometry(cr.adjusted(1, 0, -1, 0));

    const int d = sp->drawingAt(row);
    QString initial;
    if (d >= 0) {
        KisNodeSP set = sp->drawingSet();
        const QList<int> allD = set ? KisLevelCast::levelDrawings(set) : QList<int>();
        const int ord = allD.indexOf(d);
        initial = (ord >= 0) ? QString::number(ord + 1) : QString::number(d + 1);
    }
    m_inlineEdit->setText(initial);
    m_inlineEdit->selectAll();
    m_inlineEdit->show();
    m_inlineEdit->setFocus();
}

void XsheetGridWidget::commitInlineEdit()
{
    if (!m_inlineEdit->isVisible()) return;
    const QString txt = m_inlineEdit->text().trimmed();
    m_inlineEdit->hide();

    KisImageSP img = image();
    if (!img || m_editCol < 0 || m_editCol >= m_columns.size() || m_editRow < 0) return;
    KisSpriteLayerSP sp = qobject_cast<KisSpriteLayer *>(m_columns[m_editCol].data());
    if (!sp) return;

    int targetDrawing = KisSpriteLayer::NoDrawing;
    if (!txt.isEmpty() && txt != QStringLiteral("-")) {
        const QList<int> drws = sp->drawings();
        // 1. Match by custom TFrameId label ("2a", "smile", etc.)
        bool matched = false;
        for (int i = 0; i < drws.size(); ++i) {
            const QString lbl = KisLevelCast::drawingLabel(img, sp->drawingSet(), drws[i], i);
            if (lbl.compare(txt, Qt::CaseInsensitive) == 0) {
                targetDrawing = drws[i];
                matched = true;
                break;
            }
        }
        // 2. Match by 1-based ordinal index ("1", "2", "3"...)
        if (!matched) {
            bool ok = false;
            const int ord = txt.toInt(&ok);
            if (ok && ord >= 1 && ord <= drws.size()) {
                targetDrawing = drws[ord - 1];
                matched = true;
            }
        }
        if (!matched) return;
    }

    const int row = m_editRow;
    KUndo2Command *cmd = new KisCommandUtils::LambdaCommand(
        kundo2_i18n("Xsheet: Set Cell Drawing"),
        [sp, row, targetDrawing]() mutable -> KUndo2Command * {
            KUndo2Command *parent = new KUndo2Command();
            sp->showDrawing(row, targetDrawing, parent);
            return parent;
        });
    KisProcessingApplicator::runSingleCommandStroke(img, cmd,
                                                    KisStrokeJobData::BARRIER,
                                                    KisStrokeJobData::EXCLUSIVE);
    // Advance down one row like OpenToonz RenameCellField!
    selectCell(row + 1, m_editCol, false);
}

void XsheetGridWidget::cancelInlineEdit()
{
    m_inlineEdit->hide();
    m_editRow = -1;
    m_editCol = -1;
}

void XsheetGridWidget::contextMenuEvent(QContextMenuEvent *event)
{
    hideHoverPreview();
    KisImageSP img = image();
    if (!img) return;
    const int r = rowAtY(event->pos().y());
    const int c = colAtX(event->pos().x());

    // Right-click on the Frame Gutter: OpenToonz Play Range marker actions!
    if (event->pos().x() < GUTTER_W && r >= 0) {
        QMenu menu(this);
        const KisTimeSpan cur = img->animationInterface()->activePlaybackRange();
        const int curStart = (cur.isValid() && !cur.isInfinite()) ? cur.start() : 0;
        const int curEnd = (cur.isValid() && !cur.isInfinite()) ? cur.end() : qMax(24, r);
        menu.addAction(i18n("Set Playback Start Here (Frame %1)", r), [this, img, r, curEnd]() {
            img->animationInterface()->setDocumentRange(KisTimeSpan::fromTimeToTime(r, qMax(r, curEnd)));
            invalidateGridCache();
            update();
        });
        menu.addAction(i18n("Set Playback End Here (Frame %1)", r), [this, img, r, curStart]() {
            img->animationInterface()->setDocumentRange(KisTimeSpan::fromTimeToTime(qMin(curStart, r), r));
            invalidateGridCache();
            update();
        });
        menu.addSeparator();
        menu.addAction(i18n("Reset Playback Range (0–24)"), [this, img]() {
            img->animationInterface()->setDocumentRange(KisTimeSpan::fromTimeToTime(0, 24));
            invalidateGridCache();
            update();
        });
        menu.exec(event->globalPos());
        return;
    }

    if (c < 0 || c >= m_columns.size()) return;

    // Preserve multi-layer selection from Layers docker OR multi-column selection in Xsheet!
    KisNodeList preservedNodes;
    if (m_selCols.size() > 1 && m_selCols.contains(c)) {
        for (int k = 0; k < m_columns.size(); ++k) {
            if (m_selCols.contains(k)) preservedNodes.append(m_columns[k]);
        }
    } else if (viewManager() && viewManager()->nodeManager()) {
        const KisNodeList layerSel = viewManager()->nodeManager()->selectedNodes();
        if (layerSel.size() > 1) {
            preservedNodes = layerSel;
        }
    }

    if (r >= 0 && preservedNodes.isEmpty()) {
        if (c != m_selCol || m_selRowStart < 0 || r < qMin(m_selRowStart, m_selRowEnd) || r > qMax(m_selRowStart, m_selRowEnd)) {
            selectCell(r, c, false);
        }
    }

    KisNodeSP node = m_columns[c];
    KisSpriteLayerSP sp = qobject_cast<KisSpriteLayer *>(node.data());
    const int r0 = (r >= 0) ? qMin(m_selRowStart, m_selRowEnd) : 0;
    const int r1 = (r >= 0) ? qMax(m_selRowStart, m_selRowEnd) : 0;

    QMenu menu(this);
    if (sp) {
        if (sp->isSymbolGroup() && sp->drawingSet()) {
            menu.addAction(i18n("Open Sub-Xsheet '%1'", sp->drawingSet()->name()), [this, sp, r]() {
                if (viewManager()) {
                    const int d = sp->drawingAt(r);
                    KisLevelViewController::instance()->enterLevelView(viewManager(), sp->drawingSet(), qMax(0, d));
                }
            });
            menu.addSeparator();
        }
        if (r >= 0) {
            QMenu *drawingsMenu = menu.addMenu(i18n("Show Drawing"));
            KisSpriteDrawingMenu::populate(drawingsMenu, sp, img, r);
            menu.addAction(i18n("Type Drawing Number..."), [this, r, c]() { beginInlineEdit(r, c); });
            menu.addAction(i18n("Clear Cell (No Drawing)"), [img, sp, r]() {
                KUndo2Command *cmd = new KisCommandUtils::LambdaCommand(
                    kundo2_i18n("Xsheet: Clear Cell"),
                    [sp, r]() mutable -> KUndo2Command * {
                        KUndo2Command *parent = new KUndo2Command();
                        sp->showDrawing(r, KisSpriteLayer::NoDrawing, parent);
                        return parent;
                    });
                KisProcessingApplicator::runSingleCommandStroke(img, cmd,
                                                                KisStrokeJobData::BARRIER,
                                                                KisStrokeJobData::EXCLUSIVE);
            });
            menu.addSeparator();
        }
    }

    if (r >= 0) {
        if (auto *rch = dynamic_cast<KisRasterKeyframeChannel *>(node->getKeyframeChannel(KisKeyframeChannel::Raster.id()))) {
            if (r1 > r0) {
                QMenu *timing = menu.addMenu(i18n("Xsheet Timing (%1..%2)", r0, r1));
                timing->addAction(i18n("Reframe on 1s"), [img, node, r0, r1]() { KisXsheetTimingOps::runReframeOnStep(img, node, r0, r1, 1); });
                timing->addAction(i18n("Reframe on 2s"), [img, node, r0, r1]() { KisXsheetTimingOps::runReframeOnStep(img, node, r0, r1, 2); });
                timing->addAction(i18n("Reframe on 3s"), [img, node, r0, r1]() { KisXsheetTimingOps::runReframeOnStep(img, node, r0, r1, 3); });
                timing->addSeparator();
                timing->addAction(i18n("Reverse Frames"), [img, node, r0, r1]() { KisXsheetTimingOps::runReverseFrames(img, node, r0, r1); });
                timing->addAction(i18n("Swing (Ping-Pong)"), [img, node, r0, r1]() { KisXsheetTimingOps::runSwingFrames(img, node, r0, r1); });
                timing->addAction(i18n("Cycle (+1 Repeat)"), [img, node, r0, r1]() { KisXsheetTimingOps::runCycleFrames(img, node, r0, r1, 1); });
                timing->addAction(i18n("Cycle (+3 Repeats)"), [img, node, r0, r1]() { KisXsheetTimingOps::runCycleFrames(img, node, r0, r1, 3); });
            }
            if (rch->keyframeAt(r) && r > 0) {
                menu.addAction(i18n("Remove Exposure Key"), [img, rch, r]() {
                    KUndo2Command *cmd = new KisCommandUtils::LambdaCommand(
                        kundo2_i18n("Xsheet: Remove Key"),
                        [rch, r]() -> KUndo2Command * {
                            KUndo2Command *parent = new KUndo2Command();
                            rch->removeKeyframe(r, parent);
                            return parent;
                        });
                    KisProcessingApplicator::runSingleCommandStroke(img, cmd,
                                                                    KisStrokeJobData::BARRIER,
                                                                    KisStrokeJobData::EXCLUSIVE);
                });
            }
        }
    }

    menu.addSeparator();
    const int collapseCount = !preservedNodes.isEmpty() ? preservedNodes.size() : 1;
    menu.addAction(
        collapseCount > 1 ? i18n("Collapse %1 Selected Columns to Sub-Xsheet...", collapseCount)
                          : i18n("Collapse Column to Sub-Xsheet..."),
        [this, img, node, preservedNodes]() {
        KisViewManager *vm = m_canvas ? m_canvas->viewManager() : nullptr;
        KisNodeList nodes = preservedNodes;
        if (nodes.isEmpty()) nodes.append(node);
        bool ok = false;
        const QString defName = (nodes.size() == 1)
            ? nodes.first()->name()
            : i18n("Sub-Xsheet %1", KisLevelCast::allLevels(img).size() + 1);
        const QString name = QInputDialog::getText(this, i18n("Collapse to Sub-Xsheet"), i18n("Sub-Xsheet name:"),
                                                   QLineEdit::Normal, defName, &ok);
        if (!ok || name.trimmed().isEmpty()) return;
        if (KisNodeSP exposed = KisLevelCast::collapseToSubXsheet(img, nodes, name.trimmed())) {
            m_selCols.clear();
            if (vm && vm->nodeManager()) {
                vm->nodeManager()->slotNonUiActivatedNode(exposed);
            }
            rebuildColumns();
        }
    });

    if (!menu.isEmpty()) {
        menu.exec(event->globalPos());
    }
}

void XsheetGridWidget::dragEnterEvent(QDragEnterEvent *event)
{
    if (KisLevelCast::hasLevelMime(event->mimeData())) {
        event->acceptProposedAction();
        return;
    }
    QWidget::dragEnterEvent(event);
}

void XsheetGridWidget::dragMoveEvent(QDragMoveEvent *event)
{
    if (KisLevelCast::hasLevelMime(event->mimeData())) {
        const QPoint pos = event->position().toPoint();
        m_dropRow = qMax(0, rowAtY(pos.y()));
        m_dropCol = qBound(0, colAtX(pos.x()), m_columns.size());
        event->acceptProposedAction();
        invalidateGridCache();
        update();
        return;
    }
    QWidget::dragMoveEvent(event);
}

void XsheetGridWidget::dragLeaveEvent(QDragLeaveEvent *event)
{
    m_dropRow = -1;
    m_dropCol = -1;
    invalidateGridCache();
    update();
    QWidget::dragLeaveEvent(event);
}

void XsheetGridWidget::dropEvent(QDropEvent *event)
{
    m_dropRow = -1;
    m_dropCol = -1;
    if (KisLevelCast::hasLevelMime(event->mimeData())) {
        KisImageSP img = image();
        const auto payload = KisLevelCast::decodeMime(event->mimeData());
        if (img && payload.valid && img->root()->uuid().toString() == payload.rootUuid) {
            KisNodeSP levelNode = KisLayerUtils::findNodeByUuid(img->root(), QUuid(payload.levelUuid));
            if (levelNode) {
                KisGroupLayer *openSub = activeOpenSubXsheet(img);
                if (!openSub && KisLevelViewController::instance()->isInLevelView(img) && viewManager()) {
                    KisLevelViewController::instance()->exitLevelView(viewManager(), false);
                }
                const QPoint pos = event->position().toPoint();
                const int row = qMax(0, rowAtY(pos.y()));
                const int col = colAtX(pos.x());
                KisSpriteLayer *targetSprite = (col >= 0 && col < m_columns.size())
                    ? qobject_cast<KisSpriteLayer *>(m_columns[col].data())
                    : nullptr;
                KisNodeSP insertAbove = (col >= 0 && col < m_columns.size()) ? m_columns[col] : KisNodeSP();
                KisLevelCast::exposeLevel(img, levelNode, row, targetSprite, payload.drawings, insertAbove,
                                          openSub ? KisNodeSP(openSub) : KisNodeSP());
                rebuildColumns();
                event->acceptProposedAction();
                return;
            }
        }
        event->ignore();
        invalidateGridCache();
        update();
        return;
    }
    QWidget::dropEvent(event);
}

// =========================================================================
// XsheetDock
// =========================================================================

XsheetDock::XsheetDock()
    : QDockWidget(i18n("OpenToonz: Xsheet"))
{
    QWidget *root = new QWidget(this);
    QVBoxLayout *lay = new QVBoxLayout(root);
    lay->setContentsMargins(2, 2, 2, 2);
    lay->setSpacing(2);

    // Compact OpenToonz Playback / Preview Transport Bar (replaces gumdrops_anim transport)
    QHBoxLayout *transport = new QHBoxLayout();
    transport->setContentsMargins(2, 0, 2, 0);
    transport->setSpacing(2);
    m_prevFrameBtn = new QToolButton(root);
    m_prevFrameBtn->setText(QStringLiteral("◀"));
    m_prevFrameBtn->setToolTip(i18n("Previous Frame"));
    m_revPlayBtn = new QToolButton(root);
    m_revPlayBtn->setText(QStringLiteral("◀◀"));
    m_revPlayBtn->setCheckable(true);
    m_revPlayBtn->setToolTip(i18n("Play Reverse over the play range"));
    m_playBtn = new QToolButton(root);
    m_playBtn->setText(QStringLiteral("▶ / ⏸"));
    m_playBtn->setToolTip(i18n("Play / Pause Animation Preview"));
    m_pingPongBtn = new QToolButton(root);
    m_pingPongBtn->setText(QStringLiteral("⇄"));
    m_pingPongBtn->setCheckable(true);
    m_pingPongBtn->setToolTip(i18n("Ping-Pong Play (bounce back & forth over the play range)"));
    m_nextFrameBtn = new QToolButton(root);
    m_nextFrameBtn->setText(QStringLiteral("▶"));
    m_nextFrameBtn->setToolTip(i18n("Next Frame"));
    m_pinStartBtn = new QToolButton(root);
    m_pinStartBtn->setText(QStringLiteral("["));
    m_pinStartBtn->setToolTip(i18n("Pin Play Range Start to current frame"));
    m_pinEndBtn = new QToolButton(root);
    m_pinEndBtn->setText(QStringLiteral("]"));
    m_pinEndBtn->setToolTip(i18n("Pin Play Range End to current frame"));
    m_fpsSpin = new QSpinBox(root);
    m_fpsSpin->setRange(1, 240);
    m_fpsSpin->setValue(24);
    m_fpsSpin->setSuffix(QStringLiteral(" fps"));
    m_fpsSpin->setKeyboardTracking(false);
    m_fpsSpin->setToolTip(i18n("Playback framerate (FPS)"));
    m_rangeLabel = new QLabel(root);
    m_rangeLabel->setStyleSheet(QStringLiteral("color: #9aa2b0; font-size: 10px;"));
    transport->addWidget(m_prevFrameBtn);
    transport->addWidget(m_revPlayBtn);
    transport->addWidget(m_playBtn);
    transport->addWidget(m_pingPongBtn);
    transport->addWidget(m_nextFrameBtn);
    transport->addWidget(m_pinStartBtn);
    transport->addWidget(m_pinEndBtn);
    transport->addWidget(m_fpsSpin);
    transport->addStretch(1);
    transport->addWidget(m_rangeLabel);
    lay->addLayout(transport);

    // Compact Retime / Frame / Onion Chip Bar (absorbs gumdrops_anim chips into Xsheet)
    QHBoxLayout *chipBar = new QHBoxLayout();
    chipBar->setContentsMargins(2, 0, 2, 0);
    chipBar->setSpacing(2);
    auto makeChip = [&](const QString &label, const QString &tip) {
        auto *b = new QToolButton(root);
        b->setText(label);
        b->setToolTip(tip);
        return b;
    };
    QToolButton *addFrameBtn = makeChip(i18n("+F"), i18n("Add blank frame at current frame"));
    QToolButton *dupFrameBtn = makeChip(i18n("Dup"), i18n("Duplicate frame at current frame"));
    QToolButton *step1Btn = makeChip(QStringLiteral("1s"), i18n("Retime selected span (or active column) on 1s"));
    QToolButton *step2Btn = makeChip(QStringLiteral("2s"), i18n("Retime selected span (or active column) on 2s"));
    QToolButton *step3Btn = makeChip(QStringLiteral("3s"), i18n("Retime selected span (or active column) on 3s"));
    QToolButton *step4Btn = makeChip(QStringLiteral("4s"), i18n("Retime selected span (or active column) on 4s"));
    QToolButton *revSpanBtn = makeChip(i18n("Rev"), i18n("Reverse selected span (or active column)"));
    QToolButton *swingBtn = makeChip(i18n("Swing"), i18n("Swing / Ping-Pong selected clip range"));
    QToolButton *cycleBtn = makeChip(i18n("Cycle"), i18n("Cycle +1 repeat on selected clip range"));
    QToolButton *lockClipBtn = makeChip(i18n("Lock"), i18n("Lock / unlock playback clip range"));
    QToolButton *onionBtn = makeChip(i18n("Onion"), i18n("Toggle onion skins on active layer"));
    m_stepModeCombo = new QComboBox(root);
    m_stepModeCombo->addItems({i18n("Normal"), i18n("Block"), i18n("Single"), i18n("Key")});
    m_stepModeCombo->setToolTip(i18n("Frame-stepping mode for Space-hold scrub & A/D keys (W, S cycles)"));
    {
        KConfigGroup grp = KSharedConfig::openConfig()->group(QString());
        const int curMode = std::clamp(grp.readEntry(QStringLiteral("gumdrops_anim_default_mode"), 0), 0, 3);
        m_stepModeCombo->setCurrentIndex(curMode);
    }
    connect(m_stepModeCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, [](int idx) {
        KConfigGroup grp = KSharedConfig::openConfig()->group(QString());
        grp.writeEntry(QStringLiteral("gumdrops_anim_default_mode"), QString::number(std::clamp(idx, 0, 3)));
    });
    chipBar->addWidget(addFrameBtn);
    chipBar->addWidget(dupFrameBtn);
    chipBar->addSpacing(4);
    chipBar->addWidget(step1Btn);
    chipBar->addWidget(step2Btn);
    chipBar->addWidget(step3Btn);
    chipBar->addWidget(step4Btn);
    chipBar->addWidget(revSpanBtn);
    chipBar->addWidget(swingBtn);
    chipBar->addWidget(cycleBtn);
    chipBar->addSpacing(4);
    chipBar->addWidget(m_stepModeCombo);
    chipBar->addWidget(lockClipBtn);
    chipBar->addStretch(1);
    chipBar->addWidget(onionBtn);
    lay->addLayout(chipBar);

    m_scroll = new QScrollArea(root);
    m_scroll->setWidgetResizable(false);
    m_grid = new XsheetGridWidget(m_scroll);
    m_scroll->setWidget(m_grid);
    lay->addWidget(m_scroll, 1);

    // Collapsible Stage / Column inspector drawer (replaces legacy Sprites docker)
    m_stageToggle = new QToolButton(root);
    m_stageToggle->setText(i18n("Stage / Column"));
    m_stageToggle->setCheckable(true);
    m_stageToggle->setChecked(false);
    m_stageToggle->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_stageToggle->setArrowType(Qt::RightArrow);
    m_stageToggle->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    m_stageToggle->setToolTip(i18n("Show or hide Column Stage controls (Transform, Pivot, Pegbar, Hooks, Stepped Curves)"));
    lay->addWidget(m_stageToggle);

    m_stagePanel = new QWidget(root);
    m_stagePanel->setVisible(false);
    QVBoxLayout *spLay = new QVBoxLayout(m_stagePanel);
    spLay->setContentsMargins(4, 2, 4, 4);
    spLay->setSpacing(3);

    m_stageHint = new QLabel(i18n("Select a Level column to edit Stage transforms, Pegbars, Hooks, or stepped curves."), m_stagePanel);
    m_stageHint->setWordWrap(true);
    spLay->addWidget(m_stageHint);

    m_stageForm = new QWidget(m_stagePanel);
    QFormLayout *pose = new QFormLayout(m_stageForm);
    pose->setContentsMargins(0, 0, 0, 0);
    pose->setSpacing(3);

    m_stageFrameLabel = new QLabel(m_stageForm);
    pose->addRow(m_stageFrameLabel);

    auto makeSpin = [&](qreal lo, qreal hi, int decimals, const QString &suffix) {
        auto *s = new QDoubleSpinBox(m_stageForm);
        s->setRange(lo, hi);
        s->setDecimals(decimals);
        s->setSuffix(suffix);
        s->setKeyboardTracking(false);
        return s;
    };

    m_x = makeSpin(-100000, 100000, 1, i18n(" px"));
    m_y = makeSpin(-100000, 100000, 1, i18n(" px"));
    m_x->setPrefix(QStringLiteral("X "));
    m_y->setPrefix(QStringLiteral("Y "));
    QHBoxLayout *xy = new QHBoxLayout();
    xy->setSpacing(2);
    xy->addWidget(m_x);
    xy->addWidget(m_y);
    pose->addRow(i18n("Position:"), xy);

    m_rotation = makeSpin(-3600, 3600, 1, QStringLiteral("°"));
    pose->addRow(i18n("Rotation:"), m_rotation);

    m_scale = makeSpin(1, 10000, 1, QStringLiteral(" %"));
    m_flipH = new QToolButton(m_stageForm);
    m_flipH->setText(QStringLiteral("⇆"));
    m_flipH->setCheckable(true);
    m_flipH->setToolTip(i18n("Flip column horizontally"));
    m_flipV = new QToolButton(m_stageForm);
    m_flipV->setText(QStringLiteral("⇅"));
    m_flipV->setCheckable(true);
    m_flipV->setToolTip(i18n("Flip column vertically"));
    QHBoxLayout *scaleRow = new QHBoxLayout();
    scaleRow->setSpacing(2);
    scaleRow->addWidget(m_scale, 1);
    scaleRow->addWidget(m_flipH);
    scaleRow->addWidget(m_flipV);
    pose->addRow(i18n("Scale:"), scaleRow);

    m_pivotX = makeSpin(-100000, 100000, 0, i18n(" px"));
    m_pivotY = makeSpin(-100000, 100000, 0, i18n(" px"));
    m_pivotX->setPrefix(QStringLiteral("X "));
    m_pivotY->setPrefix(QStringLiteral("Y "));
    m_pivotCentre = new QToolButton(m_stageForm);
    m_pivotCentre->setText(i18n("Centre"));
    m_pivotCentre->setToolTip(i18n("Centre column pivot on the current drawing"));
    QHBoxLayout *pivotRow = new QHBoxLayout();
    pivotRow->setSpacing(2);
    pivotRow->addWidget(m_pivotX);
    pivotRow->addWidget(m_pivotY);
    pivotRow->addWidget(m_pivotCentre);
    pose->addRow(i18n("Pivot:"), pivotRow);

    m_interp = new QComboBox(m_stageForm);
    m_interp->addItems({i18n("Hold"), i18n("Linear"), i18n("Smooth")});
    m_step = new QComboBox(m_stageForm);
    m_step->addItems({i18n("1s"), i18n("2s"), i18n("3s"), i18n("4s")});
    m_step->setToolTip(i18n("Curve step: hold tweened values on 1s, 2s, 3s, or 4s"));
    QHBoxLayout *curveRow = new QHBoxLayout();
    curveRow->setSpacing(2);
    curveRow->addWidget(m_interp, 1);
    curveRow->addWidget(m_step);
    pose->addRow(i18n("Curve:"), curveRow);

    m_sampling = new QComboBox(m_stageForm);
    m_sampling->addItems({i18n("Crisp"), i18n("Smooth")});
    pose->addRow(i18n("Sampling:"), m_sampling);

    m_parentPeg = new QComboBox(m_stageForm);
    m_parentPeg->setToolTip(i18n("Parent column / Pegbar"));
    m_parentHook = new QComboBox(m_stageForm);
    m_parentHook->addItem(i18n("Pegbar"), 0);
    for (int h = 1; h <= KisSpriteLayer::MaxHookIndex; ++h) {
        m_parentHook->addItem(QStringLiteral("H%1").arg(h), h);
    }
    m_parentHook->setToolTip(i18n("Attachment hook on parent (Pegbar or H1..H8)"));
    QHBoxLayout *pegRow = new QHBoxLayout();
    pegRow->setSpacing(2);
    pegRow->addWidget(m_parentPeg, 1);
    pegRow->addWidget(m_parentHook);
    pose->addRow(i18n("Parent:"), pegRow);

    m_keyBtn = new QPushButton(i18n("Key Pose"), m_stageForm);
    m_clearBtn = new QPushButton(i18n("Clear Keys"), m_stageForm);
    QHBoxLayout *keyRow = new QHBoxLayout();
    keyRow->setSpacing(4);
    keyRow->addWidget(m_keyBtn);
    keyRow->addWidget(m_clearBtn);
    keyRow->addStretch(1);
    pose->addRow(keyRow);

    spLay->addWidget(m_stageForm);
    lay->addWidget(m_stagePanel);

    setWidget(root);

    connect(m_stageToggle, &QToolButton::toggled, this, [this](bool on) {
        m_stageToggle->setArrowType(on ? Qt::DownArrow : Qt::RightArrow);
        m_stagePanel->setVisible(on);
        if (on) refreshStagePanel();
    });
    connect(m_x, qOverload<double>(&QDoubleSpinBox::valueChanged), this,
            [this](double v) { onPoseEdited(KisKeyframeChannel::PositionX.id(), v); });
    connect(m_y, qOverload<double>(&QDoubleSpinBox::valueChanged), this,
            [this](double v) { onPoseEdited(KisKeyframeChannel::PositionY.id(), v); });
    connect(m_rotation, qOverload<double>(&QDoubleSpinBox::valueChanged), this,
            [this](double v) { onPoseEdited(KisKeyframeChannel::RotationZ.id(), v); });
    connect(m_scale, qOverload<double>(&QDoubleSpinBox::valueChanged), this, [this](double v) {
        KisSpriteLayer *s = activeColumnSprite();
        if (!s || m_updatingStage) return;
        const int t = currentTime();
        const KisSpriteLayer::Pose p = s->poseAt(t);
        const qreal sx = (p.scaleX < 0 ? -v : v);
        const qreal sy = (p.scaleY < 0 ? -v : v);
        undoable(kundo2_i18n("Column Scale"), [s, t, sx, sy](KUndo2Command *parent) {
            s->setPoseValue(KisKeyframeChannel::ScaleX.id(), t, sx, parent);
            s->setPoseValue(KisKeyframeChannel::ScaleY.id(), t, sy, parent);
        });
    });
    connect(m_flipH, &QToolButton::clicked, this, [this]() { onFlip(true); });
    connect(m_flipV, &QToolButton::clicked, this, [this]() { onFlip(false); });
    connect(m_pivotX, qOverload<double>(&QDoubleSpinBox::valueChanged), this,
            [this](double v) { onSetPivot(QPointF(v, m_pivotY->value())); });
    connect(m_pivotY, qOverload<double>(&QDoubleSpinBox::valueChanged), this,
            [this](double v) { onSetPivot(QPointF(m_pivotX->value(), v)); });
    connect(m_pivotCentre, &QToolButton::clicked, this, [this]() {
        if (KisSpriteLayer *s = activeColumnSprite()) {
            const QRect b = s->original() ? s->original()->exactBounds()
                                          : (s->paintDevice() ? s->paintDevice()->exactBounds() : QRect());
            if (!b.isEmpty()) onSetPivot(KisSpriteLayer::boundsPivot(b));
        }
    });
    connect(m_interp, qOverload<int>(&QComboBox::activated), this, &XsheetDock::onSetInterpolation);
    connect(m_step, qOverload<int>(&QComboBox::activated), this, &XsheetDock::onSetCurveStep);
    connect(m_sampling, qOverload<int>(&QComboBox::activated), this, [this](int i) {
        if (KisSpriteLayer *s = activeColumnSprite()) s->setSampling(KisSpriteLayer::Sampling(i));
    });
    connect(m_parentPeg, qOverload<int>(&QComboBox::activated), this, &XsheetDock::onParentChanged);
    connect(m_parentHook, qOverload<int>(&QComboBox::activated), this, &XsheetDock::onParentChanged);
    connect(m_keyBtn, &QPushButton::clicked, this, [this]() {
        KisSpriteLayer *s = activeColumnSprite();
        if (!s) return;
        const int t = currentTime();
        const KisSpriteLayer::Pose p = s->poseAt(t);
        undoable(kundo2_i18n("Key Column Pose"), [s, t, p](KUndo2Command *parent) { s->setPose(t, p, parent); });
    });
    connect(m_clearBtn, &QPushButton::clicked, this, [this]() {
        KisSpriteLayer *s = activeColumnSprite();
        if (!s) return;
        const int t = currentTime();
        undoable(kundo2_i18n("Clear Column Pose Keys"), [s, t](KUndo2Command *parent) { s->clearPoseKeys(t, parent); });
    });

    connect(m_prevFrameBtn, &QToolButton::clicked, this, [this]() {
        stopAltPlayback();
        if (m_canvas && m_canvas->viewManager() && m_canvas->viewManager()->actionManager()) {
            if (KisAction *a = m_canvas->viewManager()->actionManager()->actionByName("previous_frame")) a->trigger();
        }
    });
    connect(m_revPlayBtn, &QToolButton::clicked, this, [this]() { toggleAltPlayback(1); });
    connect(m_playBtn, &QToolButton::clicked, this, [this]() {
        stopAltPlayback();
        if (m_canvas && m_canvas->viewManager() && m_canvas->viewManager()->actionManager()) {
            if (KisAction *a = m_canvas->viewManager()->actionManager()->actionByName("toggle_playback")) a->trigger();
        }
    });
    connect(m_pingPongBtn, &QToolButton::clicked, this, [this]() { toggleAltPlayback(2); });
    connect(m_nextFrameBtn, &QToolButton::clicked, this, [this]() {
        stopAltPlayback();
        if (m_canvas && m_canvas->viewManager() && m_canvas->viewManager()->actionManager()) {
            if (KisAction *a = m_canvas->viewManager()->actionManager()->actionByName("next_frame")) a->trigger();
        }
    });
    connect(m_pinStartBtn, &QToolButton::clicked, this, [this]() { onPinRangeBound(true); });
    connect(m_pinEndBtn, &QToolButton::clicked, this, [this]() { onPinRangeBound(false); });
    connect(addFrameBtn, &QToolButton::clicked, this, [this]() {
        if (m_canvas && m_canvas->viewManager() && m_canvas->viewManager()->actionManager()) {
            if (KisAction *a = m_canvas->viewManager()->actionManager()->actionByName("add_blank_frame")) a->trigger();
        }
    });
    connect(dupFrameBtn, &QToolButton::clicked, this, [this]() {
        if (m_canvas && m_canvas->viewManager() && m_canvas->viewManager()->actionManager()) {
            if (KisAction *a = m_canvas->viewManager()->actionManager()->actionByName("add_duplicate_frame")) a->trigger();
        }
    });
    connect(step1Btn, &QToolButton::clicked, this, [this]() { onRetimeStep(1); });
    connect(step2Btn, &QToolButton::clicked, this, [this]() { onRetimeStep(2); });
    connect(step3Btn, &QToolButton::clicked, this, [this]() { onRetimeStep(3); });
    connect(step4Btn, &QToolButton::clicked, this, [this]() { onRetimeStep(4); });
    connect(revSpanBtn, &QToolButton::clicked, this, &XsheetDock::onReverseSpan);
    connect(swingBtn, &QToolButton::clicked, this, [this]() {
        if (m_canvas && m_canvas->viewManager() && m_canvas->viewManager()->actionManager()) {
            if (KisAction *a = m_canvas->viewManager()->actionManager()->actionByName("anim_xsheet_swing")) a->trigger();
        }
    });
    connect(cycleBtn, &QToolButton::clicked, this, [this]() {
        if (m_canvas && m_canvas->viewManager() && m_canvas->viewManager()->actionManager()) {
            if (KisAction *a = m_canvas->viewManager()->actionManager()->actionByName("anim_xsheet_cycle")) a->trigger();
        }
    });
    connect(lockClipBtn, &QToolButton::clicked, this, [this]() {
        if (m_canvas && m_canvas->viewManager() && m_canvas->viewManager()->actionManager()) {
            if (KisAction *a = m_canvas->viewManager()->actionManager()->actionByName("anim_toggle_clip_range_lock")) a->trigger();
        }
    });
    connect(onionBtn, &QToolButton::clicked, this, [this]() {
        if (m_canvas && m_canvas->viewManager() && m_canvas->viewManager()->actionManager()) {
            if (KisAction *a = m_canvas->viewManager()->actionManager()->actionByName("toggle_onion_skin")) a->trigger();
        }
    });
    connect(&m_altPlayTimer, &QTimer::timeout, this, [this]() {
        KisImageSP img = m_canvas ? KisImageSP(m_canvas->image()) : KisImageSP();
        if (!img || !img->animationInterface()) {
            stopAltPlayback();
            return;
        }
        KisTimeSpan sp = img->animationInterface()->activePlaybackRange();
        if (!sp.isValid() || sp.isInfinite()) sp = img->animationInterface()->documentPlaybackRange();
        const int start = (sp.isValid() && !sp.isInfinite()) ? sp.start() : 0;
        const int end = (sp.isValid() && !sp.isInfinite()) ? sp.end() : 24;
        if (end <= start) return;

        int next = img->animationInterface()->currentUITime() + m_altPlayDir;
        if (m_altPlayMode == 1) {
            if (next < start) next = end;
            else if (next > end) next = start;
        } else {
            if (next >= end) { next = end; m_altPlayDir = -1; }
            else if (next <= start) { next = start; m_altPlayDir = 1; }
        }
        img->animationInterface()->switchCurrentTimeAsync(next);
    });
    connect(m_fpsSpin, qOverload<int>(&QSpinBox::valueChanged), this, [this](int fps) {
        if (KisImageSP img = m_canvas ? KisImageSP(m_canvas->image()) : KisImageSP()) {
            if (img->animationInterface() && img->animationInterface()->framerate() != fps) {
                img->animationInterface()->setFramerate(fps);
            }
        }
        if (m_altPlayTimer.isActive()) {
            m_altPlayTimer.setInterval(qMax(4, qRound(1000.0 / qMax(1, fps))));
        }
    });

    m_refreshTimer.setSingleShot(true);
    m_refreshTimer.setInterval(80);
    connect(&m_refreshTimer, &QTimer::timeout, this, &XsheetDock::refreshNow);
    connect(KisLevelViewController::instance(), &KisLevelViewController::sigLevelViewChanged,
            this, [this](bool, KisNodeSP, int) { refreshNow(); });
}

void XsheetDock::setCanvas(KoCanvasBase *canvas)
{
    if (m_canvas) {
        if (KisViewManager *vm = m_canvas->viewManager()) {
            if (vm->nodeManager()) disconnect(vm->nodeManager(), nullptr, this, nullptr);
        }
        if (KisCanvasAnimationState *st = m_canvas->animationState()) {
            disconnect(st, nullptr, this, nullptr);
        }
        if (KisImageSP img = m_canvas->image()) {
            disconnect(img.data(), nullptr, this, nullptr);
            if (img->animationInterface()) {
                disconnect(img->animationInterface(), nullptr, this, nullptr);
            }
        }
    }
    m_canvas = dynamic_cast<KisCanvas2 *>(canvas);
    m_grid->setCanvas(m_canvas);
    if (m_canvas) {
        if (KisViewManager *vm = m_canvas->viewManager()) {
            if (vm->nodeManager()) {
                connect(vm->nodeManager(), &KisNodeManager::sigNodeActivated,
                        this, [this](KisNodeSP) {
                            m_grid->invalidateGridCache();
                            m_grid->update();
                            if (m_stagePanel->isVisible()) refreshStagePanel();
                        });
            }
        }
        if (KisCanvasAnimationState *st = m_canvas->animationState()) {
            connect(st, &KisCanvasAnimationState::sigFrameChanged,
                    this, [this]() {
                        m_grid->updatePlayhead();
                    });
            connect(st, &KisCanvasAnimationState::sigPlaybackStateChanged,
                    this, [this](PlaybackState) {
                        m_grid->updatePlayhead();
                    });
        }
        if (KisImageSP img = m_canvas->image()) {
            connect(img.data(), &KisImage::sigImageModified, this, &XsheetDock::scheduleRefresh);
            connect(img.data(), &KisImage::sigNodeAddedAsync, this, &XsheetDock::scheduleRefresh);
            connect(img.data(), &KisImage::sigRemoveNodeAsync, this, &XsheetDock::scheduleRefresh);
            if (img->animationInterface()) {
                connect(img->animationInterface(), &KisImageAnimationInterface::sigUiTimeChanged,
                        this, [this](int) {
                            m_grid->updatePlayhead();
                            if (m_stagePanel->isVisible()) refreshStagePanel();
                        });
            }
        }
    }
    if (isVisible()) {
        refreshNow();
    } else {
        m_dirtyWhileHidden = true;
    }
}

void XsheetDock::showEvent(QShowEvent *event)
{
    QDockWidget::showEvent(event);
    if (m_dirtyWhileHidden) {
        m_dirtyWhileHidden = false;
        refreshNow();
    }
}

void XsheetDock::unsetCanvas()
{
    setCanvas(nullptr);
}

void XsheetDock::scheduleRefresh()
{
    if (!isVisible()) {
        m_dirtyWhileHidden = true;
        return;
    }
    if (!m_refreshTimer.isActive()) m_refreshTimer.start();
}

void XsheetDock::stopAltPlayback()
{
    m_altPlayTimer.stop();
    m_altPlayMode = 0;
    if (m_revPlayBtn) m_revPlayBtn->setChecked(false);
    if (m_pingPongBtn) m_pingPongBtn->setChecked(false);
}

void XsheetDock::toggleAltPlayback(int mode)
{
    if (m_altPlayMode == mode) {
        stopAltPlayback();
        return;
    }
    stopAltPlayback();
    KisImageSP img = m_canvas ? KisImageSP(m_canvas->image()) : KisImageSP();
    if (!img || !img->animationInterface()) return;

    m_altPlayMode = mode;
    m_altPlayDir = (mode == 1) ? -1 : 1;
    if (m_revPlayBtn) m_revPlayBtn->setChecked(mode == 1);
    if (m_pingPongBtn) m_pingPongBtn->setChecked(mode == 2);
    const int fps = qMax(1, img->animationInterface()->framerate());
    m_altPlayTimer.start(qMax(4, qRound(1000.0 / fps)));
}

void XsheetDock::onPinRangeBound(bool isStart)
{
    KisImageSP img = m_canvas ? KisImageSP(m_canvas->image()) : KisImageSP();
    if (!img || !img->animationInterface()) return;
    const int t = img->animationInterface()->currentUITime();
    const KisTimeSpan cur = img->animationInterface()->activePlaybackRange();
    const int s0 = (cur.isValid() && !cur.isInfinite()) ? cur.start() : 0;
    const int s1 = (cur.isValid() && !cur.isInfinite()) ? cur.end() : qMax(t, 24);
    const int n0 = isStart ? t : qMin(s0, t);
    const int n1 = isStart ? qMax(t, s1) : t;
    img->animationInterface()->setDocumentRange(KisTimeSpan::fromTimeToTime(n0, n1));
    m_grid->invalidateGridCache();
    m_grid->update();
    refreshTransportBar();
}

void XsheetDock::onRetimeStep(int step)
{
    KisImageSP img = m_canvas ? KisImageSP(m_canvas->image()) : KisImageSP();
    if (!img) return;
    int r0 = 0, r1 = 0;
    KisNodeSP node;
    if (!m_grid->selectedRowSpan(r0, r1, node) || !node) return;
    KisXsheetTimingOps::runReframeOnStep(img, node, r0, r1, step);
}

void XsheetDock::onReverseSpan()
{
    KisImageSP img = m_canvas ? KisImageSP(m_canvas->image()) : KisImageSP();
    if (!img) return;
    int r0 = 0, r1 = 0;
    KisNodeSP node;
    if (!m_grid->selectedRowSpan(r0, r1, node) || !node) return;
    KisXsheetTimingOps::runReverseFrames(img, node, r0, r1);
}

void XsheetDock::refreshTransportBar()
{
    if (m_stepModeCombo) {
        KConfigGroup grp = KSharedConfig::openConfig()->group(QString());
        const int curMode = std::clamp(grp.readEntry(QStringLiteral("gumdrops_anim_default_mode"), 0), 0, 3);
        if (m_stepModeCombo->currentIndex() != curMode) {
            m_stepModeCombo->blockSignals(true);
            m_stepModeCombo->setCurrentIndex(curMode);
            m_stepModeCombo->blockSignals(false);
        }
    }
    KisImageSP img = m_canvas ? KisImageSP(m_canvas->image()) : KisImageSP();
    if (!img || !img->animationInterface()) {
        m_rangeLabel->clear();
        return;
    }
    const QSignalBlocker b(m_fpsSpin);
    m_fpsSpin->setValue(img->animationInterface()->framerate());
    const KisTimeSpan sp = img->animationInterface()->activePlaybackRange();
    if (sp.isValid() && !sp.isInfinite()) {
        m_rangeLabel->setText(i18n("Range %1–%2", sp.start(), sp.end()));
    } else {
        m_rangeLabel->clear();
    }
}

void XsheetDock::refreshNow()
{
    if (KisImageSP img = m_canvas ? KisImageSP(m_canvas->image()) : KisImageSP()) {
        if (KisGroupLayer *sub = activeOpenSubXsheet(img)) {
            setWindowTitle(i18n("OpenToonz: Xsheet · %1", sub->name()));
        } else {
            setWindowTitle(i18n("OpenToonz: Xsheet"));
        }
    }
    refreshTransportBar();
    m_grid->rebuildColumns();
    if (m_stagePanel->isVisible()) {
        refreshStagePanel();
    }
}

KisSpriteLayer *XsheetDock::activeColumnSprite() const
{
    if (!m_canvas || !m_canvas->viewManager() || !m_canvas->viewManager()->nodeManager()) return nullptr;
    KisNodeSP active = m_canvas->viewManager()->nodeManager()->activeNode();
    return qobject_cast<KisSpriteLayer *>(active.data());
}

int XsheetDock::currentTime() const
{
    return activeDisplayTime(m_canvas);
}

void XsheetDock::undoable(const KUndo2MagicString &title, const std::function<void(KUndo2Command *)> &fn)
{
    KisImageSP img = m_canvas ? KisImageSP(m_canvas->image()) : KisImageSP();
    if (!img) return;
    KisProcessingApplicator app(img, img->root(), KisProcessingApplicator::NONE, KisImageSignalVector(), title);
    app.applyCommand(new KisCommandUtils::LambdaCommand([fn]() mutable {
        auto *cmd = new KUndo2Command();
        fn(cmd);
        return cmd;
    }));
    app.end();
    scheduleRefresh();
}

void XsheetDock::refreshStagePanel()
{
    KisSpriteLayer *s = activeColumnSprite();
    m_stageHint->setVisible(!s);
    m_stageForm->setVisible(s != nullptr);
    if (!s) {
        m_stageToggle->setText(i18n("Stage / Column"));
        return;
    }

    m_updatingStage = true;
    const int t = currentTime();
    const KisSpriteLayer::Pose p = s->poseAt(t);
    const bool keyed = s->hasPoseKeyAt(t);
    m_stageToggle->setText(i18n("Stage / Column: %1", s->name()));
    m_stageFrameLabel->setText(keyed ? i18n("Frame %1 ◆ keyed", t + 1) : i18n("Frame %1", t + 1));

    const QSignalBlocker b1(m_x), b2(m_y), b3(m_rotation), b4(m_scale), b5(m_flipH), b6(m_flipV),
        b7(m_pivotX), b8(m_pivotY), b9(m_interp), b10(m_step), b11(m_sampling);
    m_x->setValue(p.x);
    m_y->setValue(p.y);
    m_rotation->setValue(p.rotation);
    m_scale->setValue(qAbs(p.scaleX));
    m_flipH->setChecked(p.scaleX < 0);
    m_flipV->setChecked(p.scaleY < 0);
    const QPointF piv = s->pivot();
    m_pivotX->setValue(piv.x());
    m_pivotY->setValue(piv.y());
    m_sampling->setCurrentIndex(int(s->sampling()));

    int mode = 0;
    int step = 1;
    for (const QString &id : KisSpriteLayer::poseChannelIds()) {
        auto *ch = dynamic_cast<KisScalarKeyframeChannel *>(s->getKeyframeChannel(id));
        if (KisScalarKeyframeSP kf = ch ? ch->keyframeAt<KisScalarKeyframe>(t) : KisScalarKeyframeSP()) {
            mode = int(kf->interpolationMode());
            step = qBound(1, kf->step(), 4);
            break;
        }
    }
    m_interp->setCurrentIndex(mode);
    m_interp->setEnabled(keyed);
    m_step->setCurrentIndex(step - 1);
    m_step->setEnabled(keyed && mode != int(KisScalarKeyframe::Constant));
    m_clearBtn->setEnabled(keyed);

    if (KisImageSP img = m_canvas ? KisImageSP(m_canvas->image()) : KisImageSP()) {
        const QSignalBlocker bp(m_parentPeg), bh(m_parentHook);
        m_parentPeg->clear();
        m_parentPeg->addItem(i18n("None"), QString());
        int selIdx = 0;
        QVector<KisNodeSP> cols;
        collectSceneColumns(img->root().data(), cols);
        for (const KisNodeSP &node : cols) {
            if (node.data() == s) continue;
            m_parentPeg->addItem(node->name(), node->uuid().toString());
            if (node->uuid().toString() == s->parentPegUuid()) {
                selIdx = m_parentPeg->count() - 1;
            }
        }
        m_parentPeg->setCurrentIndex(selIdx);
        m_parentHook->setCurrentIndex(qBound(0, s->parentHookIndex(), KisSpriteLayer::MaxHookIndex));
        m_parentHook->setEnabled(selIdx > 0);
    }

    m_updatingStage = false;
}

void XsheetDock::onPoseEdited(const QString &channelId, qreal value)
{
    KisSpriteLayer *s = activeColumnSprite();
    if (!s || m_updatingStage) return;
    const int t = currentTime();
    undoable(kundo2_i18n("Column Pose"), [s, channelId, t, value](KUndo2Command *parent) {
        s->setPoseValue(channelId, t, value, parent);
    });
}

void XsheetDock::onFlip(bool horizontal)
{
    KisSpriteLayer *s = activeColumnSprite();
    if (!s) return;
    const int t = currentTime();
    const KisSpriteLayer::Pose p = s->poseAt(t);
    const QString id = horizontal ? KisKeyframeChannel::ScaleX.id() : KisKeyframeChannel::ScaleY.id();
    const qreal v = -(horizontal ? p.scaleX : p.scaleY);
    undoable(kundo2_i18n("Flip Column"), [s, id, t, v](KUndo2Command *parent) {
        s->setPoseValue(id, t, v, parent);
    });
}

void XsheetDock::onSetPivot(const QPointF &pivot)
{
    KisSpriteLayer *s = activeColumnSprite();
    if (!s || m_updatingStage || s->pivot() == pivot) return;
    undoable(kundo2_i18n("Column Pivot"), [s, pivot](KUndo2Command *parent) {
        s->setPivot(pivot, parent);
    });
}

void XsheetDock::onSetInterpolation(int mode)
{
    KisSpriteLayer *s = activeColumnSprite();
    if (!s || m_updatingStage) return;
    const int t = currentTime();
    undoable(kundo2_i18n("Column Pose Interpolation"), [s, t, mode](KUndo2Command *parent) {
        for (const QString &id : KisSpriteLayer::poseChannelIds()) {
            auto *ch = dynamic_cast<KisScalarKeyframeChannel *>(s->getKeyframeChannel(id));
            if (KisScalarKeyframeSP kf = ch ? ch->keyframeAt<KisScalarKeyframe>(t) : KisScalarKeyframeSP()) {
                kf->setInterpolationMode(KisScalarKeyframe::InterpolationMode(mode), parent);
            }
        }
    });
}

void XsheetDock::onSetCurveStep(int index)
{
    KisSpriteLayer *s = activeColumnSprite();
    if (!s || m_updatingStage) return;
    const int t = currentTime();
    const int step = qBound(1, index + 1, 4);
    undoable(kundo2_i18n("Column Pose Step"), [s, t, step](KUndo2Command *parent) {
        for (const QString &id : KisSpriteLayer::poseChannelIds()) {
            auto *ch = dynamic_cast<KisScalarKeyframeChannel *>(s->getKeyframeChannel(id));
            if (KisScalarKeyframeSP kf = ch ? ch->keyframeAt<KisScalarKeyframe>(t) : KisScalarKeyframeSP()) {
                kf->setStep(step, parent);
            }
        }
    });
}

void XsheetDock::onParentChanged()
{
    KisSpriteLayer *s = activeColumnSprite();
    KisImageSP img = m_canvas ? KisImageSP(m_canvas->image()) : KisImageSP();
    if (!s || !img || m_updatingStage) return;
    const QString uuid = m_parentPeg->currentData().toString();
    KisNodeSP parentNode = uuid.isEmpty() ? KisNodeSP() : KisLayerUtils::findNodeByUuid(img->root(), QUuid(uuid));
    const int hookIdx = parentNode ? m_parentHook->currentData().toInt() : 0;
    s->setParentPeg(parentNode, hookIdx);
    refreshStagePanel();
}

// =========================================================================
// Plugin & Factory Registration
// =========================================================================

class XsheetDockFactory : public KoDockFactoryBase
{
public:
    QString id() const override { return QStringLiteral("XsheetDocker"); }
    DockPosition defaultDockPosition() const override { return DockRight; }
    QDockWidget *createDockWidget() override
    {
        auto *dock = new XsheetDock();
        dock->setObjectName(id());
        return dock;
    }
};

class XsheetDockerPlugin : public QObject
{
    Q_OBJECT
public:
    XsheetDockerPlugin(QObject *parent, const QVariantList &)
        : QObject(parent)
    {
        KoDockRegistry::instance()->add(new XsheetDockFactory());
    }
};

K_PLUGIN_FACTORY_WITH_JSON(XsheetDockerPluginFactory, "krita_xsheetdocker.json",
                           registerPlugin<XsheetDockerPlugin>();)

#include "XsheetDocker.moc"
