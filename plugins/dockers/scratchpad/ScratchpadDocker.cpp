/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "ScratchpadDocker.h"

#include <QApplication>
#include <QClipboard>
#include <QCursor>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QImage>
#include <QKeyEvent>
#include <QKeySequence>
#include <QPainter>
#include <QPixmap>
#include <QScreen>
#include <QStandardPaths>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <cmath>

#include <klocalizedstring.h>
#include <kpluginfactory.h>

#include <KoColor.h>
#include <KoColorSpaceRegistry.h>
#include <KoDockFactoryBase.h>
#include <KoDockRegistry.h>
#include <KisViewManager.h>
#include <kis_action.h>
#include <kis_action_manager.h>
#include <kis_canvas2.h>
#include <kis_canvas_resource_provider.h>
#include <widgets/kis_scratch_pad.h>

// ---------------------------------------------------------------------------
// ScratchpadDocker
// ---------------------------------------------------------------------------

ScratchpadDocker::ScratchpadDocker()
    : QDockWidget(i18n("Scratchpad"))
{
    setObjectName(QStringLiteral("NativeScratchpadDocker"));

    QWidget *root = new QWidget(this);
    QVBoxLayout *vbox = new QVBoxLayout(root);
    vbox->setContentsMargins(2, 2, 2, 2);
    vbox->setSpacing(2);

    m_pad = new KisScratchPad(root);
    m_pad->setMinimumSize(100, 100);
    m_pad->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    m_pad->setProperty("gumdrops_hoverpan_ignore", true);
    m_pad->setProperty("gumdrops_sample_surface", true);
    vbox->addWidget(m_pad, 1);

    QHBoxLayout *bar = new QHBoxLayout();
    bar->setContentsMargins(0, 0, 0, 0);
    bar->setSpacing(2);

    m_paintBtn = new QToolButton(root);
    m_paintBtn->setText(i18n("Paint"));
    m_paintBtn->setCheckable(true);
    m_paintBtn->setChecked(true);
    bar->addWidget(m_paintBtn);

    m_panBtn = new QToolButton(root);
    m_panBtn->setText(i18n("Pan"));
    m_panBtn->setCheckable(true);
    bar->addWidget(m_panBtn);

    m_sampleBtn = new QToolButton(root);
    m_sampleBtn->setText(i18n("Pick"));
    m_sampleBtn->setCheckable(true);
    bar->addWidget(m_sampleBtn);

    auto *pasteBtn = new QToolButton(root);
    pasteBtn->setText(i18n("Paste"));
    pasteBtn->setToolTip(i18n("Paste clipboard image into scratchpad"));
    bar->addWidget(pasteBtn);

    auto *clearBtn = new QToolButton(root);
    clearBtn->setText(i18n("Clear"));
    bar->addWidget(clearBtn);

    auto *resetBtn = new QToolButton(root);
    resetBtn->setText(QStringLiteral("1:1"));
    resetBtn->setToolTip(i18n("Reset scratchpad zoom and pan"));
    bar->addWidget(resetBtn);

    auto *loadBtn = new QToolButton(root);
    loadBtn->setText(i18n("Load"));
    bar->addWidget(loadBtn);

    auto *saveBtn = new QToolButton(root);
    saveBtn->setText(i18n("Save"));
    bar->addWidget(saveBtn);

    bar->addStretch(1);
    vbox->addLayout(bar, 0);
    setWidget(root);

    connect(m_paintBtn, &QToolButton::clicked, this, &ScratchpadDocker::slotSetModePaint);
    connect(m_panBtn, &QToolButton::clicked, this, &ScratchpadDocker::slotSetModePan);
    connect(m_sampleBtn, &QToolButton::clicked, this, &ScratchpadDocker::slotSetModeSample);
    connect(pasteBtn, &QToolButton::clicked, this, &ScratchpadDocker::slotPasteClipboard);
    connect(clearBtn, &QToolButton::clicked, this, &ScratchpadDocker::slotClear);
    connect(resetBtn, &QToolButton::clicked, this, &ScratchpadDocker::slotResetView);
    connect(loadBtn, &QToolButton::clicked, this, &ScratchpadDocker::slotLoadImage);
    connect(saveBtn, &QToolButton::clicked, this, &ScratchpadDocker::slotSaveImage);

    connect(m_pad, &KisScratchPad::scaleChanged, this, [this](qreal s) {
        if (s > 0.0) m_padScale = s;
    });
    connect(m_pad, &KisScratchPad::viewportChanged, this, [this](const QRect &r) {
        m_padViewTL = r.topLeft();
    });
    connect(m_pad, &KisScratchPad::contentChanged, this, [this]() {
        m_autosaveTimer.start();
    });

    m_panReleaseTimer.setSingleShot(true);
    m_panReleaseTimer.setInterval(80);
    connect(&m_panReleaseTimer, &QTimer::timeout, this, &ScratchpadDocker::slotStopPan);

    m_autosaveTimer.setSingleShot(true);
    m_autosaveTimer.setInterval(1200);
    connect(&m_autosaveTimer, &QTimer::timeout, this, &ScratchpadDocker::slotAutoSave);

    qApp->installEventFilter(this);
}

ScratchpadDocker::~ScratchpadDocker()
{
    if (qApp) {
        qApp->removeEventFilter(this);
    }
    if (m_setupDone) {
        slotAutoSave();
    }
}

void ScratchpadDocker::setViewManager(KisViewManager *viewManager)
{
    m_viewManager = viewManager;
    if (m_viewManager && !m_setupDone) {
        m_pad->setupScratchPad(m_viewManager->canvasResourceProvider(), QColor(48, 48, 48));
        m_pad->setCanvasZoomLink(false);
        m_pad->setModeManually(true);
        m_pad->setModeType(m_baseMode);
        m_pad->setEnabled(true);
        m_setupDone = true;
        loadAutosave();
        m_autosaveTimer.stop();
    }
}

void ScratchpadDocker::setCanvas(KoCanvasBase *canvas)
{
    m_canvas = dynamic_cast<KisCanvas2 *>(canvas);
    const bool hasCanvas = (m_canvas != nullptr);
    setEnabled(hasCanvas);
    if (m_pad) {
        m_pad->setEnabled(hasCanvas);
        if (hasCanvas && m_setupDone) {
            m_pad->setModeType(m_baseMode);
        }
    }
}

void ScratchpadDocker::unsetCanvas()
{
    m_canvas = nullptr;
    setEnabled(false);
    if (m_pad) {
        m_pad->setEnabled(false);
    }
}

QString ScratchpadDocker::autosavePath() const
{
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    return dir + QStringLiteral("/scratchpad_autosave.png");
}

void ScratchpadDocker::loadAutosave()
{
    const QString p = autosavePath();
    if (QFileInfo::exists(p)) {
        QImage img(p);
        if (!img.isNull()) {
            m_pad->loadScratchpadImage(img);
        }
    }
}

void ScratchpadDocker::slotAutoSave()
{
    if (!m_setupDone || !m_pad || m_pad->width() < 120 || m_pad->height() < 120) return;
    const QImage img = m_pad->copyScratchpadImageData();
    if (img.isNull()) return;
    const QString p = autosavePath();
    QDir().mkpath(QFileInfo(p).absolutePath());
    img.save(p, "PNG");
}

void ScratchpadDocker::slotSetModePaint()
{
    m_baseMode = QStringLiteral("painting");
    m_paintBtn->setChecked(true);
    m_panBtn->setChecked(false);
    m_sampleBtn->setChecked(false);
    if (!m_ctrlSampling && !m_pointerDown) m_pad->setModeType(m_baseMode);
}

void ScratchpadDocker::slotSetModePan()
{
    m_baseMode = QStringLiteral("panning");
    m_paintBtn->setChecked(false);
    m_panBtn->setChecked(true);
    m_sampleBtn->setChecked(false);
    if (!m_ctrlSampling && !m_pointerDown) m_pad->setModeType(m_baseMode);
}

void ScratchpadDocker::slotSetModeSample()
{
    m_baseMode = QStringLiteral("colorsampling");
    m_paintBtn->setChecked(false);
    m_panBtn->setChecked(false);
    m_sampleBtn->setChecked(true);
    if (!m_ctrlSampling && !m_pointerDown) m_pad->setModeType(m_baseMode);
}

void ScratchpadDocker::slotClear()
{
    m_pad->fillDefault();
    m_autosaveTimer.start();
}

void ScratchpadDocker::slotPasteClipboard()
{
    if (!m_setupDone || !m_pad) return;
    QClipboard *cb = QApplication::clipboard();
    if (!cb) return;
    const QImage pasted = cb->image();
    if (pasted.isNull()) return;

    // Visible viewport in pad coordinates
    const qreal s = (m_padScale > 0.0) ? m_padScale : 1.0;
    const QRect view(m_padViewTL, QSize(qRound(m_pad->width() / s), qRound(m_pad->height() / s)));

    // Grab existing scratchpad content + its top-left in pad coordinates
    const QRect cBounds = m_pad->contentBounds();
    const QImage old = m_pad->copyScratchpadImageData();
    const QPoint oldTL = cBounds.isValid() ? QPoint(qMin(0, cBounds.x()), qMin(0, cBounds.y())) : QPoint();
    const QRect oldRect(oldTL, old.size());

    // Place pasted image centered in the current visible viewport
    QRect at(QPoint(), pasted.size());
    at.moveCenter(view.center());

    const QRect unionRect = old.isNull() ? at : at.united(oldRect);
    QImage out(unionRect.size(), QImage::Format_ARGB32_Premultiplied);
    out.fill(QColor(48, 48, 48));
    {
        QPainter p(&out);
        if (!old.isNull()) {
            p.drawImage(oldRect.topLeft() - unionRect.topLeft(), old);
        }
        p.drawImage(at.topLeft() - unionRect.topLeft(), pasted);
    }

    m_pad->loadScratchpadImage(out);
    const QPoint newPan(view.x() - unionRect.x(), view.y() - unionRect.y());
    m_pad->panTo(newPan.x(), newPan.y());
    m_padViewTL = newPan;
    m_autosaveTimer.start();
}

void ScratchpadDocker::slotLoadImage()
{
    const QString fn = QFileDialog::getOpenFileName(
        this, i18n("Load Scratchpad Image"), QString(),
        i18n("Images (*.png *.jpg *.jpeg *.webp *.bmp)"));
    if (fn.isEmpty()) return;
    QImage img(fn);
    if (!img.isNull()) {
        m_pad->loadScratchpadImage(img);
        m_autosaveTimer.start();
    }
}

void ScratchpadDocker::slotSaveImage()
{
    const QString fn = QFileDialog::getSaveFileName(
        this, i18n("Save Scratchpad Image"), QStringLiteral("scratchpad.png"),
        i18n("PNG Image (*.png)"));
    if (fn.isEmpty()) return;
    const QImage img = m_pad->copyScratchpadImageData();
    if (!img.isNull()) {
        img.save(fn, "PNG");
    }
}

void ScratchpadDocker::slotResetView()
{
    m_pad->scaleReset();
    m_pad->panCenter();
}

void ScratchpadDocker::slotStopPan()
{
    m_panning = false;
}

void ScratchpadDocker::setForegroundFromQColor(const QColor &c)
{
    if (!c.isValid() || !m_viewManager || !m_viewManager->canvasResourceProvider()) {
        return;
    }
    const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
    KoColor kc(c, cs);
    m_viewManager->canvasResourceProvider()->setFGColor(kc);
}

void ScratchpadDocker::sampleScreenAt(const QPoint &globalPos)
{
    QScreen *scr = QApplication::screenAt(globalPos);
    if (!scr) scr = QApplication::primaryScreen();
    if (!scr) return;
    const QRect g = scr->geometry();
    const QPixmap pm = scr->grabWindow(0, globalPos.x() - g.x(), globalPos.y() - g.y(), 1, 1);
    if (!pm.isNull()) {
        setForegroundFromQColor(pm.toImage().pixelColor(0, 0));
    }
}

void ScratchpadDocker::samplePadUnderCursor()
{
    const QPoint pos = m_pad->mapFromGlobal(QCursor::pos());
    if (!m_pad->rect().contains(pos)) return;
    const QPixmap pm = m_pad->grab(QRect(pos, QSize(1, 1)));
    if (!pm.isNull()) {
        setForegroundFromQColor(pm.toImage().pixelColor(0, 0));
    }
}

void ScratchpadDocker::setCtrlSampling(bool on)
{
    if (m_ctrlSampling == on || m_pointerDown) return;
    m_ctrlSampling = on;
    m_pad->setModeType(on ? QStringLiteral("colorsampling") : m_baseMode);
}

void ScratchpadDocker::setRoamingPicking(bool on)
{
    m_roamingPick = on;
    if (qApp) {
        qApp->setProperty("gumdrops_sample_roaming", on);
    }
}

bool ScratchpadDocker::matchesActionKey(const QEvent *ev, const QString &actionName) const
{
    if (!m_viewManager || !m_viewManager->actionManager()) return false;
    KisAction *a = m_viewManager->actionManager()->actionByName(actionName);
    if (!a) return false;
    const auto *ke = static_cast<const QKeyEvent *>(ev);
    if (ke->isAutoRepeat() && actionName == QLatin1String("edit_paste")) {
        return false;
    }
    const QList<QKeySequence> seqs = a->shortcuts();
    if (actionName == QLatin1String("hover_pan")) {
        for (const QKeySequence &s : seqs) {
            if (s.count() == 1 && s[0].key() == ke->key()) return true;
        }
        return false;
    }
    const QKeySequence pressed(ke->keyCombination());
    return seqs.contains(pressed);
}

qreal ScratchpadDocker::minSafeScale() const
{
    const int dim = qMax(m_pad->width(), m_pad->height());
    return qMax(0.15, qreal(dim) / 8192.0);
}

bool ScratchpadDocker::eventFilter(QObject *obj, QEvent *ev)
{
    const QEvent::Type t = ev->type();

    // Fast path: ignore all non-input events in ~2 ns
    const bool isMove = (t == QEvent::MouseMove || t == QEvent::TabletMove || t == QEvent::HoverMove);
    const bool isPress = (t == QEvent::MouseButtonPress || t == QEvent::TabletPress);
    const bool isRelease = (t == QEvent::MouseButtonRelease || t == QEvent::TabletRelease);
    const bool isKey = (t == QEvent::KeyPress || t == QEvent::KeyRelease || t == QEvent::ShortcutOverride);

    if (!isMove && !isPress && !isRelease && !isKey && t != QEvent::Wheel && t != QEvent::Resize
        && t != QEvent::Show && t != QEvent::FocusIn && t != QEvent::FocusOut && t != QEvent::Enter) {
        return false;
    }

    // KisScratchPad::resetState() resets m_toolMode to HOVERING on Show/FocusIn/FocusOut
    // even when isModeManuallySet == true. Restore the active mode right after.
    if (obj == m_pad && (t == QEvent::Show || t == QEvent::FocusIn || t == QEvent::FocusOut || t == QEvent::Enter)) {
        if (m_setupDone) {
            QTimer::singleShot(0, this, [this]() {
                if (m_setupDone && m_pad) {
                    m_pad->setModeType(m_ctrlSampling ? QStringLiteral("colorsampling") : m_baseMode);
                }
            });
        }
        return false;
    }

    if (t == QEvent::Resize) {
        if (obj == m_pad && m_padScale < minSafeScale()) {
            const qreal ms = minSafeScale();
            m_pad->setScale(ms, ms);
        }
        return false;
    }

    // Roaming desktop color pick that started on the pad
    if (m_roamingPick && (isMove || isRelease)) {
        if (isRelease) {
            setRoamingPicking(false);
        }
        const QPoint gp = QCursor::pos();
        if (!m_pad->rect().contains(m_pad->mapFromGlobal(gp))) {
            sampleScreenAt(gp);
            if (isMove) return true;
        }
    }

    if (isRelease) {
        m_pointerDown = false;
        return false;
    }

    if (t == QEvent::KeyRelease && m_panning && matchesActionKey(ev, QStringLiteral("hover_pan"))) {
        m_panReleaseTimer.start();
        return false;
    }

    if (!m_pad->isVisible() || !m_pad->isEnabled() || !m_pad->underMouse()) {
        m_panning = false;
        if (!m_pointerDown && m_ctrlSampling) {
            setCtrlSampling(false);
        }
        return false;
    }

    if (t == QEvent::Wheel) {
        auto *we = static_cast<QWheelEvent *>(ev);
        if (we->angleDelta().y() < 0 && m_padScale * 0.9 < minSafeScale()) {
            return true;
        }
        return false;
    }

    if (t == QEvent::ShortcutOverride && matchesActionKey(ev, QStringLiteral("edit_paste"))) {
        ev->accept();
        slotPasteClipboard();
        return true;
    }

    if ((t == QEvent::ShortcutOverride || t == QEvent::KeyPress)
        && matchesActionKey(ev, QStringLiteral("hover_pan"))) {
        m_panReleaseTimer.stop();
        if (!m_panning) {
            m_panning = true;
            m_panLastCursor = QCursor::pos();
            m_panOrigin = QPointF(m_padViewTL);
        }
        return true;
    }

    if (isPress) {
        m_pointerDown = true;
        const bool ctrlNow = bool(QApplication::keyboardModifiers() & Qt::ControlModifier);
        m_ctrlSampling = ctrlNow;
        if (m_setupDone) {
            m_pad->setModeType(m_ctrlSampling ? QStringLiteral("colorsampling") : m_baseMode);
        }
        setRoamingPicking(m_ctrlSampling || m_baseMode == QLatin1String("colorsampling"));
    }

    const Qt::KeyboardModifiers mods = isKey ? QApplication::queryKeyboardModifiers()
                                             : QApplication::keyboardModifiers();
    if (!m_pointerDown) {
        setCtrlSampling(mods & Qt::ControlModifier);
    }

    if (isMove) {
        if (m_panning) {
            const QPoint cur = QCursor::pos();
            const qreal sc = (m_padScale > 0.0) ? m_padScale : 1.0;
            m_panOrigin.rx() += (m_panLastCursor.x() - cur.x()) / sc;
            m_panOrigin.ry() += (m_panLastCursor.y() - cur.y()) / sc;
            m_panLastCursor = cur;
            m_pad->panTo(int(std::round(m_panOrigin.x())), int(std::round(m_panOrigin.y())));
            return true;
        } else if (!m_pointerDown && (mods & Qt::ShiftModifier) && !(mods & Qt::ControlModifier)) {
            samplePadUnderCursor();
        }
    } else if (t == QEvent::KeyPress && static_cast<QKeyEvent *>(ev)->key() == Qt::Key_Shift && !m_pointerDown) {
        samplePadUnderCursor();
    }

    return false;
}

// ---------------------------------------------------------------------------
// Plugin Factory
// ---------------------------------------------------------------------------

class ScratchpadDockerFactory : public KoDockFactoryBase
{
public:
    QString id() const override { return QStringLiteral("NativeScratchpadDocker"); }
    DockPosition defaultDockPosition() const override { return DockRight; }
    QDockWidget *createDockWidget() override
    {
        auto *dock = new ScratchpadDocker();
        dock->setObjectName(id());
        return dock;
    }
};

class ScratchpadPlugin : public QObject
{
    Q_OBJECT
public:
    ScratchpadPlugin(QObject *parent, const QVariantList &)
        : QObject(parent)
    {
        KoDockRegistry::instance()->add(new ScratchpadDockerFactory());
    }
};

K_PLUGIN_FACTORY_WITH_JSON(ScratchpadPluginFactory,
                           "kritascratchpad.json",
                           registerPlugin<ScratchpadPlugin>();)

#include "ScratchpadDocker.moc"
