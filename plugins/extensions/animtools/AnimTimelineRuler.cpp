/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "AnimTimelineRuler.h"

#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QPolygonF>
#include <QWheelEvent>
#include <algorithm>
#include <cmath>

#include <KConfigGroup>
#include <KSharedConfig>

#include <KisViewManager.h>
#include <kis_canvas2.h>
#include <kis_image.h>
#include <kis_image_animation_interface.h>
#include <kis_keyframe.h>
#include <kis_keyframe_channel.h>
#include <kis_node.h>

namespace {

constexpr int kButtonAreaW = 84;
constexpr int kHeaderH = 24;
constexpr int kFooterH = 18;
constexpr int kPadL = 14;
constexpr int kPadR = 10;

QColor kritaLayerColor(int label, int idx)
{
    switch (label) {
    case 1: return QColor(190, 90, 90);
    case 2: return QColor(202, 140, 80);
    case 3: return QColor(200, 190, 90);
    case 4: return QColor(110, 190, 110);
    case 5: return QColor(90, 160, 200);
    case 6: return QColor(140, 120, 200);
    case 7: return QColor(150, 150, 150);
    case 8: return QColor(95, 95, 95);
    default: {
        static const QColor kPalette[] = {
            QColor(100, 180, 255),
            QColor(110, 210, 130),
            QColor(240, 185, 90),
            QColor(210, 120, 220),
            QColor(100, 210, 210)
        };
        return kPalette[idx % 5];
    }
    }
}

void collectAnimatedLanes(KisNodeSP node, const KisNode *active,
                          QVector<QPair<KisNodeSP, QVector<int>>> &out)
{
    if (!node) return;
    if (KisKeyframeChannel *ch = node->getKeyframeChannel(KisKeyframeChannel::Raster.id(), false)) {
        const QSet<int> times = ch->allKeyframeTimes();
        if (!times.isEmpty()) {
            QVector<int> sorted;
            sorted.reserve(times.size());
            for (int t : times) sorted.append(t);
            std::sort(sorted.begin(), sorted.end());
            out.append({node, sorted});
        }
    }
    KisNodeSP child = node->firstChild();
    while (child) {
        collectAnimatedLanes(child, active, out);
        child = child->nextSibling();
    }
}

} // namespace

AnimTimelineRuler::AnimTimelineRuler(KisViewManager *vm, AnimScrubber *scrubber, QWidget *parent)
    : QWidget(parent)
    , m_vm(vm)
    , m_scrubber(scrubber)
{
    setAttribute(Qt::WA_TranslucentBackground, true);
    setAttribute(Qt::WA_NoSystemBackground, true);
    setAutoFillBackground(false);
    setFocusPolicy(Qt::NoFocus);
    setCursor(Qt::ArrowCursor);

    KConfigGroup grp = KSharedConfig::openConfig()->group(QString());
    m_enabled = (grp.readEntry(QStringLiteral("gumdrops_anim_timeline_ruler_enabled"), QStringLiteral("1")) == QLatin1String("1"));
    const int w = std::clamp(grp.readEntry(QStringLiteral("gumdrops_anim_ruler_width"), 700), 420, 1400);
    const int h = std::clamp(grp.readEntry(QStringLiteral("gumdrops_anim_ruler_height"), 100), 84, 240);
    resize(w, h);

    if (m_scrubber) {
        connect(m_scrubber, &AnimScrubber::scrubModeChanged, this, [this]() { update(); });
        connect(m_scrubber, &AnimScrubber::clipLockChanged, this, [this]() { update(); });
    }
    hide();
}

void AnimTimelineRuler::ensureParentedToCanvas()
{
    if (!m_vm || !m_vm->canvasBase() || !m_vm->canvasBase()->canvasWidget()) return;
    QWidget *cw = m_vm->canvasBase()->canvasWidget();
    if (parentWidget() != cw) {
        setParent(cw);
        loadPosition();
    }
}

void AnimTimelineRuler::loadPosition()
{
    QWidget *p = parentWidget();
    if (!p) return;
    // Wait until the canvas widget has its real laid-out size; clamping against
    // a tiny pre-layout size would slam the saved coordinates into (4, 4).
    if (p->width() < width() + 16 || p->height() < height() + 16) {
        QTimer::singleShot(150, this, &AnimTimelineRuler::loadPosition);
        return;
    }
    KConfigGroup grp = KSharedConfig::openConfig()->group(QString());
    const int defX = std::max(12, (p->width() - width()) / 2);
    const int defY = std::max(12, p->height() - height() - 18);
    int x = grp.readEntry(QStringLiteral("gumdrops_anim_ruler_rel_x"), defX);
    int y = grp.readEntry(QStringLiteral("gumdrops_anim_ruler_rel_y"), defY);
    x = std::clamp(x, 4, std::max(4, p->width() - width() - 4));
    y = std::clamp(y, 4, std::max(4, p->height() - height() - 4));
    move(x, y);
}

void AnimTimelineRuler::savePosition()
{
    KConfigGroup grp = KSharedConfig::openConfig()->group(QString());
    grp.writeEntry(QStringLiteral("gumdrops_anim_ruler_rel_x"), x());
    grp.writeEntry(QStringLiteral("gumdrops_anim_ruler_rel_y"), y());
    grp.sync();
}

void AnimTimelineRuler::setRulerEnabled(bool enabled)
{
    m_enabled = enabled;
    KConfigGroup grp = KSharedConfig::openConfig()->group(QString());
    grp.writeEntry(QStringLiteral("gumdrops_anim_timeline_ruler_enabled"), enabled ? QStringLiteral("1") : QStringLiteral("0"));
    syncVisibility();
}

void AnimTimelineRuler::toggleRuler()
{
    setRulerEnabled(!m_enabled);
}

void AnimTimelineRuler::setFrameLocked(bool locked)
{
    if (m_frameLocked == locked) return;
    m_frameLocked = locked;
    update();
}

void AnimTimelineRuler::setOnionBadge(const QString &badge)
{
    if (m_onionBadge == badge) return;
    m_onionBadge = badge;
    update();
}

void AnimTimelineRuler::attachToImage(KisImage *image)
{
    if (!image) {
        if (m_connectedImage && m_connectedImage->animationInterface()) {
            m_connectedImage->animationInterface()->disconnect(this);
        }
        m_connectedImage = nullptr;
        m_lanes.clear();
        hide();
        if (parentWidget()) {
            setParent(nullptr);
        }
        return;
    }
    ensureParentedToCanvas();
    if (m_connectedImage == image) {
        refreshNow();
        return;
    }
    if (m_connectedImage && m_connectedImage->animationInterface()) {
        m_connectedImage->animationInterface()->disconnect(this);
    }
    m_connectedImage = image;
    if (m_connectedImage && m_connectedImage->animationInterface()) {
        KisImageAnimationInterface *anim = m_connectedImage->animationInterface();
        connect(anim, &KisImageAnimationInterface::sigUiTimeChanged,
                this, &AnimTimelineRuler::slotTimeChanged, Qt::UniqueConnection);
        connect(anim, &KisImageAnimationInterface::sigDocumentRangeChanged,
                this, &AnimTimelineRuler::slotKeyframesChanged, Qt::UniqueConnection);
        connect(anim, &KisImageAnimationInterface::sigPlaybackRangeChanged,
                this, &AnimTimelineRuler::slotKeyframesChanged, Qt::UniqueConnection);
        connect(anim, &KisImageAnimationInterface::sigKeyframeAdded,
                this, &AnimTimelineRuler::slotKeyframesChanged, Qt::UniqueConnection);
        connect(anim, &KisImageAnimationInterface::sigKeyframeRemoved,
                this, &AnimTimelineRuler::slotKeyframesChanged, Qt::UniqueConnection);
        connect(anim, &KisImageAnimationInterface::sigFramerateChanged,
                this, &AnimTimelineRuler::slotKeyframesChanged, Qt::UniqueConnection);
    }
    refreshNow();
}

void AnimTimelineRuler::slotTimeChanged(int time)
{
    m_currentTime = time;
    syncVisibility();
    update();
}

void AnimTimelineRuler::slotKeyframesChanged()
{
    refreshNow();
}

void AnimTimelineRuler::refreshNow()
{
    ensureParentedToCanvas();
    m_lanes.clear();

    if (!m_vm || !m_vm->image() || !m_vm->image()->animationInterface()) {
        hide();
        return;
    }

    KisImage *img = m_vm->image().data();
    KisImageAnimationInterface *anim = img->animationInterface();
    m_currentTime = anim->currentUITime();
    m_fps = std::max(1, anim->framerate());
    AnimScrubber::playbackSpan(img, m_startFrame, m_endFrame);
    const int lastKey = AnimScrubber::lastKeyframeAcrossAllLayers(img);
    if (m_endFrame < lastKey) m_endFrame = lastKey;
    if (m_endFrame <= m_startFrame) m_endFrame = m_startFrame + 24;

    const KisNode *active = m_vm->activeNode().data();
    QVector<QPair<KisNodeSP, QVector<int>>> rawLanes;
    collectAnimatedLanes(img->root(), active, rawLanes);

    for (const auto &pair : rawLanes) {
        LayerLane lane;
        lane.name = pair.first->name();
        lane.colorLabel = pair.first->colorLabelIndex();
        lane.isActive = (pair.first.data() == active);
        lane.keyframes = pair.second;
        m_lanes.append(lane);
    }

    // Grow height cleanly if there are multiple animated lanes
    KConfigGroup grp = KSharedConfig::openConfig()->group(QString());
    const int minH = std::clamp(grp.readEntry(QStringLiteral("gumdrops_anim_ruler_height"), 100), 84, 240);
    const int laneCount = std::max(1, int(m_lanes.size()));
    const int desiredH = std::clamp(std::max(minH, kHeaderH + kFooterH + 14 + laneCount * 16), 84, 240);
    if (height() != desiredH) {
        resize(width(), desiredH);
        loadPosition();
    }

    syncVisibility();
    update();
}

void AnimTimelineRuler::syncVisibility()
{
    const bool animated = m_vm && m_vm->image() && m_vm->image()->animationInterface()
                          && m_vm->image()->animationInterface()->hasAnimation();
    if (m_enabled && animated && parentWidget()) {
        if (!isVisible()) {
            loadPosition();
            show();
            raise();
        }
    } else if (isVisible()) {
        hide();
    }
}

QRectF AnimTimelineRuler::trackRect() const
{
    const double left = kPadL;
    const double right = std::max(left + 60.0, double(width()) - kButtonAreaW - kPadR);
    const double top = kHeaderH + 4;
    const double bottom = std::max(top + 24.0, double(height()) - kFooterH - 4);
    return QRectF(left, top, right - left, bottom - top);
}

double AnimTimelineRuler::xForFrame(int frame) const
{
    const QRectF tr = trackRect();
    const int span = std::max(1, m_endFrame - m_startFrame);
    const double ratio = double(frame - m_startFrame) / double(span);
    return tr.left() + std::clamp(ratio, 0.0, 1.0) * tr.width();
}

int AnimTimelineRuler::frameFromX(double x) const
{
    const QRectF tr = trackRect();
    const int span = std::max(1, m_endFrame - m_startFrame);
    const double ratio = std::clamp((x - tr.left()) / std::max(1.0, tr.width()), 0.0, 1.0);
    return m_startFrame + int(std::round(ratio * span));
}

void AnimTimelineRuler::paintEvent(QPaintEvent * /*event*/)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    // Translucent dark exposure-sheet panel
    p.setPen(QPen(QColor(72, 74, 86, 220), 1.0));
    p.setBrush(QColor(26, 26, 30, 224));
    p.drawRoundedRect(rect().adjusted(1, 1, -1, -1), 8, 8);

    const QRectF tr = trackRect();

    // --- Header row: frame counter + badges + transport ---
    QFont headerFont = p.font();
    headerFont.setPointSize(9);
    headerFont.setBold(true);
    p.setFont(headerFont);

    const QString frameStr = QStringLiteral("%1 / %2").arg(m_currentTime).arg(m_endFrame);
    p.setPen(QColor(240, 240, 248));
    p.drawText(kPadL, 17, frameStr);
    double bx = kPadL + p.fontMetrics().horizontalAdvance(frameStr) + 10;

    // Active layer name (matching timeline_ruler.py)
    QString activeName;
    int activeIdx = 0;
    for (int i = 0; i < m_lanes.size(); ++i) {
        if (m_lanes[i].isActive) {
            activeName = m_lanes[i].name;
            activeIdx = i + 1;
            break;
        }
    }
    if (!activeName.isEmpty()) {
        if (m_lanes.size() > 1) {
            activeName += QStringLiteral(" [%1/%2]").arg(activeIdx).arg(m_lanes.size());
        }
        const QString elided = p.fontMetrics().elidedText(activeName, Qt::ElideMiddle, 140);
        p.setPen(QColor(110, 185, 255));
        p.drawText(int(bx), 17, elided);
        bx += p.fontMetrics().horizontalAdvance(elided) + 10;
    }

    QFont badgeFont = p.font();
    badgeFont.setPointSize(8);
    badgeFont.setBold(true);
    p.setFont(badgeFont);

    auto drawBadge = [&](const QString &text, const QColor &bg, const QColor &fg) -> QRectF {
        const int tw = p.fontMetrics().horizontalAdvance(text) + 12;
        QRectF r(bx, 5, tw, 16);
        p.setPen(Qt::NoPen);
        p.setBrush(bg);
        p.drawRoundedRect(r, 4, 4);
        p.setPen(fg);
        p.drawText(r, Qt::AlignCenter, text);
        bx += tw + 6;
        return r;
    };

    const QString modeText = m_scrubber ? m_scrubber->scrubModeName() : QStringLiteral("Normal");
    m_modeBadgeRect = drawBadge(modeText, QColor(52, 64, 88, 220), QColor(180, 215, 255));

    m_fpsBadgeRect = drawBadge(QStringLiteral("%1 fps").arg(m_fps), QColor(50, 52, 60, 220), QColor(205, 205, 215));

    if (m_scrubber && m_scrubber->isClipRangeLocked()) {
        drawBadge(QStringLiteral("CLIP"), QColor(95, 65, 35, 220), QColor(255, 195, 110));
    }
    if (m_frameLocked) {
        drawBadge(QStringLiteral("LOCK"), QColor(110, 45, 45, 220), QColor(255, 165, 165));
    }
    if (!m_onionBadge.isEmpty()) {
        drawBadge(m_onionBadge, QColor(45, 85, 60, 220), QColor(150, 240, 175));
    }

    // Mini transport buttons aligned right of header before 2x2 button grid
    const double tRight = tr.right();
    m_playPpRect  = QRectF(tRight - 22, 5, 20, 16);
    m_playFwdRect = QRectF(tRight - 46, 5, 20, 16);
    m_playRevRect = QRectF(tRight - 70, 5, 20, 16);
    auto drawMiniBtn = [&](const QRectF &r, const QString &sym) {
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(48, 50, 58, 210));
        p.drawRoundedRect(r, 3, 3);
        p.setPen(QColor(215, 215, 225));
        p.drawText(r, Qt::AlignCenter, sym);
    };
    drawMiniBtn(m_playRevRect, QStringLiteral("◄"));
    drawMiniBtn(m_playFwdRect, QStringLiteral("▶"));
    drawMiniBtn(m_playPpRect,  QStringLiteral("⇄"));

    // --- Ruler Track & Frame Ticks ---
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(38, 40, 46, 215));
    p.drawRoundedRect(tr, 5, 5);

    const int span = std::max(1, m_endFrame - m_startFrame);
    const double ppf = tr.width() / double(span);

    // Choose readable tick step
    int majorStep = 1;
    if (ppf < 4.0) majorStep = 20;
    else if (ppf < 8.0) majorStep = 10;
    else if (ppf < 16.0) majorStep = 5;
    else if (ppf < 28.0) majorStep = 2;

    QFont numFont = p.font();
    numFont.setPointSize(7);
    numFont.setBold(false);
    p.setFont(numFont);

    for (int f = m_startFrame; f <= m_endFrame; ++f) {
        const double fx = xForFrame(f);
        const bool isMajor = ((f - m_startFrame) % majorStep == 0) || f == m_endFrame;
        if (isMajor) {
            p.setPen(QPen(QColor(95, 98, 112, 180), 1.0));
            p.drawLine(QPointF(fx, tr.top()), QPointF(fx, tr.bottom()));
            p.setPen(QColor(155, 158, 170));
            p.drawText(QRectF(fx - 14, tr.bottom() + 2, 28, kFooterH - 2),
                       Qt::AlignCenter, QString::number(f));
        } else if (ppf >= 5.0) {
            p.setPen(QPen(QColor(65, 67, 78, 130), 1.0));
            p.drawLine(QPointF(fx, tr.top() + 3), QPointF(fx, tr.bottom() - 3));
        }
    }

    // --- Layer Lanes & Keyframes ---
    const int laneCount = std::max(1, int(m_lanes.size()));
    const double laneH = tr.height() / double(laneCount);
    for (int i = 0; i < m_lanes.size(); ++i) {
        const LayerLane &lane = m_lanes[i];
        const double yTop = tr.top() + i * laneH;
        const double yMid = yTop + laneH * 0.5;
        const QColor col = kritaLayerColor(lane.colorLabel, i);

        if (lane.isActive) {
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(col.red(), col.green(), col.blue(), 34));
            p.drawRect(QRectF(tr.left() + 1, yTop + 1, tr.width() - 2, std::max(2.0, laneH - 2)));
        }

        // Baseline
        p.setPen(QPen(QColor(col.red(), col.green(), col.blue(), lane.isActive ? 130 : 60), 1.0));
        p.drawLine(QPointF(tr.left() + 2, yMid), QPointF(tr.right() - 2, yMid));

        // Keyframe diamonds / pills
        const double r = std::clamp(laneH * 0.34, 3.0, 6.0);
        for (int k = 0; k < lane.keyframes.size(); ++k) {
            const int kf = lane.keyframes[k];
            if (kf < m_startFrame || kf > m_endFrame) continue;
            const double fx = xForFrame(kf);
            QColor kc = col;
            if (lane.isActive) {
                if (lane.keyframes.size() == 1) kc = QColor(220, 100, 220);
                else if (k == 0) kc = QColor(100, 220, 100);
                else if (k == lane.keyframes.size() - 1) kc = QColor(255, 140, 100);
                else kc = QColor(255, 200, 100);
            }
            p.setPen(QPen(QColor(20, 20, 24, 220), 1.0));
            p.setBrush(kc);
            QPolygonF diamond;
            diamond << QPointF(fx, yMid - r)
                    << QPointF(fx + r, yMid)
                    << QPointF(fx, yMid + r)
                    << QPointF(fx - r, yMid);
            p.drawPolygon(diamond);
        }
    }

    // --- Clip Start / End Brackets ---
    const bool locked = m_scrubber && m_scrubber->isClipRangeLocked();
    const QColor bracketCol = locked ? QColor(255, 175, 70, 230) : QColor(100, 170, 240, 180);
    p.setPen(QPen(bracketCol, 2.0));
    p.drawLine(QPointF(tr.left(), tr.top()), QPointF(tr.left(), tr.bottom()));
    p.drawLine(QPointF(tr.right(), tr.top()), QPointF(tr.right(), tr.bottom()));

    // --- Playhead Needle + Triangle ---
    const double curX = xForFrame(m_currentTime);
    p.setPen(QPen(QColor(235, 70, 70, 245), 2.0));
    p.drawLine(QPointF(curX, tr.top() - 2), QPointF(curX, tr.bottom() + 2));
    QPolygonF head;
    head << QPointF(curX - 5, tr.top() - 5)
         << QPointF(curX + 5, tr.top() - 5)
         << QPointF(curX, tr.top() + 1);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(235, 70, 70, 245));
    p.drawPolygon(head);

    // --- Right-side 2x2 Button Grid ---
    const double gx = width() - kButtonAreaW + 2;
    const double gy = 8;
    const double bw = 34;
    const double bh = std::max(28.0, (height() - 20.0) * 0.5);
    const double gap = 4;

    m_btnStartRect = QRectF(gx, gy, bw, bh);
    m_btnEndRect   = QRectF(gx + bw + gap, gy, bw, bh);
    m_btnOnionRect = QRectF(gx, gy + bh + gap, bw, bh);
    m_btnLockRect  = QRectF(gx + bw + gap, gy + bh + gap, bw, bh);

    QFont btnFont = p.font();
    btnFont.setPointSize(8);
    btnFont.setBold(true);
    p.setFont(btnFont);

    auto drawGridBtn = [&](const QRectF &r, const QString &label, bool active) {
        p.setPen(QPen(active ? QColor(120, 190, 255, 220) : QColor(75, 78, 90, 200), 1.0));
        p.setBrush(active ? QColor(55, 80, 115, 230) : QColor(42, 44, 52, 225));
        p.drawRoundedRect(r, 5, 5);
        p.setPen(QColor(230, 232, 240));
        p.drawText(r, Qt::AlignCenter, label);
    };

    drawGridBtn(m_btnStartRect, QStringLiteral("["), false);
    drawGridBtn(m_btnEndRect,   QStringLiteral("]"), false);
    drawGridBtn(m_btnOnionRect, QStringLiteral("On"), !m_onionBadge.isEmpty());
    drawGridBtn(m_btnLockRect,  locked ? QStringLiteral("Lck") : QStringLiteral("Unl"), locked);
}

void AnimTimelineRuler::mousePressEvent(QMouseEvent *event)
{
    const QPointF pos = event->position();

    if (event->button() == Qt::RightButton) {
        m_moving = true;
        m_moveStartGlobal = event->globalPosition().toPoint();
        m_moveStartPos = this->pos();
        event->accept();
        return;
    }

    if (event->button() == Qt::LeftButton) {
        if (m_btnStartRect.contains(pos)) { Q_EMIT requestSetClipStart(); event->accept(); return; }
        if (m_btnEndRect.contains(pos))   { Q_EMIT requestSetClipEnd(); event->accept(); return; }
        if (m_btnOnionRect.contains(pos)) { Q_EMIT requestToggleOnion(); event->accept(); return; }
        if (m_btnLockRect.contains(pos))  { Q_EMIT requestToggleClipLock(); event->accept(); return; }
        if (m_modeBadgeRect.contains(pos) && m_scrubber) {
            m_scrubber->cycleScrubMode(1);
            event->accept();
            return;
        }
        if (m_playRevRect.contains(pos) && m_scrubber) { m_scrubber->toggleReversePlay(); event->accept(); return; }
        if (m_playPpRect.contains(pos) && m_scrubber)  { m_scrubber->togglePingPongPlay(); event->accept(); return; }
        if (m_playFwdRect.contains(pos))               { Q_EMIT requestTogglePlay(); event->accept(); return; }

        if (trackRect().adjusted(-6, -6, 6, 6).contains(pos)) {
            m_seeking = true;
            if (m_scrubber) m_scrubber->seekToFrame(frameFromX(pos.x()));
            event->accept();
            return;
        }

        // Drag header area to reposition
        m_moving = true;
        m_moveStartGlobal = event->globalPosition().toPoint();
        m_moveStartPos = this->pos();
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

void AnimTimelineRuler::mouseMoveEvent(QMouseEvent *event)
{
    if (m_moving) {
        QPoint next = m_moveStartPos + (event->globalPosition().toPoint() - m_moveStartGlobal);
        if (QWidget *p = parentWidget()) {
            next.setX(std::clamp(next.x(), 4, std::max(4, p->width() - width() - 4)));
            next.setY(std::clamp(next.y(), 4, std::max(4, p->height() - height() - 4)));
        }
        move(next);
        event->accept();
        return;
    }
    if (m_seeking && m_scrubber) {
        m_scrubber->seekToFrame(frameFromX(event->position().x()));
        event->accept();
        return;
    }
    QWidget::mouseMoveEvent(event);
}

void AnimTimelineRuler::mouseReleaseEvent(QMouseEvent *event)
{
    if (m_moving) {
        m_moving = false;
        savePosition();
        event->accept();
        return;
    }
    if (m_seeking) {
        m_seeking = false;
        event->accept();
        return;
    }
    QWidget::mouseReleaseEvent(event);
}

void AnimTimelineRuler::wheelEvent(QWheelEvent *event)
{
    const int dy = event->angleDelta().y();
    if (dy != 0 && m_scrubber) {
        m_scrubber->stepFrame(dy > 0 ? 1 : -1);
        event->accept();
        return;
    }
    QWidget::wheelEvent(event);
}
