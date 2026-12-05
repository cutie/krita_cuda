/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "HoverPanPlugin.h"

#include <QApplication>
#include <QCursor>
#include <QKeyEvent>
#include <QKeySequence>
#include <QWidget>
#include <QLineEdit>
#include <QTextEdit>
#include <QPlainTextEdit>
#include <QAbstractSpinBox>
#include <algorithm>
#include <cmath>

#include <kpluginfactory.h>

#include <KoCanvasController.h>
#include <KoZoomMode.h>
#include <KisView.h>
#include <KisViewManager.h>
#include <kis_action.h>
#include <kis_canvas2.h>
#include <kis_canvas_controller.h>
#include <kis_coordinates_converter.h>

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

    qApp->installEventFilter(this);
}

HoverPanPlugin::~HoverPanPlugin()
{
    if (qApp) {
        qApp->removeEventFilter(this);
    }
    slotStopPanning();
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

void HoverPanPlugin::startPanning()
{
    if (m_panning) return;
    if (!viewManager() || !viewManager()->canvasBase()) return;
    if (cursorOverIgnoredWidget()) return;

    // Don't hijack typing in text/spinbox widgets
    QWidget *focus = QApplication::focusWidget();
    if (qobject_cast<QLineEdit *>(focus) || qobject_cast<QTextEdit *>(focus)
        || qobject_cast<QPlainTextEdit *>(focus) || qobject_cast<QAbstractSpinBox *>(focus)) {
        return;
    }

    m_panning = true;
    m_zooming = false;
    m_ctrlHeld = (QApplication::keyboardModifiers() & Qt::ControlModifier);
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

    const QPoint delta = m_lastPos - cur;
    m_lastPos = cur;
    if (delta.isNull()) return;

    KoCanvasController *cc = canvas->canvasController();
    if (cc) {
        cc->pan(delta);
    }
}

bool HoverPanPlugin::eventFilter(QObject * /*obj*/, QEvent *event)
{
    const QEvent::Type t = event->type();
    if (t != QEvent::KeyPress && t != QEvent::KeyRelease && t != QEvent::ShortcutOverride
        && t != QEvent::WindowDeactivate && t != QEvent::FocusOut) {
        return false;
    }

    if (t == QEvent::WindowDeactivate || t == QEvent::FocusOut) {
        if (m_panning) slotStopPanning();
        return false;
    }

    auto *ke = static_cast<QKeyEvent *>(event);

    // Track Ctrl while panning for hover-zoom and block Krita's built-in Ctrl zoom
    if (m_panning && ke->key() == Qt::Key_Control) {
        if (t == QEvent::KeyPress || t == QEvent::ShortcutOverride) {
            m_ctrlHeld = true;
        } else if (t == QEvent::KeyRelease) {
            m_ctrlHeld = false;
        }
        if (t == QEvent::ShortcutOverride) event->accept();
        return true;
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
            return true;
        }
    }

    return false;
}

#include "HoverPanPlugin.moc"
