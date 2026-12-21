/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef GPU_PREVIEW_DOCK_H
#define GPU_PREVIEW_DOCK_H

#include <QDockWidget>
#include <QPointer>
#include <QWidget>

#include <KoCanvasObserverBase.h>
#include <kis_mainwindow_observer.h>
#include <kis_signal_auto_connection.h>

#include "GpuPreviewGLWidget.h"

class QComboBox;
class QToolButton;
class KisCanvas2;
class KisViewManager;
class GpuPreviewSettingsPopup;

class GpuPreviewHistogramBar : public QWidget
{
    Q_OBJECT
public:
    explicit GpuPreviewHistogramBar(QWidget *parent = nullptr);
    void setData(const GpuPreviewHistogramData &data);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    GpuPreviewHistogramData m_data;
};

class GpuPreviewDock : public QDockWidget, public KisMainwindowObserver
{
    Q_OBJECT
public:
    explicit GpuPreviewDock(int slot = 1);
    ~GpuPreviewDock() override;

    QString observerName() override { return QStringLiteral("GpuPreviewDock"); }
    void setViewManager(KisViewManager *viewManager) override;
    void setCanvas(KoCanvasBase *canvas) override;
    void unsetCanvas() override;

private Q_SLOTS:
    void slotFilterIndexChanged(int index);
    void slotNextFilter();
    void slotPrevFilter();
    void slotRefresh();
    void slotFlip();
    void slotLock();
    void slotRotationChanged(int steps);
    void slotLockChanged(bool locked);
    void slotFlipChanged(bool flipped);
    void slotHistogramToggled(bool checked);
    void slotPlayingChanged(bool playing);
    void slotPlayableChanged(bool playable);
    void slotTogglePlayAll();
    void slotShowSettings();

private:
    void loadSettings();
    void saveSettings();
    void updateGearButtonStyle();

    int m_slot = 1;
    QPointer<KisCanvas2> m_canvas;
    KisSignalAutoConnectionsStore m_actionConnections;

    GpuPreviewGLWidget *m_glWidget = nullptr;
    GpuPreviewHistogramBar *m_histBar = nullptr;
    QComboBox *m_filterCombo = nullptr;
    QToolButton *m_rotBtn = nullptr;
    QToolButton *m_flipBtn = nullptr;
    QToolButton *m_lockBtn = nullptr;
    QToolButton *m_playBtn = nullptr;
    QToolButton *m_histBtn = nullptr;
    QToolButton *m_gearBtn = nullptr;
    GpuPreviewSettingsPopup *m_settingsPopup = nullptr;
};

#endif // GPU_PREVIEW_DOCK_H
