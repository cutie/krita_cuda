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
#include <QSinglePointEvent>
#include <QWidget>
#include <QLineEdit>
#include <QTextEdit>
#include <QPlainTextEdit>
#include <QAbstractSpinBox>
#include <algorithm>
#include <cmath>

#include <kpluginfactory.h>
#include <kactioncollection.h>

#include <KoCanvasController.h>
#include <KoColorSpace.h>
#include <KoCompositeOp.h>
#include <KoCompositeOpRegistry.h>
#include <KoToolBase.h>
#include <KoToolManager.h>
#include <KoZoomMode.h>
#include <KisOptionCollectionWidget.h>
#include <KisView.h>
#include <KisViewManager.h>
#include <kis_action.h>
#include <kis_action_manager.h>
#include <kis_canvas2.h>
#include <kis_canvas_controller.h>
#include <kis_coordinates_converter.h>
#include <kis_node.h>
#include <kis_node_manager.h>
#include <kis_slider_spin_box.h>
#include <widgets/kis_selection_options.h>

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
constexpr int kVDeadzonePx = 28;
constexpr int kVMinHoldMs = 140;     // ignore quick V,<key> chord taps even while cursor moves
constexpr int kVOpacitySpanPx = 250; // full 0-100% over 250px vertical move
constexpr int kVBlendStepPx = 36;    // pixels per blend mode step
constexpr int kVDoubleTapMs = 350;

constexpr int kGDeadzonePx = 20;
constexpr int kGMinHoldMs = 100;
constexpr int kGThresholdSpanPx = 250; // 1..100 over 250px vertical move
constexpr int kGGrowStepPx = 18;       // 1px grow/shrink per 18px horizontal move
constexpr int kGGrowMin = -40;
constexpr int kGGrowMax = 40;
constexpr int kGDoubleTapMs = 350;

constexpr int kFCloseGapMax = 32;
constexpr int kFCloseGapStepPx = 14; // 1px close gap per 14px horizontal move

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
        m_mode = Mode::Bar;
        m_barFrac = std::clamp(pct, 0, 100) / 100.0;
        m_barBipolar = false;
        m_primary = QStringLiteral("Opacity  %1%").arg(std::clamp(pct, 0, 100));
        m_prev.clear();
        m_next.clear();
        positionAndShow(globalPos);
    }

    void showThreshold(int val, const QPoint &globalPos)
    {
        m_hideTimer.stop();
        m_mode = Mode::Bar;
        m_barFrac = (std::clamp(val, 1, 100) - 1) / 99.0;
        m_barBipolar = false;
        m_primary = QStringLiteral("Threshold  %1").arg(std::clamp(val, 1, 100));
        m_prev.clear();
        m_next.clear();
        positionAndShow(globalPos);
    }

    void showGrowShrink(int px, const QPoint &globalPos)
    {
        m_hideTimer.stop();
        m_mode = Mode::Bar;
        px = std::clamp(px, kGGrowMin, kGGrowMax);
        m_barFrac = double(px) / double(kGGrowMax); // -1.0 .. +1.0
        m_barBipolar = true;
        const QString sign = (px > 0) ? QStringLiteral("+") : QString();
        m_primary = QStringLiteral("Grow / Shrink  %1%2 px").arg(sign).arg(px);
        m_prev.clear();
        m_next.clear();
        positionAndShow(globalPos);
    }

    void showCloseGap(int px, const QPoint &globalPos)
    {
        m_hideTimer.stop();
        m_mode = Mode::Bar;
        px = std::clamp(px, 0, kFCloseGapMax);
        m_barFrac = double(px) / double(kFCloseGapMax);
        m_barBipolar = false;
        m_primary = QStringLiteral("Close Gap  %1 px").arg(px);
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

        if (m_mode == Mode::Bar) {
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
            if (m_barBipolar) {
                const qreal midX = barX + barW * 0.5;
                const qreal fillW = (barW * 0.5) * std::abs(m_barFrac);
                if (fillW > 0.5) {
                    p.setBrush(m_barFrac >= 0.0 ? QColor(110, 195, 120) : QColor(225, 110, 100));
                    const qreal fx = (m_barFrac >= 0.0) ? midX : (midX - fillW);
                    p.drawRoundedRect(QRectF(fx, barY, fillW, barH), 2.0, 2.0);
                }
                p.setBrush(QColor(255, 255, 255, 120));
                p.drawRect(QRectF(midX - 0.5, barY - 1.0, 1.0, barH + 2.0));
            } else {
                const qreal fillW = barW * std::clamp(m_barFrac, 0.0, 1.0);
                if (fillW > 0.5) {
                    p.setBrush(QColor(232, 152, 62));
                    p.drawRoundedRect(QRectF(barX, barY, fillW, barH), 2.0, 2.0);
                }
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
    enum class Mode { Bar, BlendMode, Toast };

    void positionAndShow(const QPoint &globalPos)
    {
        QFont f = font();
        f.setPointSizeF(9.5);
        f.setBold(true);
        const QFontMetrics fmMain(f);

        int w = 130;
        int h = 34;
        if (m_mode == Mode::Bar) {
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
    double m_barFrac = 1.0;
    bool m_barBipolar = false;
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

    m_panTimer.setInterval(16); // fallback watchdog only when cursor leaves Krita window
    connect(&m_panTimer, &QTimer::timeout, this, &HoverPanPlugin::slotPanTick);

    m_releaseDebounce.setSingleShot(true);
    m_releaseDebounce.setInterval(55); // absorbs X11 autorepeat release/press pairs
    connect(&m_releaseDebounce, &QTimer::timeout, this, &HoverPanPlugin::slotStopPanning);

    m_vTickTimer.setInterval(8);
    connect(&m_vTickTimer, &QTimer::timeout, this, &HoverPanPlugin::slotVTick);

    m_vReleaseDebounce.setSingleShot(true);
    m_vReleaseDebounce.setInterval(55);
    connect(&m_vReleaseDebounce, &QTimer::timeout, this, &HoverPanPlugin::slotStopVGesture);

    m_gTickTimer.setInterval(8);
    connect(&m_gTickTimer, &QTimer::timeout, this, &HoverPanPlugin::slotGTick);

    m_gReleaseDebounce.setSingleShot(true);
    m_gReleaseDebounce.setInterval(55);
    connect(&m_gReleaseDebounce, &QTimer::timeout, this, &HoverPanPlugin::slotStopGGesture);

    m_fTickTimer.setInterval(8);
    connect(&m_fTickTimer, &QTimer::timeout, this, &HoverPanPlugin::slotFTick);

    m_fReleaseDebounce.setSingleShot(true);
    m_fReleaseDebounce.setInterval(55);
    connect(&m_fReleaseDebounce, &QTimer::timeout, this, &HoverPanPlugin::slotStopFGesture);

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
    slotStopGGesture();
    slotStopFGesture();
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

bool HoverPanPlugin::isSecondKeyOfVChord(int key, Qt::KeyboardModifiers mods) const
{
    if (!viewManager() || !viewManager()->actionCollection()) return false;
    const Qt::KeyboardModifiers cleanMods =
        mods & (Qt::ShiftModifier | Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier);
    const QKeyCombination wantSecond(cleanMods, Qt::Key(key));
    const QList<QAction *> actions = viewManager()->actionCollection()->actions();
    for (QAction *act : actions) {
        if (!act || !act->isEnabled()) continue;
        for (const QKeySequence &seq : act->shortcuts()) {
            if (seq.count() >= 2 && seq[0].key() == Qt::Key_V && seq[1] == wantSecond) {
                return true;
            }
        }
    }
    return false;
}

bool HoverPanPlugin::recoverSwallowedKey(QWidget *focusWidget, int key, Qt::KeyboardModifiers mods)
{
    if (m_recoveringKey || !viewManager() || !viewManager()->actionCollection()) return false;
    QWidget *mainWin = viewManager()->mainWindowAsQWidget();
    if (!mainWin || !mainWin->isActiveWindow()) return false;
    if (QApplication::activePopupWidget() || QApplication::activeModalWidget()) return false;
    if (isTextInputFocused()) return false;

    QWidget *target = focusWidget ? focusWidget : QApplication::focusWidget();
    if (!target || (target != mainWin && !mainWin->isAncestorOf(target))) {
        return false;
    }

    const Qt::KeyboardModifiers cleanMods =
        mods & (Qt::ShiftModifier | Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier);

    m_recoveringKey = true;
    struct Guard {
        bool &flag;
        ~Guard() { flag = false; }
    } guard{m_recoveringKey};

    // Respect focused widgets that explicitly override this key (e.g. Brush Browser Back navigation)
    QKeyEvent overrideEv(QEvent::ShortcutOverride, key, cleanMods);
    overrideEv.ignore();
    QApplication::sendEvent(target, &overrideEv);
    if (overrideEv.isAccepted()) {
        QKeyEvent pressEv(QEvent::KeyPress, key, cleanMods);
        QApplication::sendEvent(target, &pressEv);
        return true;
    }

    const QKeySequence want(QKeyCombination(cleanMods, Qt::Key(key)));
    const QList<QAction *> actions = viewManager()->actionCollection()->actions();
    for (QAction *act : actions) {
        if (!act || !act->isEnabled()) continue;
        for (const QKeySequence &seq : act->shortcuts()) {
            if (seq.count() == 1 && seq.matches(want) == QKeySequence::ExactMatch) {
                act->trigger();
                return true;
            }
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

void HoverPanPlugin::resetPanAnchor(const QPointF &globalPos)
{
    m_panStartPos = globalPos;
    if (viewManager() && viewManager()->canvasBase() && viewManager()->canvasBase()->canvasController()) {
        m_panStartCenter = viewManager()->canvasBase()->canvasController()->preferredCenter();
    }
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
    m_sawMoveSinceTick = false;
    const Qt::KeyboardModifiers mods = QApplication::keyboardModifiers();
    m_ctrlHeld = bool(mods & Qt::ControlModifier);
    m_shiftHeld = bool(mods & Qt::ShiftModifier);
    const QPointF cur(QCursor::pos());
    m_lastPosF = cur;
    resetPanAnchor(cur);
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
    m_sawMoveSinceTick = false;
    m_panTimer.stop();
}

void HoverPanPlugin::handlePanMove(const QPointF &cur)
{
    if (!m_panning || !viewManager() || !viewManager()->canvasBase()) {
        slotStopPanning();
        return;
    }
    KisCanvas2 *canvas = viewManager()->canvasBase();

    if (m_ctrlHeld) {
        if (!m_zooming) {
            if (!canvas->imageView()) return;
            m_zooming = true;
            m_zoomStartY = cur.y();
            m_zoomStartLevel = canvas->imageView()->viewConverter()->zoom();
            m_lastPosF = cur;
            return;
        }
        if (std::abs(cur.y() - m_lastPosF.y()) > 0.01 && canvas->imageView()) {
            const qreal totalDelta = m_zoomStartY - cur.y();
            const qreal newZoom = std::clamp(
                m_zoomStartLevel * std::pow(2.0, totalDelta * 0.007),
                0.01, 64.0);
            canvas->imageView()->canvasController()->setZoom(KoZoomMode::ZOOM_CONSTANT, newZoom);
        }
        m_lastPosF = cur;
        return;
    }

    if (m_zooming) {
        m_zooming = false;
        resetPanAnchor(cur);
    }

    if (m_shiftHeld) {
        if (auto *kcc = dynamic_cast<KisCanvasController *>(canvas->canvasController())) {
            const QPointF delta = cur - m_lastPosF;
            if (delta.manhattanLength() > 0.01) {
                QWidget *cw = canvas->canvasWidget();
                qreal deltaDeg = 0.0;
                if (cw) {
                    const QPointF center(cw->mapToGlobal(cw->rect().center()));
                    const QPointF v0 = m_lastPosF - center;
                    const QPointF v1 = cur - center;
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
        m_lastPosF = cur;
        resetPanAnchor(cur);
        return;
    }

    if ((cur - m_lastPosF).manhattanLength() < 0.01) {
        return;
    }
    m_lastPosF = cur;

    KoCanvasController *cc = canvas->canvasController();
    if (cc) {
        // Single atomic floating-point pan matching KisPanAction (avoids double scrollbar signals)
        cc->setPreferredCenter(m_panStartCenter + (m_panStartPos - cur));
    }
}

void HoverPanPlugin::slotPanTick()
{
    if (!m_panning || !viewManager() || !viewManager()->canvasBase()) {
        slotStopPanning();
        return;
    }
    // Event-driven MouseMove/TabletMove already handles hovering inside Krita with 0 X11 round-trips;
    // only query X11 cursor position if no move event arrived (e.g. cursor left Krita's window).
    if (m_sawMoveSinceTick) {
        m_sawMoveSinceTick = false;
        return;
    }
    const QPointF cur(QCursor::pos());
    if ((cur - m_lastPosF).manhattanLength() >= 0.5) {
        handlePanMove(cur);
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
    m_vHoldTimer.start();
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
        if (m_vHoldTimer.elapsed() < kVMinHoldMs) {
            return;
        }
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
        const int rawPct = m_vStartOpacityPct + int(std::round((dy * mult * 100.0) / double(kVOpacitySpanPx)));
        int pct = rawPct;
        if (rawPct <= 0) {
            pct = 0;
            m_vStartOpacityPct = 0;
            m_vStartPos.setY(cur.y());
        } else if (rawPct >= 100) {
            pct = 100;
            m_vStartOpacityPct = 100;
            m_vStartPos.setY(cur.y());
        }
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
// G Contiguous Selection Gesture (vertical = threshold, horizontal = grow/shrink)
// ---------------------------------------------------------------------------

namespace {

KisSelectionOptions *findContiguousSelectionOptions(KisCanvas2 *canvas)
{
    if (!canvas) return nullptr;
    if (KoToolManager::instance()->activeToolId() != QLatin1String("KisToolSelectContiguous")) {
        return nullptr;
    }
    KoToolBase *tool = KoToolManager::instance()->toolById(canvas, QStringLiteral("KisToolSelectContiguous"));
    if (!tool) return nullptr;
    const auto widgets = tool->optionWidgets();
    for (const QPointer<QWidget> &w : widgets) {
        if (auto *opts = qobject_cast<KisSelectionOptions *>(w.data())) {
            return opts;
        }
    }
    return nullptr;
}

KisSliderSpinBox *findThresholdSlider(KisSelectionOptions *opts)
{
    if (!opts) return nullptr;
    auto *section = qobject_cast<KisOptionCollectionWidgetWithHeader *>(
        opts->widget(QStringLiteral("sectionSelectionExtent")));
    if (!section) return nullptr;
    return qobject_cast<KisSliderSpinBox *>(section->widget(QStringLiteral("sliderThreshold")));
}

} // namespace

void HoverPanPlugin::startGHold()
{
    if (m_gHeld) return;
    if (!viewManager() || !viewManager()->canvasBase()) return;
    if (cursorOverIgnoredWidget() || isTextInputFocused()) return;

    QWidget *cw = viewManager()->canvasBase()->canvasWidget();
    if (!cw || !cw->isVisible() || !cw->underMouse()) return;

    m_gHeld = true;
    m_gInitialized = false;
    m_gAxis = GAxis::None;
    m_gStartPos = QCursor::pos();
    m_gHoldTimer.start();
    m_gTickTimer.start();
}

void HoverPanPlugin::slotStopGGesture()
{
    m_gReleaseDebounce.stop();
    m_gTickTimer.stop();
    if (!m_gHeld) return;

    const bool didScrub = (m_gAxis != GAxis::None);
    const bool wasContiguous = m_gInitialized
        || (viewManager() && viewManager()->canvasBase()
            && findContiguousSelectionOptions(viewManager()->canvasBase()) != nullptr);
    m_gHeld = false;
    m_gInitialized = false;
    m_gAxis = GAxis::None;
    if (didScrub) {
        if (m_hud) m_hud->hide();
        m_gLastTapTimer.invalidate();
    } else if (wasContiguous) {
        m_gLastTapTimer.start();
    }
}

void HoverPanPlugin::resetContiguousDefaults()
{
    if (!viewManager() || !viewManager()->canvasBase()) return;
    KisSelectionOptions *opts = findContiguousSelectionOptions(viewManager()->canvasBase());
    if (!opts) return;
    if (KisSliderSpinBox *slider = findThresholdSlider(opts)) {
        slider->setValue(1);
    }
    opts->setGrowSelection(0);
    if (m_hud) {
        m_hud->showToast(QStringLiteral("Magic Wand Reset  ·  Threshold 1 · Grow 0 px"), QCursor::pos());
    }
}

void HoverPanPlugin::applyContiguousThreshold(int val)
{
    val = std::clamp(val, 1, 100);
    if (val == m_gLastThreshold) return;
    m_gLastThreshold = val;

    if (!viewManager() || !viewManager()->canvasBase()) return;
    KisSelectionOptions *opts = findContiguousSelectionOptions(viewManager()->canvasBase());
    if (KisSliderSpinBox *slider = findThresholdSlider(opts)) {
        slider->setValue(val);
    }
}

void HoverPanPlugin::applyContiguousGrow(int val)
{
    val = std::clamp(val, kGGrowMin, kGGrowMax);
    if (val == m_gLastGrow) return;
    m_gLastGrow = val;

    if (!viewManager() || !viewManager()->canvasBase()) return;
    if (KisSelectionOptions *opts = findContiguousSelectionOptions(viewManager()->canvasBase())) {
        opts->setGrowSelection(val);
    }
}

void HoverPanPlugin::slotGTick()
{
    if (!m_gHeld || !viewManager() || !viewManager()->canvasBase()) {
        slotStopGGesture();
        return;
    }

    if (!m_gInitialized) {
        // Wait briefly after G press for Krita to finish switching to KisToolSelectContiguous.
        // If G was the 2nd key of a chord (e.g. V,G or Q,G), activeToolId won't be Contiguous.
        KisSelectionOptions *opts = findContiguousSelectionOptions(viewManager()->canvasBase());
        if (!opts) {
            if (m_gHoldTimer.elapsed() > 80) {
                slotStopGGesture();
            }
            return;
        }
        KisSliderSpinBox *slider = findThresholdSlider(opts);
        m_gStartThreshold = slider ? slider->value() : 8;
        m_gLastThreshold = m_gStartThreshold;
        m_gStartGrow = opts->growSelection();
        m_gLastGrow = m_gStartGrow;
        m_gInitialized = true;
    }

    const QPoint cur = QCursor::pos();
    const int dx = cur.x() - m_gStartPos.x();
    const int dy = m_gStartPos.y() - cur.y(); // up is positive

    if (m_gAxis == GAxis::None) {
        if (m_gHoldTimer.elapsed() < kGMinHoldMs) {
            return;
        }
        if (std::abs(dx) < kGDeadzonePx && std::abs(dy) < kGDeadzonePx) {
            return;
        }
        m_gAxis = (std::abs(dy) >= std::abs(dx)) ? GAxis::Threshold : GAxis::GrowShrink;
        m_gStartPos = cur;
        if (m_gAxis == GAxis::Threshold) {
            if (m_hud) m_hud->showThreshold(m_gStartThreshold, cur);
        } else {
            if (m_hud) m_hud->showGrowShrink(m_gStartGrow, cur);
        }
        return;
    }

    if (m_gAxis == GAxis::Threshold) {
        const Qt::KeyboardModifiers mods = QApplication::keyboardModifiers();
        const double mult = (mods & Qt::ControlModifier) ? 0.25 : 1.0;
        const int rawVal = m_gStartThreshold + int(std::round((dy * mult * 99.0) / double(kGThresholdSpanPx)));
        int val = rawVal;
        if (rawVal <= 1) {
            val = 1;
            m_gStartThreshold = 1;
            m_gStartPos.setY(cur.y());
        } else if (rawVal >= 100) {
            val = 100;
            m_gStartThreshold = 100;
            m_gStartPos.setY(cur.y());
        }
        if (mods & Qt::ShiftModifier) {
            val = std::max(1, int(std::round(val / 5.0)) * 5);
        }
        val = std::clamp(val, 1, 100);
        applyContiguousThreshold(val);
        if (m_hud) m_hud->showThreshold(val, cur);
    } else if (m_gAxis == GAxis::GrowShrink) {
        const Qt::KeyboardModifiers mods = QApplication::keyboardModifiers();
        const int deltaPx = int(std::round(double(dx) / double(kGGrowStepPx)));
        const int rawVal = m_gStartGrow + deltaPx;
        int val = rawVal;
        if (rawVal <= kGGrowMin) {
            val = kGGrowMin;
            m_gStartGrow = kGGrowMin;
            m_gStartPos.setX(cur.x());
        } else if (rawVal >= kGGrowMax) {
            val = kGGrowMax;
            m_gStartGrow = kGGrowMax;
            m_gStartPos.setX(cur.x());
        }
        if (mods & Qt::ShiftModifier) {
            val = int(std::round(val / 5.0)) * 5;
        }
        val = std::clamp(val, kGGrowMin, kGGrowMax);
        applyContiguousGrow(val);
        if (m_hud) m_hud->showGrowShrink(val, cur);
    }
}

// ---------------------------------------------------------------------------
// F Fill Tool Gesture (vertical = threshold, horizontal = close gap, F,F = reset)
// ---------------------------------------------------------------------------

namespace {

KisOptionCollectionWidgetWithHeader *findFillExtentSection(KisCanvas2 *canvas)
{
    if (!canvas) return nullptr;
    if (KoToolManager::instance()->activeToolId() != QLatin1String("KritaFill/KisToolFill")) {
        return nullptr;
    }
    KoToolBase *tool = KoToolManager::instance()->toolById(canvas, QStringLiteral("KritaFill/KisToolFill"));
    if (!tool) return nullptr;
    const auto widgets = tool->optionWidgets();
    for (const QPointer<QWidget> &w : widgets) {
        if (auto *col = qobject_cast<KisOptionCollectionWidget *>(w.data())) {
            if (auto *sec = qobject_cast<KisOptionCollectionWidgetWithHeader *>(
                    col->widget(QStringLiteral("sectionRegionExtent")))) {
                return sec;
            }
        }
    }
    return nullptr;
}

KisSliderSpinBox *findFillThresholdSlider(KisOptionCollectionWidgetWithHeader *sec)
{
    return sec ? qobject_cast<KisSliderSpinBox *>(sec->widget(QStringLiteral("sliderThreshold"))) : nullptr;
}

KisSliderSpinBox *findFillCloseGapSlider(KisOptionCollectionWidgetWithHeader *sec)
{
    return sec ? qobject_cast<KisSliderSpinBox *>(sec->widget(QStringLiteral("sliderCloseGap"))) : nullptr;
}

} // namespace

void HoverPanPlugin::startFHold()
{
    if (m_fHeld) return;
    if (!viewManager() || !viewManager()->canvasBase()) return;
    if (cursorOverIgnoredWidget() || isTextInputFocused()) return;

    QWidget *cw = viewManager()->canvasBase()->canvasWidget();
    if (!cw || !cw->isVisible() || !cw->underMouse()) return;

    m_fHeld = true;
    m_fInitialized = false;
    m_fAxis = FAxis::None;
    m_fStartPos = QCursor::pos();
    m_fHoldTimer.start();
    m_fTickTimer.start();
}

void HoverPanPlugin::slotStopFGesture()
{
    m_fReleaseDebounce.stop();
    m_fTickTimer.stop();
    if (!m_fHeld) return;

    const bool didScrub = (m_fAxis != FAxis::None);
    const bool wasFill = m_fInitialized
        || (viewManager() && viewManager()->canvasBase()
            && findFillExtentSection(viewManager()->canvasBase()) != nullptr);
    m_fHeld = false;
    m_fInitialized = false;
    m_fAxis = FAxis::None;
    if (didScrub) {
        if (m_hud) m_hud->hide();
        m_fLastTapTimer.invalidate();
    } else if (wasFill) {
        m_fLastTapTimer.start();
    }
}

void HoverPanPlugin::resetFillDefaults()
{
    if (!viewManager() || !viewManager()->canvasBase()) return;
    auto *sec = findFillExtentSection(viewManager()->canvasBase());
    if (!sec) return;
    if (KisSliderSpinBox *s = findFillThresholdSlider(sec)) {
        s->setValue(1);
    }
    if (KisSliderSpinBox *s = findFillCloseGapSlider(sec)) {
        s->setValue(0);
    }
    if (m_hud) {
        m_hud->showToast(QStringLiteral("Fill Reset  ·  Threshold 1 · Close Gap 0 px"), QCursor::pos());
    }
}

void HoverPanPlugin::applyFillThreshold(int val)
{
    val = std::clamp(val, 1, 100);
    if (val == m_fLastThreshold) return;
    m_fLastThreshold = val;

    if (!viewManager() || !viewManager()->canvasBase()) return;
    if (KisSliderSpinBox *s = findFillThresholdSlider(findFillExtentSection(viewManager()->canvasBase()))) {
        s->setValue(val);
    }
}

void HoverPanPlugin::applyFillCloseGap(int val)
{
    val = std::clamp(val, 0, kFCloseGapMax);
    if (val == m_fLastCloseGap) return;
    m_fLastCloseGap = val;

    if (!viewManager() || !viewManager()->canvasBase()) return;
    if (KisSliderSpinBox *s = findFillCloseGapSlider(findFillExtentSection(viewManager()->canvasBase()))) {
        s->setValue(val);
    }
}

void HoverPanPlugin::slotFTick()
{
    if (!m_fHeld || !viewManager() || !viewManager()->canvasBase()) {
        slotStopFGesture();
        return;
    }

    if (!m_fInitialized) {
        auto *sec = findFillExtentSection(viewManager()->canvasBase());
        if (!sec) {
            if (m_fHoldTimer.elapsed() > 80) {
                slotStopFGesture();
            }
            return;
        }
        KisSliderSpinBox *st = findFillThresholdSlider(sec);
        KisSliderSpinBox *sg = findFillCloseGapSlider(sec);
        m_fStartThreshold = st ? st->value() : 8;
        m_fLastThreshold = m_fStartThreshold;
        m_fStartCloseGap = sg ? sg->value() : 0;
        m_fLastCloseGap = m_fStartCloseGap;
        m_fInitialized = true;
    }

    const QPoint cur = QCursor::pos();
    const int dx = cur.x() - m_fStartPos.x();
    const int dy = m_fStartPos.y() - cur.y(); // up is positive

    if (m_fAxis == FAxis::None) {
        if (m_fHoldTimer.elapsed() < kGMinHoldMs) {
            return;
        }
        if (std::abs(dx) < kGDeadzonePx && std::abs(dy) < kGDeadzonePx) {
            return;
        }
        m_fAxis = (std::abs(dy) >= std::abs(dx)) ? FAxis::Threshold : FAxis::CloseGap;
        m_fStartPos = cur;
        if (m_fAxis == FAxis::Threshold) {
            if (m_hud) m_hud->showThreshold(m_fStartThreshold, cur);
        } else {
            if (m_hud) m_hud->showCloseGap(m_fStartCloseGap, cur);
        }
        return;
    }

    if (m_fAxis == FAxis::Threshold) {
        const Qt::KeyboardModifiers mods = QApplication::keyboardModifiers();
        const double mult = (mods & Qt::ControlModifier) ? 0.25 : 1.0;
        const int rawVal = m_fStartThreshold + int(std::round((dy * mult * 99.0) / double(kGThresholdSpanPx)));
        int val = rawVal;
        if (rawVal <= 1) {
            val = 1;
            m_fStartThreshold = 1;
            m_fStartPos.setY(cur.y());
        } else if (rawVal >= 100) {
            val = 100;
            m_fStartThreshold = 100;
            m_fStartPos.setY(cur.y());
        }
        if (mods & Qt::ShiftModifier) {
            val = std::max(1, int(std::round(val / 5.0)) * 5);
        }
        val = std::clamp(val, 1, 100);
        applyFillThreshold(val);
        if (m_hud) m_hud->showThreshold(val, cur);
    } else if (m_fAxis == FAxis::CloseGap) {
        const Qt::KeyboardModifiers mods = QApplication::keyboardModifiers();
        const int deltaPx = int(std::round(double(dx) / double(kFCloseGapStepPx)));
        const int rawVal = m_fStartCloseGap + deltaPx;
        int val = rawVal;
        if (rawVal <= 0) {
            val = 0;
            m_fStartCloseGap = 0;
            m_fStartPos.setX(cur.x());
        } else if (rawVal >= kFCloseGapMax) {
            val = kFCloseGapMax;
            m_fStartCloseGap = kFCloseGapMax;
            m_fStartPos.setX(cur.x());
        }
        if (mods & Qt::ShiftModifier) {
            val = int(std::round(val / 4.0)) * 4;
        }
        val = std::clamp(val, 0, kFCloseGapMax);
        applyFillCloseGap(val);
        if (m_hud) m_hud->showCloseGap(val, cur);
    }
}

// ---------------------------------------------------------------------------
// Global event filter
// ---------------------------------------------------------------------------

bool HoverPanPlugin::eventFilter(QObject *obj, QEvent *event)
{
    if (m_recoveringKey) {
        return false;
    }

    const QEvent::Type t = event->type();
    if (m_panning && (t == QEvent::MouseMove || t == QEvent::TabletMove)) {
        auto *spe = static_cast<QSinglePointEvent *>(event);
        m_sawMoveSinceTick = true;
        handlePanMove(spe->globalPosition());
        return false;
    }
    if (t == QEvent::Shortcut) {
        // Any completed shortcut (e.g. V,Q / V,W / V,S where Qt fires Shortcut directly
        // without sending ShortcutOverride for the 2nd key) cancels pending V/G/F tap state
        // and clears QShortcutMap's PartialMatch state.
        m_vLastTapTimer.invalidate();
        m_gLastTapTimer.invalidate();
        m_fLastTapTimer.invalidate();
        m_maybePartialChord = false;
        m_vStaleChord = false;
        if (m_vHeld && m_vAxis == VAxis::None) {
            cancelVHoldForChord();
        }
        return false;
    }
    if (t != QEvent::KeyPress && t != QEvent::KeyRelease && t != QEvent::ShortcutOverride
        && t != QEvent::WindowDeactivate && t != QEvent::WindowActivate && t != QEvent::FocusOut) {
        return false;
    }
    if (qApp && qApp->property("gumdrops_anim_scrubbing").toBool()) {
        return false;
    }

    if (t == QEvent::WindowDeactivate || t == QEvent::WindowActivate || t == QEvent::FocusOut) {
        if (t != QEvent::WindowActivate) {
            if (m_panning) slotStopPanning();
            if (m_vHeld) cancelVHoldForChord();
            if (m_gHeld) slotStopGGesture();
            if (m_fHeld) slotStopFGesture();
        }
        m_vStaleChord = false;
        if (t == QEvent::WindowDeactivate || t == QEvent::WindowActivate) {
            m_maybePartialChord = false;
            m_seenBackPress = false;
        }
        return false;
    }

    auto *ke = static_cast<QKeyEvent *>(event);
    const bool isModKey = (ke->key() == Qt::Key_Shift || ke->key() == Qt::Key_Control
                           || ke->key() == Qt::Key_Alt || ke->key() == Qt::Key_Meta);

    // Track partial-chord swallowing of XF86Back (Qt::Key_Back -> mirror_canvas).
    // When Qt's QShortcutMap is in PartialMatch (e.g. mid-chord during rapid V,Q
    // layer-visibility toggling, or after a stray V/Q prefix), pressing XF86Back
    // fails the 2-key chord inside QShortcutMap and Qt drops KeyPress/ShortcutOverride
    // completely — only an orphaned spontaneous KeyRelease ever reaches the widget.
    if (ke->key() == Qt::Key_Back) {
        if (t == QEvent::ShortcutOverride || t == QEvent::KeyPress) {
            m_seenBackPress = true;
            m_maybePartialChord = false;
            m_vStaleChord = false;
        } else if (t == QEvent::KeyRelease && !ke->isAutoRepeat()
                   && obj && obj->isWidgetType() && event->spontaneous()) {
            const bool wasSwallowed = (!m_seenBackPress && m_maybePartialChord);
            m_seenBackPress = false;
            m_maybePartialChord = false;
            m_vStaleChord = false;
            if (wasSwallowed) {
                if (m_vHeld) {
                    cancelVHoldForChord();
                }
                recoverSwallowedKey(qobject_cast<QWidget *>(obj), ke->key(), ke->modifiers());
            }
        }
    } else if (t == QEvent::ShortcutOverride && !isModKey) {
        m_maybePartialChord = true;
    }

    // If a fast V scrub ended before auto-repeat cleared QShortcutMap's PartialMatch("V"),
    // only absorb the next ShortcutOverride if it would actually misfire a V,<key> chord —
    // never swallow unrelated single-key shortcuts like XF86Back (mirror_canvas).
    if (m_vStaleChord && t == QEvent::ShortcutOverride) {
        m_vStaleChord = false;
        if (isSecondKeyOfVChord(ke->key(), ke->modifiers())) {
            event->accept();
            return true;
        }
    }

    // --- V Layer Gesture ---
    if (ke->key() == Qt::Key_V) {
        if (t == QEvent::ShortcutOverride) {
            m_gLastTapTimer.invalidate();
            m_fLastTapTimer.invalidate();
            // Absorb auto-repeat V while held (prevents V,V from firing while holding).
            // During release-debounce, only absorb if auto-repeat or actively scrubbing so
            // fast manual V,Q re-taps are never eaten.
            if (m_vHeld && (ke->isAutoRepeat() || (m_vReleaseDebounce.isActive() && m_vAxis != VAxis::None))) {
                m_vReleaseDebounce.stop();
                m_vChordCleared = true;
                event->accept();
                return true;
            }
            if (m_vHeld && m_vReleaseDebounce.isActive()) {
                slotStopVGesture();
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
            if (m_vHeld && (ke->isAutoRepeat() || (m_vReleaseDebounce.isActive() && m_vAxis != VAxis::None))) {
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
    } else if (t == QEvent::ShortcutOverride || t == QEvent::KeyPress || t == QEvent::KeyRelease) {
        // Any non-modifier key pressed/released while V is held (before scrubbing) means user completed V,<key>
        if (!isModKey) {
            m_vLastTapTimer.invalidate();
            if (ke->key() != Qt::Key_G) {
                m_gLastTapTimer.invalidate();
            }
            if (ke->key() != Qt::Key_F) {
                m_fLastTapTimer.invalidate();
            }
            if (m_vHeld) {
                if (m_vReleaseDebounce.isActive()) {
                    // V was already physically released; end gesture cleanly and never eat this key.
                    slotStopVGesture();
                    if (!isSecondKeyOfVChord(ke->key(), ke->modifiers())) {
                        m_vStaleChord = false;
                    }
                } else if (m_vAxis == VAxis::None || ke->key() == Qt::Key_Back) {
                    cancelVHoldForChord();
                } else if (t != QEvent::KeyRelease) {
                    // Actively scrubbing: swallow stray key presses
                    if (t == QEvent::ShortcutOverride) event->accept();
                    return true;
                }
            }
        }
    }

    // --- G Contiguous Selection Gesture ---
    if (ke->key() == Qt::Key_G && !m_vHeld) {
        if (t == QEvent::ShortcutOverride) {
            if (m_gHeld && (ke->isAutoRepeat() || m_gReleaseDebounce.isActive())) {
                m_gReleaseDebounce.stop();
                event->accept();
                return true;
            }
            if (m_gHeld) {
                return false;
            }
            // Double-tap G,G within 350ms -> reset Contiguous Selection to Threshold 1, Grow 0
            if (!ke->isAutoRepeat() && ke->modifiers() == Qt::NoModifier
                && m_gLastTapTimer.isValid() && m_gLastTapTimer.elapsed() <= kGDoubleTapMs
                && !isTextInputFocused() && !cursorOverIgnoredWidget()) {
                m_gLastTapTimer.invalidate();
                event->accept();
                resetContiguousDefaults();
                return true;
            }
            if (!ke->isAutoRepeat() && ke->modifiers() == Qt::NoModifier) {
                startGHold();
            }
            return false;
        }
        if (t == QEvent::KeyPress) {
            if (m_gHeld && (ke->isAutoRepeat() || m_gReleaseDebounce.isActive())) {
                m_gReleaseDebounce.stop();
                return true;
            }
            return false;
        }
        if (t == QEvent::KeyRelease) {
            if (m_gHeld) {
                m_gReleaseDebounce.start();
                return false;
            }
        }
    }

    // --- F Fill Tool Gesture ---
    if (ke->key() == Qt::Key_F && !m_vHeld) {
        if (t == QEvent::ShortcutOverride) {
            if (m_fHeld && (ke->isAutoRepeat() || m_fReleaseDebounce.isActive())) {
                m_fReleaseDebounce.stop();
                event->accept();
                return true;
            }
            if (m_fHeld) {
                return false;
            }
            // Double-tap F,F within 350ms -> reset Fill Tool to Threshold 1, Close Gap 0
            if (!ke->isAutoRepeat() && ke->modifiers() == Qt::NoModifier
                && m_fLastTapTimer.isValid() && m_fLastTapTimer.elapsed() <= kGDoubleTapMs
                && !isTextInputFocused() && !cursorOverIgnoredWidget()) {
                m_fLastTapTimer.invalidate();
                event->accept();
                resetFillDefaults();
                return true;
            }
            if (!ke->isAutoRepeat() && ke->modifiers() == Qt::NoModifier) {
                startFHold();
            }
            return false;
        }
        if (t == QEvent::KeyPress) {
            if (m_fHeld && (ke->isAutoRepeat() || m_fReleaseDebounce.isActive())) {
                m_fReleaseDebounce.stop();
                return true;
            }
            return false;
        }
        if (t == QEvent::KeyRelease) {
            if (m_fHeld) {
                m_fReleaseDebounce.start();
                return false;
            }
        }
    }

    // --- HoverPan (D) ---
    // Pressing Ctrl/Shift while panning hands X11 auto-repeat over to the modifier key,
    // so cancel any pending D release-debounce from the previous D auto-repeat cycle.
    // Track modifier state from non-autorepeat events so we never need X11 round-trips.
    // Always return false so KisInputManager never misses modifier events.
    if (m_panning && (ke->key() == Qt::Key_Control || ke->key() == Qt::Key_Shift)) {
        if (t == QEvent::KeyPress || t == QEvent::ShortcutOverride) {
            m_releaseDebounce.stop();
            if (!ke->isAutoRepeat()) {
                if (ke->key() == Qt::Key_Control) m_ctrlHeld = true;
                if (ke->key() == Qt::Key_Shift) m_shiftHeld = true;
            }
        } else if (t == QEvent::KeyRelease && !ke->isAutoRepeat()) {
            if (ke->key() == Qt::Key_Control) m_ctrlHeld = false;
            if (ke->key() == Qt::Key_Shift) m_shiftHeld = false;
            resetPanAnchor(m_lastPosF);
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
