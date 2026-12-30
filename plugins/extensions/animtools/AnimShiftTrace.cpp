/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "AnimShiftTrace.h"

#include <QApplication>
#include <QFontMetrics>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QtMath>

#include <KisViewManager.h>
#include <kis_canvas2.h>
#include <kis_coordinates_converter.h>
#include <kis_image.h>
#include <kis_image_animation_interface.h>
#include <kis_node.h>
#include <kis_onion_skin_compositor.h>
#include <kis_paint_layer.h>
#include <kis_raster_keyframe_channel.h>

AnimShiftTraceHud::AnimShiftTraceHud(QWidget *parent)
    : QWidget(parent)
{
    setAttribute(Qt::WA_TransparentForMouseEvents, true);
    setAttribute(Qt::WA_TranslucentBackground, true);
    setFocusPolicy(Qt::NoFocus);
    hide();
}

void AnimShiftTraceHud::updateState(bool editMode, int activeGhost, bool hasOffsets, const QString &flipLabel)
{
    m_editMode = editMode;
    m_activeGhost = activeGhost;
    m_hasOffsets = hasOffsets;
    m_flipLabel = flipLabel;

    if (!m_editMode && !m_hasOffsets && m_flipLabel.isEmpty()) {
        hide();
        return;
    }

    QFont f = font();
    f.setPointSize(9);
    f.setBold(true);
    setFont(f);
    QFontMetrics fm(f);

    QString text;
    if (m_editMode) {
        const QString ghostTag = (m_activeGhost == 0) ? QStringLiteral("PREV (-1)") : QStringLiteral("NEXT (+1)");
        text = QStringLiteral("SHIFT & TRACE [%1]  |  Drag: Move · Ctrl: Rotate · Shift: Scale · Tab: Switch · R: Reset · Esc: Done")
                   .arg(ghostTag);
    } else if (!m_flipLabel.isEmpty()) {
        text = QStringLiteral("SHIFT & TRACE FLIP: %1").arg(m_flipLabel);
    } else {
        text = QStringLiteral("SHIFT & TRACE ACTIVE");
    }

    const int w = fm.horizontalAdvance(text) + 24;
    const int h = fm.height() + 12;
    resize(w, h);
    show();
    raise();
    update();
}

void AnimShiftTraceHud::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    QColor bg = m_editMode ? QColor(28, 92, 168, 215) : QColor(36, 36, 42, 195);
    if (!m_flipLabel.isEmpty()) {
        bg = QColor(156, 76, 24, 215);
    }
    p.setPen(QPen(QColor(255, 255, 255, 70), 1.0));
    p.setBrush(bg);
    p.drawRoundedRect(rect().adjusted(1, 1, -1, -1), 6, 6);

    p.setPen(Qt::white);
    QString text;
    if (m_editMode) {
        const QString ghostTag = (m_activeGhost == 0) ? QStringLiteral("PREV (-1)") : QStringLiteral("NEXT (+1)");
        text = QStringLiteral("SHIFT & TRACE [%1]  |  Drag: Move · Ctrl: Rotate · Shift: Scale · Tab: Switch · R: Reset · Esc: Done")
                   .arg(ghostTag);
    } else if (!m_flipLabel.isEmpty()) {
        text = QStringLiteral("SHIFT & TRACE FLIP: %1").arg(m_flipLabel);
    } else {
        text = QStringLiteral("SHIFT & TRACE ACTIVE");
    }
    p.drawText(rect(), Qt::AlignCenter, text);
}

AnimShiftTrace::AnimShiftTrace(KisViewManager *vm, QObject *parent)
    : QObject(parent)
    , m_vm(vm)
{
}

AnimShiftTrace::~AnimShiftTrace()
{
    exitEditMode();
    if (m_hud) {
        delete m_hud.data();
    }
}

KisCanvas2 *AnimShiftTrace::activeCanvas() const
{
    return m_vm ? m_vm->canvasBase() : nullptr;
}

void AnimShiftTrace::ensureOnionSkinOn()
{
    if (!m_vm) return;
    KisPaintLayer *pl = qobject_cast<KisPaintLayer *>(m_vm->activeNode().data());
    if (pl && !pl->onionSkinEnabled()) {
        pl->setOnionSkinEnabled(true);
    }
}

QPointF AnimShiftTrace::activeGhostPivotImage() const
{
    if (!m_vm || !m_vm->image()) return QPointF();
    KisPaintLayer *pl = qobject_cast<KisPaintLayer *>(m_vm->activeNode().data());
    if (pl && pl->paintDevice()) {
        KisRasterKeyframeChannel *ch = pl->paintDevice()->keyframeChannel();
        if (ch) {
            const int cur = ch->activeKeyframeTime(m_vm->image()->animationInterface()->currentTime());
            const int ghostTime = (m_activeGhost == 0) ? ch->previousKeyframeTime(cur)
                                                       : ch->nextKeyframeTime(cur);
            if (KisKeyframeSP kf = ch->keyframeAt(ghostTime)) {
                const QRect bounds = ch->frameExtents(kf);
                if (!bounds.isEmpty()) {
                    const QTransform t = KisOnionSkinCompositor::instance()->shiftTraceGhostTransform(m_activeGhost);
                    return t.map(QRectF(bounds).center());
                }
            }
        }
    }
    return QRectF(m_vm->image()->bounds()).center();
}

void AnimShiftTrace::positionHud()
{
    KisCanvas2 *canvas = activeCanvas();
    if (!canvas || !canvas->canvasWidget()) return;
    QWidget *cw = canvas->canvasWidget();
    if (!m_hud) {
        m_hud = new AnimShiftTraceHud(cw);
    } else if (m_hud->parentWidget() != cw) {
        m_hud->setParent(cw);
    }
    const int x = qMax(8, (cw->width() - m_hud->width()) / 2);
    const int y = 12;
    m_hud->move(x, y);
}

void AnimShiftTrace::refreshHud()
{
    auto *comp = KisOnionSkinCompositor::instance();
    const bool enabled = comp->shiftTraceEnabled();
    const bool hasOffsets = enabled && comp->hasShiftTraceOffsets();

    QString flipLabel;
    if (enabled) {
        const auto fm = comp->shiftTraceFlipMode();
        if (fm == KisOnionSkinCompositor::ShiftTraceFlipMode::PrevGhost) {
            flipLabel = QStringLiteral("PREV (-1)");
        } else if (fm == KisOnionSkinCompositor::ShiftTraceFlipMode::NextGhost) {
            flipLabel = QStringLiteral("NEXT (+1)");
        }
    }

    if (m_editMode || hasOffsets || !flipLabel.isEmpty()) {
        positionHud();
    }
    if (m_hud) {
        m_hud->updateState(m_editMode, m_activeGhost, hasOffsets, flipLabel);
        if (m_hud->isVisible()) {
            positionHud();
        }
    }
}

void AnimShiftTrace::toggleEnabled()
{
    auto *comp = KisOnionSkinCompositor::instance();
    const bool next = !comp->shiftTraceEnabled();
    if (next) {
        ensureOnionSkinOn();
    } else {
        exitEditMode();
    }
    comp->setShiftTraceEnabled(next);
    refreshHud();
}

void AnimShiftTrace::toggleEditMode()
{
    if (m_editMode) {
        exitEditMode();
        return;
    }

    ensureOnionSkinOn();
    auto *comp = KisOnionSkinCompositor::instance();
    comp->setShiftTraceEnabled(true);
    comp->setShiftTraceFlipMode(KisOnionSkinCompositor::ShiftTraceFlipMode::None);

    m_editMode = true;
    m_dragging = false;
    qApp->installEventFilter(this);
    refreshHud();
}

void AnimShiftTrace::exitEditMode()
{
    if (!m_editMode) return;
    m_editMode = false;
    m_dragging = false;
    qApp->removeEventFilter(this);
    refreshHud();
}

void AnimShiftTrace::resetAll()
{
    KisOnionSkinCompositor::instance()->resetShiftTrace();
    refreshHud();
}

void AnimShiftTrace::resetActiveGhost()
{
    KisOnionSkinCompositor::instance()->setShiftTraceGhostTransform(m_activeGhost, QTransform());
    refreshHud();
}

void AnimShiftTrace::toggleFlipPrev()
{
    auto *comp = KisOnionSkinCompositor::instance();
    if (comp->shiftTraceFlipMode() == KisOnionSkinCompositor::ShiftTraceFlipMode::PrevGhost) {
        comp->setShiftTraceFlipMode(KisOnionSkinCompositor::ShiftTraceFlipMode::None);
    } else {
        ensureOnionSkinOn();
        comp->setShiftTraceEnabled(true);
        comp->setShiftTraceFlipMode(KisOnionSkinCompositor::ShiftTraceFlipMode::PrevGhost);
    }
    refreshHud();
}

void AnimShiftTrace::toggleFlipNext()
{
    auto *comp = KisOnionSkinCompositor::instance();
    if (comp->shiftTraceFlipMode() == KisOnionSkinCompositor::ShiftTraceFlipMode::NextGhost) {
        comp->setShiftTraceFlipMode(KisOnionSkinCompositor::ShiftTraceFlipMode::None);
    } else {
        ensureOnionSkinOn();
        comp->setShiftTraceEnabled(true);
        comp->setShiftTraceFlipMode(KisOnionSkinCompositor::ShiftTraceFlipMode::NextGhost);
    }
    refreshHud();
}

bool AnimShiftTrace::eventFilter(QObject *obj, QEvent *ev)
{
    if (!m_editMode) return false;

    KisCanvas2 *canvas = activeCanvas();
    if (!canvas || !canvas->canvasWidget()) return false;
    QWidget *cw = canvas->canvasWidget();

    if (ev->type() == QEvent::KeyPress) {
        auto *ke = static_cast<QKeyEvent *>(ev);
        if (ke->key() == Qt::Key_Escape || ke->key() == Qt::Key_Return || ke->key() == Qt::Key_Enter) {
            exitEditMode();
            return true;
        }
        if (ke->key() == Qt::Key_Tab) {
            m_activeGhost = 1 - m_activeGhost;
            refreshHud();
            return true;
        }
        if (ke->key() == Qt::Key_1) {
            m_activeGhost = 0;
            refreshHud();
            return true;
        }
        if (ke->key() == Qt::Key_2) {
            m_activeGhost = 1;
            refreshHud();
            return true;
        }
        if (ke->key() == Qt::Key_R) {
            if (ke->modifiers() & Qt::ShiftModifier) {
                resetAll();
            } else {
                resetActiveGhost();
            }
            return true;
        }
        return false;
    }

    // Only intercept mouse events targeting the canvas widget
    if (obj != cw) return false;

    if (ev->type() == QEvent::MouseButtonPress) {
        auto *me = static_cast<QMouseEvent *>(ev);
        if (me->button() == Qt::RightButton) {
            m_activeGhost = 1 - m_activeGhost;
            refreshHud();
            return true;
        }
        if (me->button() == Qt::LeftButton) {
            m_dragging = true;
            m_dragStartWidget = me->position();
            m_dragStartImage = canvas->coordinatesConverter()->widgetToImage(me->position());
            m_dragPivotImage = activeGhostPivotImage();
            m_dragBaseTransform = KisOnionSkinCompositor::instance()->shiftTraceGhostTransform(m_activeGhost);
            return true;
        }
    } else if (ev->type() == QEvent::MouseMove && m_dragging) {
        auto *me = static_cast<QMouseEvent *>(ev);
        const QPointF curImage = canvas->coordinatesConverter()->widgetToImage(me->position());
        QTransform next = m_dragBaseTransform;

        if (me->modifiers() & Qt::ControlModifier) {
            // Rotate around ghost pivot
            const QPointF v0 = m_dragStartImage - m_dragPivotImage;
            const QPointF v1 = curImage - m_dragPivotImage;
            const qreal a0 = qAtan2(v0.y(), v0.x());
            const qreal a1 = qAtan2(v1.y(), v1.x());
            const qreal deg = qRadiansToDegrees(a1 - a0);
            QTransform rot;
            rot.translate(m_dragPivotImage.x(), m_dragPivotImage.y());
            rot.rotate(deg);
            rot.translate(-m_dragPivotImage.x(), -m_dragPivotImage.y());
            next = m_dragBaseTransform * rot;
        } else if (me->modifiers() & Qt::ShiftModifier) {
            // Uniform scale around ghost pivot based on horizontal widget delta
            const qreal dx = me->position().x() - m_dragStartWidget.x();
            const qreal scale = qBound(0.1, qExp(dx / 200.0), 5.0);
            QTransform sc;
            sc.translate(m_dragPivotImage.x(), m_dragPivotImage.y());
            sc.scale(scale, scale);
            sc.translate(-m_dragPivotImage.x(), -m_dragPivotImage.y());
            next = m_dragBaseTransform * sc;
        } else {
            // Translate in image space
            const QPointF delta = curImage - m_dragStartImage;
            QTransform tr;
            tr.translate(delta.x(), delta.y());
            next = m_dragBaseTransform * tr;
        }

        KisOnionSkinCompositor::instance()->setShiftTraceGhostTransform(m_activeGhost, next);
        return true;
    } else if (ev->type() == QEvent::MouseButtonRelease && m_dragging) {
        auto *me = static_cast<QMouseEvent *>(ev);
        if (me->button() == Qt::LeftButton) {
            m_dragging = false;
            refreshHud();
            return true;
        }
    }

    return false;
}
