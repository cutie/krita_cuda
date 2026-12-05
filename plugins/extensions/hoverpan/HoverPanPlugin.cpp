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

#include <kpluginfactory.h>

#include <KoCanvasController.h>
#include <KisViewManager.h>
#include <kis_action.h>
#include <kis_canvas2.h>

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
    m_lastPos = QCursor::pos();
    m_panTimer.start();
}

void HoverPanPlugin::slotStopPanning()
{
    m_releaseDebounce.stop();
    if (!m_panning) return;
    m_panning = false;
    m_panTimer.stop();
}

void HoverPanPlugin::slotPanTick()
{
    if (!m_panning || !viewManager() || !viewManager()->canvasBase()) {
        slotStopPanning();
        return;
    }
    const QPoint cur = QCursor::pos();
    const QPoint delta = m_lastPos - cur;
    m_lastPos = cur;
    if (delta.isNull()) return;

    KoCanvasController *cc = viewManager()->canvasBase()->canvasController();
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

    // Block Ctrl while panning so Krita's built-in zoom doesn't trigger
    if (m_panning && ke->key() == Qt::Key_Control) {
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
