/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HOVER_PAN_PLUGIN_H
#define HOVER_PAN_PLUGIN_H

#include <QPoint>
#include <QPointer>
#include <QTimer>
#include <KisActionPlugin.h>

class KisAction;

class HoverPanPlugin : public KisActionPlugin
{
    Q_OBJECT
public:
    HoverPanPlugin(QObject *parent, const QVariantList &);
    ~HoverPanPlugin() override;

protected:
    bool eventFilter(QObject *obj, QEvent *event) override;

private Q_SLOTS:
    void slotPanTick();
    void slotStopPanning();

private:
    bool matchesShortcutKey(int key) const;
    bool cursorOverIgnoredWidget() const;
    void startPanning();

    QPointer<KisAction> m_action;
    bool m_panning = false;
    bool m_ctrlHeld = false;
    bool m_shiftHeld = false;
    bool m_zooming = false;
    int m_zoomStartY = 0;
    qreal m_zoomStartLevel = 1.0;
    QPoint m_lastPos;
    QTimer m_panTimer;
    QTimer m_releaseDebounce;
};

#endif // HOVER_PAN_PLUGIN_H
