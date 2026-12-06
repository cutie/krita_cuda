/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SCRATCHPAD_DOCKER_H
#define SCRATCHPAD_DOCKER_H

#include <QDockWidget>
#include <QPoint>
#include <QPointF>
#include <QPointer>
#include <QTimer>

#include <kis_mainwindow_observer.h>

class QToolButton;
class KisCanvas2;
class KisScratchPad;
class KisViewManager;

class ScratchpadDocker : public QDockWidget, public KisMainwindowObserver
{
    Q_OBJECT
public:
    explicit ScratchpadDocker();
    ~ScratchpadDocker() override;

    QString observerName() override { return QStringLiteral("ScratchpadDocker"); }
    void setViewManager(KisViewManager *viewManager) override;
    void setCanvas(KoCanvasBase *canvas) override;
    void unsetCanvas() override;

protected:
    bool eventFilter(QObject *obj, QEvent *event) override;

private Q_SLOTS:
    void slotToggleSample(bool checked);
    void slotUndo();
    void slotRedo();
    void slotUpdateUndoButtons();
    void slotClear();
    void slotPasteClipboard();
    void slotLoadImage();
    void slotSaveImage();
    void slotResetView();
    void slotAutoSave();
    void slotStopPan();

private:
    bool isScratchpadFocused() const;
    QString autosavePath() const;
    void loadAutosave();
    void setForegroundFromQColor(const QColor &c);
    void sampleScreenAt(const QPoint &globalPos);
    void samplePadUnderCursor();
    void setCtrlSampling(bool on);
    void setRoamingPicking(bool on);
    bool matchesActionKey(const QEvent *ev, const QString &actionName) const;
    qreal minSafeScale() const;

    QPointer<KisViewManager> m_viewManager;
    QPointer<KisCanvas2> m_canvas;
    KisScratchPad *m_pad = nullptr;

    QToolButton *m_undoBtn = nullptr;
    QToolButton *m_redoBtn = nullptr;
    QToolButton *m_sampleBtn = nullptr;

    QString m_baseMode = QStringLiteral("painting");
    bool m_ctrlSampling = false;
    bool m_pointerDown = false;
    bool m_roamingPick = false;
    bool m_panning = false;
    QPoint m_panLastCursor;
    QPointF m_panOrigin;
    QPoint m_padViewTL;
    qreal m_padScale = 1.0;

    QTimer m_panReleaseTimer;
    QTimer m_autosaveTimer;
    bool m_setupDone = false;
};

#endif // SCRATCHPAD_DOCKER_H
