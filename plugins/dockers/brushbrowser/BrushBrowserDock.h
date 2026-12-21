/*
 *  SPDX-FileCopyrightText: 2026
 *  SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef BRUSH_BROWSER_DOCK_H
#define BRUSH_BROWSER_DOCK_H

#include <QDockWidget>
#include <QPointer>

#include <kis_mainwindow_observer.h>
#include <kis_signal_auto_connection.h>

class BrushBrowserWidget;
class KisCanvas2;
class KisViewManager;

class BrushBrowserDock : public QDockWidget, public KisMainwindowObserver
{
    Q_OBJECT
public:
    explicit BrushBrowserDock();
    ~BrushBrowserDock() override;

    QString observerName() override { return QStringLiteral("BrushBrowserDock"); }
    void setViewManager(KisViewManager *viewManager) override;
    void setCanvas(KoCanvasBase *canvas) override;
    void unsetCanvas() override;

private Q_SLOTS:
    void slotCanvasResourceChanged(int key, const QVariant &value);
    void slotToggleHotkeys();

private:
    QPointer<KisViewManager> m_viewManager;
    QPointer<KisCanvas2> m_canvas;
    BrushBrowserWidget *m_browser = nullptr;
    KisSignalAutoConnectionsStore m_actionConnections;
    KisSignalAutoConnectionsStore m_canvasConnections;
};

#endif // BRUSH_BROWSER_DOCK_H
