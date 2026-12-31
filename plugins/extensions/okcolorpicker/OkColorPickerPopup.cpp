/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "OkColorPickerPopup.h"
#include "OkColorSliders.h"
#include "OkColorWheel.h"
#include "OkShopStroke.h"

#include <QApplication>
#include <QContextMenuEvent>
#include <QCursor>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPixmap>
#include <QScreen>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <algorithm>
#include <cmath>

#include <KoColor.h>
#include <KoColorSpaceRegistry.h>
#include <KisViewManager.h>
#include <KisLevelCast.h>
#include <KisSpriteLayer.h>
#include <kis_action.h>
#include <kis_action_manager.h>
#include <kis_canvas2.h>
#include <kis_canvas_resource_provider.h>
#include <kis_command_utils.h>
#include <kis_coordinates_converter.h>
#include <kis_image.h>
#include <kis_processing_applicator.h>
#include <kis_selection.h>
#include <klocalizedstring.h>
#include <kundo2command.h>

// ---------------------------------------------------------------------------
// OkCanvasColorOverlay
// ---------------------------------------------------------------------------

OkCanvasColorOverlay::OkCanvasColorOverlay(QWidget *parent)
    : QWidget(parent)
{
    setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint
                   | Qt::WindowTransparentForInput);
    setAttribute(Qt::WA_TranslucentBackground, true);
    setAttribute(Qt::WA_TransparentForMouseEvents, true);
    setAttribute(Qt::WA_ShowWithoutActivating, true);
    setFixedSize(96, 96);
    hide();
}

void OkCanvasColorOverlay::setColor(const QColor &c)
{
    m_color = c;
    if (isVisible()) update();
}

void OkCanvasColorOverlay::toggleOverlay(KisViewManager *vm)
{
    if (isVisible()) {
        hide();
        return;
    }
    QPoint target = QCursor::pos() + QPoint(24, -48);
    if (vm && vm->canvasBase() && vm->canvasBase()->canvasWidget()) {
        QWidget *cw = vm->canvasBase()->canvasWidget();
        target = cw->mapToGlobal(QPoint(cw->width() / 2 - width() / 2, cw->height() / 2 - height() / 2));
    }
    move(target);
    show();
    raise();
}

void OkCanvasColorOverlay::paintEvent(QPaintEvent * /*event*/)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setPen(QPen(QColor(0, 0, 0, 200), 2.0));
    p.setBrush(m_color);
    p.drawRoundedRect(rect().adjusted(2, 2, -2, -2), 10, 10);
}

// ---------------------------------------------------------------------------
// OkColorValueOverlay (native C++ Ctrl-eyedropper readout)
// ---------------------------------------------------------------------------

OkColorValueOverlay::OkColorValueOverlay(KisViewManager *vm, QObject *parent)
    : QObject(parent)
    , m_vm(vm)
{
    m_tooltip = new OkValuesTooltip();
    m_pollTimer.setInterval(40);
    connect(&m_pollTimer, &QTimer::timeout, this, &OkColorValueOverlay::slotTick);
    if (qApp) {
        qApp->installEventFilter(this);
    }
}

OkColorValueOverlay::~OkColorValueOverlay()
{
    if (qApp) {
        qApp->removeEventFilter(this);
    }
    m_pollTimer.stop();
    delete m_tooltip;
    m_tooltip = nullptr;
}

bool OkColorValueOverlay::eventFilter(QObject * /*obj*/, QEvent *ev)
{
    const QEvent::Type t = ev->type();
    if (t != QEvent::KeyPress && t != QEvent::KeyRelease
        && t != QEvent::WindowDeactivate) {
        return false;
    }

    if (t == QEvent::WindowDeactivate) {
        m_ctrlHeld = false;
        m_suppressed = false;
        m_pollTimer.stop();
        m_tooltip->hide();
        return false;
    }

    if (t == QEvent::KeyPress) {
        auto *ke = static_cast<QKeyEvent *>(ev);
        if (ke->key() == Qt::Key_Control) {
            if (!m_ctrlHeld) {
                m_ctrlHeld = true;
                m_suppressed = false;
                if (OkColor::readSetting(QStringLiteral("color_value_overlay"), QStringLiteral("0")) == QLatin1String("1")) {
                    m_cachedSpace = static_cast<OkColorSpace>(
                        std::clamp(OkColor::readSetting(QStringLiteral("color_space"), QStringLiteral("1")).toInt(), 0, 4));
                    updateAtCursor();
                    m_pollTimer.start();
                }
            }
        } else if (m_ctrlHeld) {
            // Ctrl+<key> shortcut chord — suppress overlay until Ctrl released
            m_suppressed = true;
            m_pollTimer.stop();
            m_tooltip->hide();
        }
        return false;
    }

    if (t == QEvent::KeyRelease) {
        auto *ke = static_cast<QKeyEvent *>(ev);
        if (ke->key() == Qt::Key_Control) {
            m_ctrlHeld = false;
            m_suppressed = false;
            m_pollTimer.stop();
            m_tooltip->hide();
        }
        return false;
    }

    return false;
}

void OkColorValueOverlay::slotTick()
{
    if (!m_ctrlHeld || m_suppressed
        || !(QApplication::queryKeyboardModifiers() & Qt::ControlModifier)) {
        m_ctrlHeld = false;
        m_pollTimer.stop();
        m_tooltip->hide();
        return;
    }
    updateAtCursor();
}

void OkColorValueOverlay::updateAtCursor()
{
    if (!m_vm || !m_vm->canvasBase() || !m_vm->canvasBase()->canvasWidget()) {
        m_tooltip->hide();
        return;
    }
    QWidget *cw = m_vm->canvasBase()->canvasWidget();
    const QPoint gp = QCursor::pos();
    if (!cw->isVisible() || !cw->rect().contains(cw->mapFromGlobal(gp))) {
        m_tooltip->hide();
        return;
    }

    QScreen *scr = QGuiApplication::screenAt(gp);
    if (!scr) scr = QGuiApplication::primaryScreen();
    if (!scr) return;

    const QRect sg = scr->geometry();
    const QPixmap pm = scr->grabWindow(0, gp.x() - sg.x(), gp.y() - sg.y(), 1, 1);
    if (pm.isNull()) return;

    const QColor c = pm.toImage().pixelColor(0, 0);
    m_tooltip->showValues(formatColor(c), gp);
}

QStringList OkColorValueOverlay::formatColor(const QColor &c) const
{
    const double r = c.redF();
    const double g = c.greenF();
    const double b = c.blueF();
    const OkColorSpace space = m_cachedSpace;

    if (space == OkColorSpace::OkLab) {
        const OkTriple lab = OkColor::linearToOklab(OkColor::srgbToLinear(r),
                                                    OkColor::srgbToLinear(g),
                                                    OkColor::srgbToLinear(b));
        const double a = (lab.v2 / 0.4) * 128.0;
        const double bb = (lab.v3 / 0.4) * 128.0;
        const double ch = (std::hypot(lab.v2, lab.v3) / 0.4) * 100.0;
        return {
            QStringLiteral("L %1").arg(int(std::round(lab.v1 * 100.0))),
            QStringLiteral("C %1").arg(int(std::round(ch))),
            QStringLiteral("a %1").arg(a, 0, 'f', 1),
            QStringLiteral("b %1").arg(bb, 0, 'f', 1)
        };
    }

    const OkTriple primary = OkColor::srgbToSpace(space, r, g, b);
    if (space == OkColorSpace::OkHSV) {
        const OkTriple hsl = OkColor::srgbToOkhsl(r, g, b);
        return {
            QStringLiteral("H %1").arg(int(std::round(primary.v1))),
            QStringLiteral("S %1").arg(int(std::round(primary.v2))),
            QStringLiteral("V %1").arg(int(std::round(primary.v3))),
            QStringLiteral("L %1").arg(int(std::round(hsl.v3)))
        };
    }
    const OkTriple hsv = OkColor::srgbToOkhsv(r, g, b);
    return {
        QStringLiteral("H %1").arg(int(std::round(primary.v1))),
        QStringLiteral("S %1").arg(int(std::round(primary.v2))),
        QStringLiteral("L %1").arg(int(std::round(primary.v3))),
        QStringLiteral("V %1").arg(int(std::round(hsv.v3)))
    };
}

// ---------------------------------------------------------------------------
// OkColorPickerPopup
// ---------------------------------------------------------------------------

OkColorPickerPopup::OkColorPickerPopup(KisViewManager *vm, QWidget *parent)
    : QWidget(parent)
    , m_vm(vm)
{
    setWindowFlags(Qt::Popup | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint);
    setAttribute(Qt::WA_TranslucentBackground, true);
    setFocusPolicy(Qt::StrongFocus);

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(6, 6, 6, 6);
    layout->setSpacing(6);

    m_wheel = new OkColorWheel(this);
    m_sliders = new OkColorSliders(this);
    layout->addWidget(m_wheel, 0, Qt::AlignHCenter);
    layout->addWidget(m_sliders);

    m_tooltip = new OkValuesTooltip();
    m_canvasOverlay = new OkCanvasColorOverlay();

    m_toast = new QLabel(this);
    m_toast->setStyleSheet(QStringLiteral(
        "background-color: rgba(20, 20, 30, 220); color: white;"
        "border-radius: 6px; padding: 4px 10px; font-weight: bold;"));
    m_toast->hide();

    m_toastTimer.setSingleShot(true);
    m_toastTimer.setInterval(900);
    connect(&m_toastTimer, &QTimer::timeout, m_toast, &QLabel::hide);

    connect(KisLinkedPaletteManager::instance(), &KisLinkedPaletteManager::sigRequestEditStyle,
            this, [this](KisImage *img, const QString &palId, int sid) {
                if (m_vm && m_vm->image() && m_vm->image().data() == img) {
                    shopPaletteStyle(palId, sid);
                }
            });

    m_applyTimer.setSingleShot(true);
    m_applyTimer.setInterval(16);
    connect(&m_applyTimer, &QTimer::timeout, this, &OkColorPickerPopup::flushApply);

    m_tooltipTimer.setInterval(40);
    connect(&m_tooltipTimer, &QTimer::timeout, this, [this]() {
        if (m_dragging && m_showValuesOnDrag) {
            m_tooltip->showValues(currentReadoutLines(), QCursor::pos());
        } else {
            m_tooltipTimer.stop();
        }
    });

    connect(m_wheel, &OkColorWheel::colorChanged, this, &OkColorPickerPopup::onWheelChanged);
    connect(m_wheel, &OkColorWheel::valueDragging, this, &OkColorPickerPopup::onValueDragging);
    connect(m_wheel, &OkColorWheel::dragEnded, this, &OkColorPickerPopup::onDragEnded);

    connect(m_sliders, &OkColorSliders::colorChanged, this, &OkColorPickerPopup::onSlidersChanged);
    connect(m_sliders, &OkColorSliders::alternateValueChanged, this, &OkColorPickerPopup::onAlternateValueChanged);
    connect(m_sliders, &OkColorSliders::valueDragging, this, &OkColorPickerPopup::onValueDragging);
    connect(m_sliders, &OkColorSliders::dragEnded, this, &OkColorPickerPopup::onDragEnded);

    loadSettings();
}

OkColorPickerPopup::~OkColorPickerPopup()
{
    if (m_shopSession) {
        m_shopSession->finish();
        m_shopSession.reset();
    }
    delete m_tooltip;
    delete m_canvasOverlay;
}

void OkColorPickerPopup::loadSettings()
{
    m_space = static_cast<OkColorSpace>(
        std::clamp(OkColor::readSetting(QStringLiteral("color_space"), QStringLiteral("1")).toInt(), 0, 4));
    m_style = static_cast<OkPickerStyle>(
        std::clamp(OkColor::readSetting(QStringLiteral("picker_style"), QStringLiteral("0")).toInt(), 0, 1));
    m_ringMode = static_cast<OkRingMode>(
        std::clamp(OkColor::readSetting(QStringLiteral("ring_mode"), QStringLiteral("0")).toInt(), 0, 1));

    const int ringW = std::clamp(OkColor::readSetting(QStringLiteral("ring_width"), QStringLiteral("12")).toInt(), 5, 30);
    const int wheelScale = std::clamp(OkColor::readSetting(QStringLiteral("wheel_scale"), QStringLiteral("100")).toInt(), 50, 400);
    const int wheelSz = std::clamp(int(std::round(220.0 * wheelScale / 100.0)), 110, 880);
    m_fillDebounceMs = std::clamp(OkColor::readSetting(QStringLiteral("fill_debounce"), QStringLiteral("180")).toInt(), 50, 1000);
    m_showValuesOnDrag = (OkColor::readSetting(QStringLiteral("show_values_on_drag"), QStringLiteral("0")) == QLatin1String("1"));

    m_wheel->setFixedSize(wheelSz, wheelSz);
    m_wheel->setColorSpace(m_space);
    m_wheel->setPickerStyle(m_style);
    m_wheel->setRingMode(m_ringMode);
    m_wheel->setRingWidthPercent(ringW);
    m_sliders->setColorSpace(m_space);
    m_sliders->setFixedWidth(wheelSz);
    adjustSize();
}

QRect OkColorPickerPopup::docRectToGlobal(const QRect &docRect) const
{
    if (docRect.isEmpty() || !m_vm || !m_vm->canvasBase()) {
        return QRect();
    }
    QWidget *cw = m_vm->canvasBase()->canvasWidget();
    const KisCoordinatesConverter *conv = m_vm->canvasBase()->coordinatesConverter();
    if (!cw || !conv) {
        return QRect();
    }

    const QPointF corners[4] = {
        QPointF(docRect.left(), docRect.top()),
        QPointF(docRect.right() + 1, docRect.top()),
        QPointF(docRect.right() + 1, docRect.bottom() + 1),
        QPointF(docRect.left(), docRect.bottom() + 1),
    };

    int minX = 0, minY = 0, maxX = 0, maxY = 0;
    for (int i = 0; i < 4; ++i) {
        const QPointF wp = conv->imageToWidget(corners[i]);
        const QPoint gp = cw->mapToGlobal(QPoint(int(std::floor(wp.x())), int(std::floor(wp.y()))));
        if (i == 0) {
            minX = maxX = gp.x();
            minY = maxY = gp.y();
        } else {
            minX = std::min(minX, gp.x());
            minY = std::min(minY, gp.y());
            maxX = std::max(maxX, gp.x());
            maxY = std::max(maxY, gp.y());
        }
    }
    return QRect(minX, minY, maxX - minX + 1, maxY - minY + 1);
}

void OkColorPickerPopup::showAtCursor(const QRect &avoidScreenRect, int gap)
{
    if (isVisible()) {
        close();
        return;
    }

    loadSettings();
    loadKritaColor();

    // Cache spawn shortcuts so pressing the same key closes the popup
    m_spawnShortcuts.clear();
    if (m_vm && m_vm->actionManager()) {
        if (KisAction *act = m_vm->actionManager()->actionByName(QStringLiteral("ok_color_picker"))) {
            for (const QKeySequence &sc : act->shortcuts()) {
                if (!sc.isEmpty()) m_spawnShortcuts.append(sc);
            }
        }
    }

    const QPoint cur = QCursor::pos();
    int x = cur.x() - width() / 2;
    int y = cur.y() - m_wheel->height() / 2 - 6;

    QScreen *scr = QGuiApplication::screenAt(cur);
    if (!scr) scr = QGuiApplication::primaryScreen();
    if (scr) {
        const QRect g = scr->availableGeometry();
        x = std::clamp(x, g.left(), std::max(g.left(), g.right() - width()));
        y = std::clamp(y, g.top(), std::max(g.top(), g.bottom() - height()));

        if (!avoidScreenRect.isEmpty()) {
            const int margin = std::clamp(gap, 0, 400);
            const QRect avoid = avoidScreenRect.adjusted(-margin, -margin, margin, margin);
            if (QRect(x, y, width(), height()).intersects(avoid)) {
                const QPoint sides[4] = {
                    QPoint(avoid.right() + 1, y),
                    QPoint(avoid.left() - width(), y),
                    QPoint(x, avoid.bottom() + 1),
                    QPoint(x, avoid.top() - height()),
                };
                bool found = false;
                int bestDist = 0;
                QPoint bestPt(x, y);
                for (const QPoint &pt : sides) {
                    if (g.contains(QRect(pt.x(), pt.y(), width(), height()))) {
                        const int dist = std::abs(pt.x() - x) + std::abs(pt.y() - y);
                        if (!found || dist < bestDist) {
                            found = true;
                            bestDist = dist;
                            bestPt = pt;
                        }
                    }
                }
                if (found) {
                    x = bestPt.x();
                    y = bestPt.y();
                }
            }
        }
    }

    move(x, y);
    show();
    activateWindow();
    setFocus();
}

void OkColorPickerPopup::shopPaletteStyle(const QString &paletteId, int styleId, const QRect &avoidScreenRect)
{
    if (!m_vm || !m_vm->image() || paletteId.isEmpty() || styleId <= 0) return;

    if (isVisible()) {
        close();
    }
    if (m_shopSession) {
        auto prev = std::move(m_shopSession);
        prev->finish();
        m_lastShopSession = prev->canResume() ? prev : nullptr;
    }
    if (m_paletteShop.active) {
        finishPaletteShop();
    }

    KisImageSP img = m_vm->image();
    auto *mgr = KisLinkedPaletteManager::instance();
    bool ok = false;
    const KisLinkedPalette pal = mgr->paletteById(img, paletteId, &ok);
    if (!ok) return;
    const QColor origColor = pal.effectiveColor(styleId);
    if (!origColor.isValid()) return;

    m_paletteShop = PaletteShopState();
    m_paletteShop.active = true;
    m_paletteShop.image = img;
    m_paletteShop.origPalette = pal;
    m_paletteShop.livePalette = pal;
    m_paletteShop.styleId = styleId;
    m_paletteShop.origColor = origColor;
    m_paletteShop.pendingColor = origColor;
    m_paletteShop.cancelled = false;

    if (m_vm->canvasResourceProvider()) {
        m_vm->canvasResourceProvider()->setFGColor(KoColor(origColor, img->colorSpace()));
    }

    bool gapOk = false;
    const int gapVal = OkColor::readSetting(QStringLiteral("shop_gap"), QStringLiteral("64")).toInt(&gapOk);
    const int gap = gapOk ? std::clamp(gapVal, 0, 400) : 64;

    showAtCursor(avoidScreenRect, gap);

    const int idx = pal.indexOfStyle(styleId);
    const QString sName = (idx >= 0) ? pal.styles[idx].name : QString::number(styleId);
    showModeToast(QStringLiteral("#%1 %2 (live palette)").arg(styleId).arg(sName));
}

void OkColorPickerPopup::finishPaletteShop()
{
    if (!m_paletteShop.active) return;
    PaletteShopState st = m_paletteShop;
    m_paletteShop = PaletteShopState();

    auto *mgr = KisLinkedPaletteManager::instance();
    if (!st.image) return;

    if (st.cancelled || !st.pendingColor.isValid() || st.pendingColor == st.origColor) {
        mgr->applyPaletteRecolor(st.image, st.origPalette, st.styleId, KisNodeSP(), nullptr, true);
        return;
    }

    // Restore original pixels on active frame briefly so the single undo command captures clean before -> after!
    mgr->applyPaletteRecolor(st.image, st.origPalette, st.styleId, KisNodeSP(), nullptr, true);
    st.livePalette.setEffectiveColor(st.styleId, st.pendingColor);
    mgr->savePalette(st.image, st.livePalette);
    mgr->setActiveSwatch(st.livePalette.id, st.styleId);
    if (m_vm && m_vm->canvasResourceProvider()) {
        m_vm->canvasResourceProvider()->setFGColor(KoColor(st.pendingColor, st.image->colorSpace()));
    }

    KisImageSP img = st.image;
    KisLinkedPalette finalPal = st.livePalette;
    int sid = st.styleId;
    KUndo2Command *cmd = new KisCommandUtils::LambdaCommand(
        kundo2_i18n("Edit Linked Palette Style #%1", sid),
        [img, finalPal, sid]() -> KUndo2Command * {
            KUndo2Command *parent = new KUndo2Command();
            KisLinkedPaletteManager::instance()->applyPaletteRecolor(img, finalPal, sid, KisNodeSP(), parent);
            return parent;
        });
    KisProcessingApplicator::runSingleCommandStroke(img, cmd,
                                                    KisStrokeJobData::BARRIER,
                                                    KisStrokeJobData::EXCLUSIVE);
}

void OkColorPickerPopup::shopLastStroke()
{
    if (isVisible()) {
        close();
    }
    if (m_shopSession) {
        auto prev = std::move(m_shopSession);
        prev->finish();
        m_lastShopSession = prev->canResume() ? prev : nullptr;
    }
    if (m_paletteShop.active) {
        finishPaletteShop();
    }

    // If on a palette-bound Level / Sub-Xsheet (and no active selection),
    // shop the Linked Palette Style ID directly under the cursor!
    if (m_vm && m_vm->image() && !m_vm->image()->globalSelection()) {
        KisImageSP img = m_vm->image();
        KisNodeSP target;
        if (KisLevelViewController::instance()->isInLevelView(img)) {
            target = KisLevelViewController::instance()->activeLevel(img);
        }
        if (!target) {
            target = m_vm->activeNode();
            if (auto *sp = qobject_cast<KisSpriteLayer *>(target.data())) {
                if (KisNodeSP set = sp->drawingSet()) target = set;
            }
        }
        auto *mgr = KisLinkedPaletteManager::instance();
        const QString palId = target ? mgr->resolvePaletteIdForNode(img, target.data()) : QString();
        if (!palId.isEmpty()) {
            int sid = 0;
            if (m_vm->canvasBase() && m_vm->canvasBase()->canvasWidget() && m_vm->canvasBase()->coordinatesConverter()) {
                const QPoint wp = m_vm->canvasBase()->canvasWidget()->mapFromGlobal(QCursor::pos());
                const QPoint imgPos = m_vm->canvasBase()->coordinatesConverter()->widgetToImage(QPointF(wp)).toPoint();
                sid = mgr->styleIdAtPoint(img, target, imgPos);
            }
            if (sid <= 0 && mgr->activePaletteId() == palId && mgr->activeStyleId() > 0) {
                sid = mgr->activeStyleId();
            }
            if (sid <= 0) {
                bool ok = false;
                const KisLinkedPalette pal = mgr->paletteById(img, palId, &ok);
                if (ok && !pal.styles.isEmpty()) sid = pal.styles.first().id;
            }
            if (sid > 0) {
                QRect avoid;
                if (OkColor::readSetting(QStringLiteral("shop_avoid"), QStringLiteral("1")) != QLatin1String("0")) {
                    avoid = docRectToGlobal(target->exactBounds());
                }
                shopPaletteStyle(palId, sid, avoid);
                return;
            }
        }
    }

    auto session = std::make_shared<OkShopStrokeSession>(m_vm);
    if (!session->start(m_lastShopSession)) {
        return;
    }

    QRect avoid;
    if (OkColor::readSetting(QStringLiteral("shop_avoid"), QStringLiteral("1")) != QLatin1String("0")) {
        avoid = docRectToGlobal(session->targetRect());
    }
    bool ok = false;
    const int gapVal = OkColor::readSetting(QStringLiteral("shop_gap"), QStringLiteral("64")).toInt(&ok);
    const int gap = ok ? std::clamp(gapVal, 0, 400) : 64;

    m_shopSession = std::move(session);
    showAtCursor(avoid, gap);
}

void OkColorPickerPopup::toggleRingMode()
{
    m_wheel->toggleRingMode();
    m_ringMode = m_wheel->ringMode();
    OkColor::writeSetting(QStringLiteral("ring_mode"), QString::number(int(m_ringMode)));
    if (isVisible()) {
        showModeToast(m_ringMode == OkRingMode::Hue ? QStringLiteral("ring/hue") : QStringLiteral("ring/light"));
    }
}

void OkColorPickerPopup::toggleCanvasOverlay()
{
    const OkRGB rgb = OkColor::spaceToSrgb(m_space, m_v1, m_v2, m_v3);
    m_canvasOverlay->setColor(OkColor::toQColor(rgb));
    m_canvasOverlay->toggleOverlay(m_vm);
}

void OkColorPickerPopup::loadKritaColor()
{
    if (!m_vm || !m_vm->canvasResourceProvider()) return;
    const KoColor fg = m_vm->canvasResourceProvider()->fgColor();
    const QColor qc = fg.toQColor();
    const double r = qc.redF();
    const double g = qc.greenF();
    const double b = qc.blueF();

    const OkTriple t = OkColor::srgbToSpace(m_space, r, g, b);
    m_v1 = t.v1;
    m_v2 = t.v2;
    m_v3 = t.v3;
    if (m_space == OkColorSpace::OkHSV) {
        m_v4 = OkColor::srgbToOkhsl(r, g, b).v3;
    } else {
        m_v4 = OkColor::srgbToOkhsv(r, g, b).v3;
    }
    updateAllWidgets();
}

void OkColorPickerPopup::updateAllWidgets()
{
    m_updating = true;
    m_wheel->setColor(m_v1, m_v2, m_v3);
    m_sliders->setColor(m_v1, m_v2, m_v3, m_v4);
    m_updating = false;
}

void OkColorPickerPopup::onWheelChanged(double v1, double v2, double v3)
{
    if (m_updating) return;
    m_v1 = v1;
    m_v2 = v2;
    m_v3 = v3;
    const OkRGB rgb = OkColor::spaceToSrgb(m_space, m_v1, m_v2, m_v3);
    if (m_space == OkColorSpace::OkHSV) {
        m_v4 = OkColor::srgbToOkhsl(rgb.r, rgb.g, rgb.b).v3;
    } else if (m_space != OkColorSpace::OkLab) {
        m_v4 = OkColor::srgbToOkhsv(rgb.r, rgb.g, rgb.b).v3;
    }

    m_updating = true;
    m_sliders->setColor(m_v1, m_v2, m_v3, m_v4);
    m_updating = false;
    applyToKrita();
}

void OkColorPickerPopup::onSlidersChanged(double v1, double v2, double v3)
{
    if (m_updating) return;
    m_v1 = v1;
    m_v2 = v2;
    m_v3 = v3;
    const OkRGB rgb = OkColor::spaceToSrgb(m_space, m_v1, m_v2, m_v3);
    if (m_space == OkColorSpace::OkHSV) {
        m_v4 = OkColor::srgbToOkhsl(rgb.r, rgb.g, rgb.b).v3;
    } else if (m_space != OkColorSpace::OkLab) {
        m_v4 = OkColor::srgbToOkhsv(rgb.r, rgb.g, rgb.b).v3;
    }

    m_updating = true;
    m_wheel->setColor(m_v1, m_v2, m_v3);
    m_updating = false;
    applyToKrita();
}

void OkColorPickerPopup::onAlternateValueChanged(double v4)
{
    if (m_updating) return;
    m_v4 = v4;
    if (m_space == OkColorSpace::OkHSV) {
        const OkRGB rgb = OkColor::okhslToSrgb(m_v1, m_v2, v4);
        m_v3 = OkColor::srgbToOkhsv(rgb.r, rgb.g, rgb.b).v3;
    } else {
        const OkRGB rgb = OkColor::okhsvToSrgb(m_v1, m_v2, v4);
        m_v3 = OkColor::srgbToSpace(m_space, rgb.r, rgb.g, rgb.b).v3;
    }
    updateAllWidgets();
    applyToKrita();
}

QStringList OkColorPickerPopup::currentReadoutLines() const
{
    const OkRGB rgb = OkColor::spaceToSrgb(m_space, m_v1, m_v2, m_v3);
    const OkTriple hsl = OkColor::srgbToOkhsl(rgb.r, rgb.g, rgb.b);
    const OkTriple hsv = OkColor::srgbToOkhsv(rgb.r, rgb.g, rgb.b);
    return {
        QStringLiteral("H %1").arg(int(std::round(hsl.v1))),
        QStringLiteral("S %1").arg(int(std::round(hsl.v2))),
        QStringLiteral("L %1").arg(int(std::round(hsl.v3))),
        QStringLiteral("V %1").arg(int(std::round(hsv.v3)))
    };
}

void OkColorPickerPopup::onValueDragging()
{
    m_dragging = true;
    if (!m_showValuesOnDrag) return;
    if (!m_tooltipTimer.isActive()) {
        if (!m_tooltip->isVisible()) {
            m_tooltip->showValues(currentReadoutLines(), QCursor::pos());
        }
        m_tooltipTimer.start();
    }
}

void OkColorPickerPopup::onDragEnded()
{
    m_dragging = false;
    m_applyTimer.stop();
    m_applyPending = false;
    applyNow();
    m_tooltipTimer.stop();
    m_tooltip->hide();
}

void OkColorPickerPopup::applyToKrita()
{
    if (m_dragging) {
        m_applyPending = true;
        if (!m_applyTimer.isActive()) {
            m_applyTimer.start();
        }
        return;
    }
    applyNow();
}

void OkColorPickerPopup::flushApply()
{
    if (m_applyPending) {
        m_applyPending = false;
        applyNow();
        if (m_dragging) {
            m_applyTimer.start();
        }
    }
}

void OkColorPickerPopup::applyNow()
{
    if (!m_vm || !m_vm->canvasResourceProvider()) return;
    const OkRGB rgb = OkColor::spaceToSrgb(m_space, m_v1, m_v2, m_v3);
    const QColor qc = OkColor::toQColor(rgb);

    const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
    KoColor kc(qc, cs);

    if (m_paletteShop.active && m_paletteShop.image) {
        m_paletteShop.pendingColor = qc;
        m_paletteShop.livePalette.setEffectiveColor(m_paletteShop.styleId, qc);
        // Never pile up recolor ticks behind an in-flight merge (keeps UI wheel 100% responsive!).
        if (!m_paletteShop.image->isIdle(true)) {
            m_applyPending = true;
            if (!m_applyTimer.isActive()) m_applyTimer.start();
            return;
        }
        KisLinkedPaletteManager::instance()->applyPaletteRecolor(
            m_paletteShop.image, m_paletteShop.livePalette, m_paletteShop.styleId,
            KisNodeSP(), nullptr, true);
        return;
    }

    m_vm->canvasResourceProvider()->setFGColor(kc);

    if (m_canvasOverlay->isOverlayVisible()) {
        m_canvasOverlay->setColor(qc);
    }
    if (m_shopSession && m_shopSession->isReady()) {
        m_shopSession->recolor(kc);
    }
}

QVector<OkColorPickerPopup::CycleEntry> OkColorPickerPopup::parseCycleOrder() const
{
    const QString saved = OkColor::readSetting(
        QStringLiteral("cycle_order"),
        QStringLiteral("0:1:1:0,1:1:0:0,3:1:0:0,2:1:1:0,4:1:0:0"));

    QVector<CycleEntry> entries;
    for (const QString &part : saved.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
        const QStringList f = part.split(QLatin1Char(':'));
        if (f.size() >= 4 && f[1] == QLatin1String("1")) {
            const int idx = f[0].toInt();
            if (idx >= 0 && idx <= 4) {
                entries.append({
                    static_cast<OkColorSpace>(idx),
                    static_cast<OkPickerStyle>(std::clamp(f[2].toInt(), 0, 1)),
                    static_cast<OkRingMode>(std::clamp(f[3].toInt(), 0, 1))
                });
            }
        }
    }
    if (entries.isEmpty()) {
        entries.append({OkColorSpace::OkHSL, OkPickerStyle::RingSquare, OkRingMode::Hue});
        entries.append({OkColorSpace::OkHSV, OkPickerStyle::RingSquare, OkRingMode::Hue});
    }
    return entries;
}

void OkColorPickerPopup::cycleColorSpace(bool reverse)
{
    const QVector<CycleEntry> order = parseCycleOrder();
    if (order.size() <= 1) return;

    const OkRGB rgb = OkColor::spaceToSrgb(m_space, m_v1, m_v2, m_v3);
    int cur = 0;
    for (int i = 0; i < order.size(); ++i) {
        if (order[i].space == m_space) {
            cur = i;
            break;
        }
    }
    const int next = (cur + (reverse ? -1 : 1) + order.size()) % order.size();
    const CycleEntry &e = order[next];

    m_space = e.space;
    m_style = e.style;
    m_ringMode = e.ring;
    OkColor::writeSetting(QStringLiteral("color_space"), QString::number(int(m_space)));
    OkColor::writeSetting(QStringLiteral("picker_style"), QString::number(int(m_style)));
    OkColor::writeSetting(QStringLiteral("ring_mode"), QString::number(int(m_ringMode)));

    const OkTriple t = OkColor::srgbToSpace(m_space, rgb.r, rgb.g, rgb.b);
    m_v1 = t.v1;
    m_v2 = t.v2;
    m_v3 = t.v3;
    m_v4 = (m_space == OkColorSpace::OkHSV)
               ? OkColor::srgbToOkhsl(rgb.r, rgb.g, rgb.b).v3
               : OkColor::srgbToOkhsv(rgb.r, rgb.g, rgb.b).v3;

    m_wheel->setColorSpace(m_space);
    m_wheel->setPickerStyle(m_style);
    m_wheel->setRingMode(m_ringMode);
    m_sliders->setColorSpace(m_space);
    updateAllWidgets();

    const QString detail = (m_style == OkPickerStyle::DiscSlider)
                               ? QStringLiteral("disc")
                               : (m_ringMode == OkRingMode::Hue ? QStringLiteral("ring/hue") : QStringLiteral("ring/light"));
    showModeToast(QStringLiteral("%1 %2 (%3)")
                      .arg(reverse ? QStringLiteral("<-") : QStringLiteral("->"),
                           OkColor::spaceName(m_space), detail));
}

void OkColorPickerPopup::showModeToast(const QString &text)
{
    m_toast->setText(text);
    m_toast->adjustSize();
    m_toast->move(std::max(0, (width() - m_toast->width()) / 2), 10);
    m_toast->show();
    m_toast->raise();
    m_toastTimer.start();
}

void OkColorPickerPopup::fillSelection()
{
    if (m_shopSession && m_shopSession->isReady()) return;
    if (!m_vm || !m_vm->image() || !m_vm->image()->globalSelection()) return;
    if (m_lastFill.isValid() && m_lastFill.elapsed() < m_fillDebounceMs) return;
    m_lastFill.start();

    if (m_vm->actionManager()) {
        if (KisAction *act = m_vm->actionManager()->actionByName(QStringLiteral("fill_selection_foreground_color"))) {
            act->trigger();
        }
    }
}

bool OkColorPickerPopup::matchesSpawnShortcut(QKeyEvent *event) const
{
    if (event->isAutoRepeat()) return false;
    const int k = event->key();
    if (k == Qt::Key_Control || k == Qt::Key_Shift || k == Qt::Key_Alt
        || k == Qt::Key_Meta || k == Qt::Key_unknown) {
        return false;
    }
    const QKeySequence pressed(event->keyCombination());
    for (const QKeySequence &sc : m_spawnShortcuts) {
        if (sc.count() == 1 && pressed.matches(sc) == QKeySequence::ExactMatch) {
            return true;
        }
    }
    return false;
}

void OkColorPickerPopup::keyPressEvent(QKeyEvent *event)
{
    if (matchesSpawnShortcut(event)) {
        close();
        return;
    }
    if (event->key() == Qt::Key_C && !event->isAutoRepeat()) {
        cycleColorSpace(bool(event->modifiers() & Qt::ShiftModifier));
        return;
    }
    if (event->key() == Qt::Key_S && !event->isAutoRepeat()) {
        if (m_lastSTap.isValid() && m_lastSTap.elapsed() < 350) {
            toggleRingMode();
            m_lastSTap.invalidate();
        } else {
            m_lastSTap.start();
        }
        return;
    }
    if (event->key() == Qt::Key_X && !event->isAutoRepeat()) {
        toggleCanvasOverlay();
        return;
    }
    if (event->key() == Qt::Key_Escape) {
        if (m_paletteShop.active) {
            m_paletteShop.cancelled = true;
        }
        close();
        return;
    }
    if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
        close();
        return;
    }
    QWidget::keyPressEvent(event);
}

void OkColorPickerPopup::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::MiddleButton) {
        fillSelection();
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

void OkColorPickerPopup::contextMenuEvent(QContextMenuEvent *event)
{
    toggleCanvasOverlay();
    event->accept();
}

void OkColorPickerPopup::wheelEvent(QWheelEvent *event)
{
    const int dy = event->angleDelta().y();
    if (dy != 0) {
        const double step = (dy > 0) ? 2.0 : -2.0;
        if (m_space == OkColorSpace::OkLab) {
            m_v1 = std::clamp(m_v1 + step, 0.0, 100.0);
        } else {
            m_v3 = std::clamp(m_v3 + step, 0.0, 100.0);
        }
        updateAllWidgets();
        applyToKrita();
    }
}

void OkColorPickerPopup::focusOutEvent(QFocusEvent *event)
{
    QTimer::singleShot(100, this, &OkColorPickerPopup::checkFocus);
    QWidget::focusOutEvent(event);
}

void OkColorPickerPopup::checkFocus()
{
    if (!isVisible()) return;
    QWidget *focused = QApplication::focusWidget();
    if (!focused || !isAncestorOf(focused)) {
        if (!geometry().contains(QCursor::pos())) {
            close();
        }
    }
}

void OkColorPickerPopup::hideEvent(QHideEvent *event)
{
    m_applyTimer.stop();
    if (m_applyPending) {
        m_applyPending = false;
        applyNow();
    }
    m_tooltipTimer.stop();
    m_tooltip->hide();
    if (m_paletteShop.active) {
        finishPaletteShop();
    }
    if (m_shopSession) {
        auto s = std::move(m_shopSession);
        s->finish();
        m_lastShopSession = s->canResume() ? s : nullptr;
    }
    QWidget::hideEvent(event);
}
