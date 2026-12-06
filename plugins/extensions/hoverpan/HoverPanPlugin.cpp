/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "HoverPanPlugin.h"

#include <QApplication>
#include <QCursor>
#include <QFont>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QKeySequence>
#include <QPainter>
#include <QPainterPath>
#include <QScreen>
#include <QWidget>
#include <QLineEdit>
#include <QTextEdit>
#include <QPlainTextEdit>
#include <QAbstractSpinBox>
#include <algorithm>
#include <cmath>

#include <kpluginfactory.h>

#include <KoCanvasController.h>
#include <KoColorSpace.h>
#include <KoCompositeOp.h>
#include <KoCompositeOpRegistry.h>
#include <KoZoomMode.h>
#include <KisView.h>
#include <KisViewManager.h>
#include <kis_action.h>
#include <kis_action_manager.h>
#include <kis_canvas2.h>
#include <kis_canvas_controller.h>
#include <kis_coordinates_converter.h>
#include <kis_node.h>
#include <kis_node_manager.h>

namespace {

struct BlendModeEntry {
    const char *id;
    const char *label;
};

constexpr BlendModeEntry kBlendModes[] = {
    { "normal",         "Normal" },
    { "multiply",       "Multiply" },
    { "linear_burn",    "Linear Burn" },
    { "burn",           "Color Burn" },
    { "darken",         "Darken" },
    { "screen",         "Screen" },
    { "dodge",          "Color Dodge" },
    { "linear_dodge",   "Linear Dodge" },
    { "lighten",        "Lighten" },
    { "overlay",        "Overlay" },
    { "soft_light_svg", "Soft Light" },
    { "hard_light",     "Hard Light" },
    { "hue",            "Hue" },
    { "saturation",     "Saturation" },
    { "color",          "Color" },
    { "luminize",       "Luminosity" },
};

constexpr int kBlendModeCount = int(sizeof(kBlendModes) / sizeof(kBlendModes[0]));
constexpr int kVDeadzonePx = 14;
constexpr int kVOpacitySpanPx = 250; // full 0-100% over 250px vertical move
constexpr int kVBlendStepPx = 36;    // pixels per blend mode step
constexpr int kVDoubleTapMs = 350;

int blendIndexForId(const QString &id)
{
    for (int i = 0; i < kBlendModeCount; ++i) {
        if (id == QLatin1String(kBlendModes[i].id)) {
            return i;
        }
    }
    return 0;
}

} // namespace

// ---------------------------------------------------------------------------
// LayerGestureHud — lightweight floating pill near cursor
// ---------------------------------------------------------------------------

class LayerGestureHud : public QWidget
{
public:
    LayerGestureHud()
        : QWidget(nullptr,
                  Qt::ToolTip | Qt::FramelessWindowHint
                      | Qt::WindowTransparentForInput | Qt::WindowDoesNotAcceptFocus)
    {
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_ShowWithoutActivating);
        setAttribute(Qt::WA_TransparentForMouseEvents);

        m_hideTimer.setSingleShot(true);
        connect(&m_hideTimer, &QTimer::timeout, this, &QWidget::hide);
    }

    void showOpacity(int pct, const QPoint &globalPos)
    {
        m_hideTimer.stop();
        m_mode = Mode::Opacity;
        m_opacityPct = std::clamp(pct, 0, 100);
        m_primary = QStringLiteral("Opacity  %1%").arg(m_opacityPct);
        m_prev.clear();
        m_next.clear();
        positionAndShow(globalPos);
    }

    void showBlendMode(int idx, const QPoint &globalPos)
    {
        m_hideTimer.stop();
        m_mode = Mode::BlendMode;
        const int prevIdx = (idx - 1 + kBlendModeCount) % kBlendModeCount;
        const int nextIdx = (idx + 1) % kBlendModeCount;
        m_prev = QString::fromLatin1(kBlendModes[prevIdx].label);
        m_primary = QString::fromLatin1(kBlendModes[idx].label);
        m_next = QString::fromLatin1(kBlendModes[nextIdx].label);
        positionAndShow(globalPos);
    }

    void showToast(const QString &text, const QPoint &globalPos, int ms = 750)
    {
        m_mode = Mode::Toast;
        m_primary = text;
        m_prev.clear();
        m_next.clear();
        positionAndShow(globalPos);
        m_hideTimer.start(ms);
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);

        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        QPainterPath path;
        path.addRoundedRect(r, 7.0, 7.0);
        p.fillPath(path, QColor(24, 24, 28, 228));
        p.setPen(QPen(QColor(255, 255, 255, 48), 1.0));
        p.drawPath(path);

        QFont f = font();
        f.setPointSizeF(9.5);

        if (m_mode == Mode::Opacity) {
            f.setBold(true);
            p.setFont(f);
            p.setPen(QColor(242, 242, 246));
            p.drawText(QRect(10, 5, width() - 20, 18), Qt::AlignCenter, m_primary);

            const int barX = 10;
            const int barY = height() - 10;
            const int barW = width() - 20;
            const int barH = 4;
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(255, 255, 255, 36));
            p.drawRoundedRect(QRectF(barX, barY, barW, barH), 2.0, 2.0);
            const qreal fillW = barW * (m_opacityPct / 100.0);
            if (fillW > 0.5) {
                p.setBrush(QColor(232, 152, 62));
                p.drawRoundedRect(QRectF(barX, barY, fillW, barH), 2.0, 2.0);
            }
        } else if (m_mode == Mode::BlendMode) {
            QFont fDim = f;
            fDim.setPointSizeF(8.5);
            fDim.setBold(false);
            QFont fMain = f;
            fMain.setPointSizeF(9.5);
            fMain.setBold(true);

            const QFontMetrics fmDim(fDim);
            const QFontMetrics fmMain(fMain);
            const QString leftStr = QStringLiteral("‹ ") + m_prev + QStringLiteral("   ");
            const QString rightStr = QStringLiteral("   ") + m_next + QStringLiteral(" ›");

            const int wLeft = fmDim.horizontalAdvance(leftStr);
            const int wMain = fmMain.horizontalAdvance(m_primary);
            const int wRight = fmDim.horizontalAdvance(rightStr);
            const int totalW = wLeft + wMain + wRight;
            int x = (width() - totalW) / 2;

            p.setFont(fDim);
            p.setPen(QColor(150, 152, 162));
            p.drawText(QRect(x, 0, wLeft, height()), Qt::AlignVCenter | Qt::AlignLeft, leftStr);
            x += wLeft;

            p.setFont(fMain);
            p.setPen(QColor(248, 200, 108));
            p.drawText(QRect(x, 0, wMain, height()), Qt::AlignVCenter | Qt::AlignLeft, m_primary);
            x += wMain;

            p.setFont(fDim);
            p.setPen(QColor(150, 152, 162));
            p.drawText(QRect(x, 0, wRight, height()), Qt::AlignVCenter | Qt::AlignLeft, rightStr);
        } else {
            f.setBold(true);
            p.setFont(f);
            p.setPen(QColor(242, 242, 246));
            p.drawText(rect(), Qt::AlignCenter, m_primary);
        }
    }

private:
    enum class Mode { Opacity, BlendMode, Toast };

    void positionAndShow(const QPoint &globalPos)
    {
        QFont f = font();
        f.setPointSizeF(9.5);
        f.setBold(true);
        const QFontMetrics fmMain(f);

        int w = 130;
        int h = 34;
        if (m_mode == Mode::Opacity) {
            w = std::max(128, fmMain.horizontalAdvance(m_primary) + 28);
            h = 36;
        } else if (m_mode == Mode::BlendMode) {
            QFont fDim = f;
            fDim.setPointSizeF(8.5);
            fDim.setBold(false);
            const QFontMetrics fmDim(fDim);
            const int total = fmDim.horizontalAdvance(QStringLiteral("‹ ") + m_prev + QStringLiteral("   "))
                              + fmMain.horizontalAdvance(m_primary)
                              + fmDim.horizontalAdvance(QStringLiteral("   ") + m_next + QStringLiteral(" ›"));
            w = total + 24;
            h = 30;
        } else {
            w = fmMain.horizontalAdvance(m_primary) + 26;
            h = 30;
        }

        resize(w, h);
        QPoint pos(globalPos.x() + 18, globalPos.y() - h - 12);
        if (QScreen *scr = QGuiApplication::screenAt(globalPos)) {
            const QRect g = scr->availableGeometry();
            pos.setX(std::clamp(pos.x(), g.left() + 4, g.right() - w - 4));
            pos.setY(std::clamp(pos.y(), g.top() + 4, g.bottom() - h - 4));
        }
        move(pos);
        if (!isVisible()) {
            show();
        }
        update();
    }

    Mode m_mode = Mode::Toast;
    int m_opacityPct = 100;
    QString m_primary;
    QString m_prev;
    QString m_next;
    QTimer m_hideTimer;
};

// ---------------------------------------------------------------------------
// HoverPanPlugin
// ---------------------------------------------------------------------------

K_PLUGIN_FACTORY_WITH_JSON(HoverPanPluginFactory, "kritahoverpan.json", registerPlugin<HoverPanPlugin>();)

HoverPanPlugin::HoverPanPlugin(QObject *parent, const QVariantList &)
    : KisActionPlugin(parent)
{
    m_action = createAction(QStringLiteral("hover_pan"));
    if (m_action) {
        m_action->setAutoRepeat(false);
        connect(m_action, &KisAction::triggered, this, &HoverPanPlugin::startPanning);
    }

    m_panTimer.setInterval(8); // ~125 Hz smooth hover tracking
    connect(&m_panTimer, &QTimer::timeout, this, &HoverPanPlugin::slotPanTick);

    m_releaseDebounce.setSingleShot(true);
    m_releaseDebounce.setInterval(55); // absorbs X11 autorepeat release/press pairs
    connect(&m_releaseDebounce, &QTimer::timeout, this, &HoverPanPlugin::slotStopPanning);

    m_vTickTimer.setInterval(8);
    connect(&m_vTickTimer, &QTimer::timeout, this, &HoverPanPlugin::slotVTick);

    m_vReleaseDebounce.setSingleShot(true);
    m_vReleaseDebounce.setInterval(55);
    connect(&m_vReleaseDebounce, &QTimer::timeout, this, &HoverPanPlugin::slotStopVGesture);

    m_hud = new LayerGestureHud();

    qApp->installEventFilter(this);
}

HoverPanPlugin::~HoverPanPlugin()
{
    if (qApp) {
        qApp->removeEventFilter(this);
    }
    slotStopPanning();
    slotStopVGesture();
    delete m_hud;
    m_hud = nullptr;
}

bool HoverPanPlugin::matchesShortcutKey(int key) const
{
    if (!m_action || key == 0) return false;
    const QList<QKeySequence> seqs = m_action->shortcuts();
    for (const QKeySequence &seq : seqs) {
        if (seq.count() == 1 && seq[0].key() == key) {
            return true;
        }
    }
    return false;
}

bool HoverPanPlugin::cursorOverIgnoredWidget() const
{
    QWidget *w = QApplication::widgetAt(QCursor::pos());
    while (w) {
        if (w->property("gumdrops_hoverpan_ignore").toBool()) {
            return true;
        }
        w = w->parentWidget();
    }
    return false;
}

bool HoverPanPlugin::isTextInputFocused() const
{
    QWidget *focus = QApplication::focusWidget();
    if (!focus) return false;
    if (qobject_cast<QLineEdit *>(focus) || qobject_cast<QTextEdit *>(focus)
        || qobject_cast<QPlainTextEdit *>(focus)) {
        return true;
    }
    // KisSliderSpinBox (e.g. Layers docker Opacity slider) inherits QAbstractSpinBox
    // and keeps focus after dragging. Only block if the cursor is not over the canvas.
    if (qobject_cast<QAbstractSpinBox *>(focus)) {
        QWidget *cw = (viewManager() && viewManager()->canvasBase())
                          ? viewManager()->canvasBase()->canvasWidget()
                          : nullptr;
        if (!cw || !cw->underMouse()) {
            return true;
        }
    }
    return false;
}

void HoverPanPlugin::startPanning()
{
    if (m_panning) return;
    if (qApp && qApp->property("gumdrops_anim_scrubbing").toBool()) return;
    if (!viewManager() || !viewManager()->canvasBase()) return;
    if (cursorOverIgnoredWidget()) return;
    if (isTextInputFocused()) return;

    m_panning = true;
    m_zooming = false;
    const Qt::KeyboardModifiers mods = QApplication::keyboardModifiers();
    m_ctrlHeld = bool(mods & Qt::ControlModifier);
    m_shiftHeld = bool(mods & Qt::ShiftModifier);
    m_lastPos = QCursor::pos();
    m_panTimer.start();
}

void HoverPanPlugin::slotStopPanning()
{
    m_releaseDebounce.stop();
    if (!m_panning) return;
    m_panning = false;
    m_zooming = false;
    m_ctrlHeld = false;
    m_shiftHeld = false;
    m_panTimer.stop();
}

void HoverPanPlugin::slotPanTick()
{
    if (!m_panning || !viewManager() || !viewManager()->canvasBase()) {
        slotStopPanning();
        return;
    }
    KisCanvas2 *canvas = viewManager()->canvasBase();
    const QPoint cur = QCursor::pos();

    if (m_ctrlHeld) {
        if (!m_zooming) {
            if (!canvas->imageView()) return;
            m_zooming = true;
            m_zoomStartY = cur.y();
            m_zoomStartLevel = canvas->imageView()->viewConverter()->zoom();
            m_lastPos = cur;
            return;
        }
        if (canvas->imageView()) {
            const int totalDelta = m_zoomStartY - cur.y();
            const qreal newZoom = std::clamp(
                m_zoomStartLevel * std::pow(2.0, totalDelta * 0.007),
                0.01, 64.0);
            canvas->imageView()->canvasController()->setZoom(KoZoomMode::ZOOM_CONSTANT, newZoom);
        }
        m_lastPos = cur;
        return;
    }

    if (m_zooming) {
        m_zooming = false;
    }

    if (m_shiftHeld) {
        if (auto *kcc = dynamic_cast<KisCanvasController *>(canvas->canvasController())) {
            const QPoint delta = cur - m_lastPos;
            if (!delta.isNull()) {
                QWidget *cw = canvas->canvasWidget();
                qreal deltaDeg = 0.0;
                if (cw) {
                    const QPoint center = cw->mapToGlobal(cw->rect().center());
                    const QPointF v0(m_lastPos - center);
                    const QPointF v1(cur - center);
                    if (std::hypot(v0.x(), v0.y()) > 12.0 && std::hypot(v1.x(), v1.y()) > 12.0) {
                        const double a0 = std::atan2(v0.y(), v0.x());
                        const double a1 = std::atan2(v1.y(), v1.x());
                        double d = (a1 - a0) * (180.0 / 3.14159265358979323846);
                        while (d > 180.0) d -= 360.0;
                        while (d < -180.0) d += 360.0;
                        deltaDeg = d;
                    } else {
                        deltaDeg = delta.x() * 0.4;
                    }
                } else {
                    deltaDeg = delta.x() * 0.4;
                }
                if (std::abs(deltaDeg) > 0.01) {
                    kcc->rotateCanvas(deltaDeg);
                }
            }
        }
        m_lastPos = cur;
        return;
    }

    const QPoint delta = m_lastPos - cur;
    m_lastPos = cur;
    if (delta.isNull()) return;

    KoCanvasController *cc = canvas->canvasController();
    if (cc) {
        cc->pan(delta);
    }
}

// ---------------------------------------------------------------------------
// V Layer Gesture (vertical = opacity, horizontal = blend mode, V,V = reset)
// ---------------------------------------------------------------------------

void HoverPanPlugin::startVHold()
{
    if (m_vHeld) return;
    if (!viewManager() || !viewManager()->canvasBase()) return;
    if (cursorOverIgnoredWidget() || isTextInputFocused()) return;

    QWidget *cw = viewManager()->canvasBase()->canvasWidget();
    if (!cw || !cw->isVisible() || !cw->underMouse()) return;

    KisNodeSP node = viewManager()->activeNode();
    if (!node) return;

    m_vHeld = true;
    m_vAxis = VAxis::None;
    m_vChordCleared = false;
    m_vStartPos = QCursor::pos();
    m_vStartOpacityPct = int(std::round(node->opacity() * 100.0 / 255.0));
    m_vLastOpacityPct = m_vStartOpacityPct;
    m_vStartBlendIdx = blendIndexForId(node->compositeOpId());
    m_vLastBlendIdx = m_vStartBlendIdx;
    m_vTickTimer.start();
}

void HoverPanPlugin::cancelVHoldForChord()
{
    m_vReleaseDebounce.stop();
    m_vTickTimer.stop();
    m_vHeld = false;
    m_vAxis = VAxis::None;
    m_vChordCleared = false;
    m_vLastTapTimer.invalidate();
    if (m_hud) m_hud->hide();
}

void HoverPanPlugin::slotStopVGesture()
{
    m_vReleaseDebounce.stop();
    m_vTickTimer.stop();
    if (!m_vHeld) return;

    const bool didScrub = (m_vAxis != VAxis::None);
    m_vHeld = false;
    m_vAxis = VAxis::None;

    if (didScrub) {
        if (m_hud) m_hud->hide();
        m_vLastTapTimer.invalidate();
        if (!m_vChordCleared) {
            // Scrub finished before X11 auto-repeat cleared QShortcutMap's PartialMatch("V").
            // Absorb the stale chord on the very next ShortcutOverride so V,<key> never misfires.
            m_vStaleChord = true;
        }
    } else {
        // Clean tap of V with no scrub -> arm double-tap V,V window
        m_vLastTapTimer.start();
    }
    m_vChordCleared = false;
}

void HoverPanPlugin::resetActiveLayerDefaults()
{
    if (!viewManager() || !viewManager()->nodeManager()) return;
    KisNodeSP node = viewManager()->activeNode();
    if (!node) return;

    KisNodeManager *nm = viewManager()->nodeManager();
    nm->setNodeOpacity(node, 255);
    if (node->colorSpace()) {
        if (const KoCompositeOp *normalOp = node->colorSpace()->compositeOp(COMPOSITE_OVER)) {
            nm->setNodeCompositeOp(node, normalOp);
        }
    }
    if (m_hud) {
        m_hud->showToast(QStringLiteral("Layer Reset  ·  Normal 100%"), QCursor::pos());
    }
}

void HoverPanPlugin::applyOpacityPercent(int pct)
{
    pct = std::clamp(pct, 0, 100);
    if (pct == m_vLastOpacityPct) return;
    m_vLastOpacityPct = pct;

    if (!viewManager() || !viewManager()->nodeManager()) return;
    KisNodeSP node = viewManager()->activeNode();
    if (!node) return;

    const qint32 op255 = qint32(std::round(pct * 255.0 / 100.0));
    viewManager()->nodeManager()->setNodeOpacity(node, op255);
}

void HoverPanPlugin::applyBlendIndex(int idx)
{
    idx = ((idx % kBlendModeCount) + kBlendModeCount) % kBlendModeCount;
    if (idx == m_vLastBlendIdx) return;
    m_vLastBlendIdx = idx;

    if (!viewManager() || !viewManager()->nodeManager()) return;
    KisNodeSP node = viewManager()->activeNode();
    if (!node || !node->colorSpace()) return;

    if (const KoCompositeOp *op = node->colorSpace()->compositeOp(QLatin1String(kBlendModes[idx].id))) {
        viewManager()->nodeManager()->setNodeCompositeOp(node, op);
    }
}

void HoverPanPlugin::slotVTick()
{
    if (!m_vHeld || !viewManager() || !viewManager()->canvasBase()) {
        slotStopVGesture();
        return;
    }

    const QPoint cur = QCursor::pos();
    const int dx = cur.x() - m_vStartPos.x();
    const int dy = m_vStartPos.y() - cur.y(); // up is positive

    if (m_vAxis == VAxis::None) {
        if (std::abs(dx) < kVDeadzonePx && std::abs(dy) < kVDeadzonePx) {
            return;
        }
        // Lock axis based on dominant direction and re-anchor to avoid jump
        m_vAxis = (std::abs(dy) >= std::abs(dx)) ? VAxis::Opacity : VAxis::BlendMode;
        m_vStartPos = cur;
        if (m_vAxis == VAxis::Opacity) {
            if (m_hud) m_hud->showOpacity(m_vStartOpacityPct, cur);
        } else {
            if (m_hud) m_hud->showBlendMode(m_vStartBlendIdx, cur);
        }
        return;
    }

    if (m_vAxis == VAxis::Opacity) {
        const Qt::KeyboardModifiers mods = QApplication::keyboardModifiers();
        const double mult = (mods & Qt::ControlModifier) ? 0.25 : 1.0;
        int pct = m_vStartOpacityPct + int(std::round((dy * mult * 100.0) / double(kVOpacitySpanPx)));
        if (mods & Qt::ShiftModifier) {
            pct = int(std::round(pct / 5.0)) * 5;
        }
        pct = std::clamp(pct, 0, 100);
        applyOpacityPercent(pct);
        if (m_hud) m_hud->showOpacity(pct, cur);
    } else if (m_vAxis == VAxis::BlendMode) {
        const int steps = int(std::floor(double(dx) / double(kVBlendStepPx)));
        const int idx = ((m_vStartBlendIdx + steps) % kBlendModeCount + kBlendModeCount) % kBlendModeCount;
        applyBlendIndex(idx);
        if (m_hud) m_hud->showBlendMode(idx, cur);
    }
}

// ---------------------------------------------------------------------------
// Global event filter
// ---------------------------------------------------------------------------

bool HoverPanPlugin::eventFilter(QObject * /*obj*/, QEvent *event)
{
    const QEvent::Type t = event->type();
    if (t != QEvent::KeyPress && t != QEvent::KeyRelease && t != QEvent::ShortcutOverride
        && t != QEvent::WindowDeactivate && t != QEvent::FocusOut) {
        return false;
    }
    if (qApp && qApp->property("gumdrops_anim_scrubbing").toBool()) {
        return false;
    }

    if (t == QEvent::WindowDeactivate || t == QEvent::FocusOut) {
        if (m_panning) slotStopPanning();
        if (m_vHeld) cancelVHoldForChord();
        m_vStaleChord = false;
        return false;
    }

    auto *ke = static_cast<QKeyEvent *>(event);

    // If a fast V scrub ended before auto-repeat cleared QShortcutMap's PartialMatch("V"),
    // accept the next ShortcutOverride to clear that stale V prefix so V,<key> never misfires.
    if (m_vStaleChord && t == QEvent::ShortcutOverride) {
        m_vStaleChord = false;
        event->accept();
        return true;
    }

    // --- V Layer Gesture ---
    if (ke->key() == Qt::Key_V) {
        if (t == QEvent::ShortcutOverride) {
            // Absorb auto-repeat or debounce-window V while held (prevents V,V from firing while holding).
            // Do NOT absorb the initial ShortcutOverride as it bubbles up the widget tree!
            if (m_vHeld && (ke->isAutoRepeat() || m_vReleaseDebounce.isActive())) {
                m_vReleaseDebounce.stop();
                m_vChordCleared = true;
                event->accept();
                return true;
            }
            if (m_vHeld) {
                return false;
            }
            // Double-tap V,V within 350ms -> reset active layer to Normal 100%
            if (!ke->isAutoRepeat() && ke->modifiers() == Qt::NoModifier
                && m_vLastTapTimer.isValid() && m_vLastTapTimer.elapsed() <= kVDoubleTapMs
                && !isTextInputFocused() && !cursorOverIgnoredWidget()) {
                m_vLastTapTimer.invalidate();
                event->accept();
                resetActiveLayerDefaults();
                return true;
            }
            // First plain V press over canvas: arm hold watcher, let ShortcutOverride pass through
            // so all V,<key> chords work with zero delay.
            if (!ke->isAutoRepeat() && ke->modifiers() == Qt::NoModifier) {
                startVHold();
            }
            return false;
        }
        if (t == QEvent::KeyPress) {
            if (m_vHeld && (ke->isAutoRepeat() || m_vReleaseDebounce.isActive())) {
                m_vReleaseDebounce.stop();
                return true;
            }
            return false;
        }
        if (t == QEvent::KeyRelease) {
            if (m_vHeld) {
                m_vReleaseDebounce.start();
                return false;
            }
        }
    } else if (t == QEvent::ShortcutOverride || t == QEvent::KeyPress) {
        // Any non-modifier key pressed while V is held (before scrubbing) means user is completing V,<key>
        const bool isModKey = (ke->key() == Qt::Key_Shift || ke->key() == Qt::Key_Control
                               || ke->key() == Qt::Key_Alt || ke->key() == Qt::Key_Meta);
        if (!isModKey) {
            m_vLastTapTimer.invalidate();
            if (m_vHeld) {
                if (m_vAxis == VAxis::None) {
                    cancelVHoldForChord();
                } else {
                    // Actively scrubbing: swallow stray keys
                    if (t == QEvent::ShortcutOverride) event->accept();
                    return true;
                }
            }
        }
    }

    // --- HoverPan (D) ---
    // Track Ctrl (hover-zoom) and Shift (hover-rotate) while panning.
    // Always return false so KisInputManager never misses modifier KeyRelease events.
    if (m_panning && (ke->key() == Qt::Key_Control || ke->key() == Qt::Key_Shift)) {
        const bool pressed = (t == QEvent::KeyPress || t == QEvent::ShortcutOverride);
        if (ke->key() == Qt::Key_Control) {
            m_ctrlHeld = pressed;
        } else {
            m_shiftHeld = pressed;
        }
        return false;
    }

    if (t == QEvent::ShortcutOverride || t == QEvent::KeyPress) {
        if (m_releaseDebounce.isActive() && matchesShortcutKey(ke->key())) {
            m_releaseDebounce.stop();
            if (t == QEvent::ShortcutOverride) event->accept();
            return true;
        }
        if (t == QEvent::KeyPress && !ke->isAutoRepeat() && !m_panning && matchesShortcutKey(ke->key())) {
            startPanning();
            return m_panning;
        }
        if (m_panning && matchesShortcutKey(ke->key())) {
            if (t == QEvent::ShortcutOverride) event->accept();
            return true;
        }
    } else if (t == QEvent::KeyRelease) {
        if (m_panning && matchesShortcutKey(ke->key())) {
            m_releaseDebounce.start();
            // Do NOT consume KeyRelease: KisInputManager saw the initial ShortcutOverride
            // for this key and must receive KeyRelease so KisShortcutMatcher::m_d->keys
            // does not stay stuck with Key_D (which blocks subsequent wheel shortcuts).
            return false;
        }
    }

    return false;
}

#include "HoverPanPlugin.moc"
