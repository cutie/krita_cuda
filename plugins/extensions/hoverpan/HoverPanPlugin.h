/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HOVER_PAN_PLUGIN_H
#define HOVER_PAN_PLUGIN_H

#include <QElapsedTimer>
#include <QPoint>
#include <QPointF>
#include <QPointer>
#include <QTimer>
#include <KisActionPlugin.h>

class KisAction;
class LayerGestureHud;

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
    void slotVTick();
    void slotStopVGesture();
    void slotGTick();
    void slotStopGGesture();
    void slotFTick();
    void slotStopFGesture();

private:
    enum class VAxis {
        None = 0,
        Opacity,
        BlendMode
    };

    enum class GAxis {
        None = 0,
        Threshold,
        GrowShrink
    };

    enum class FAxis {
        None = 0,
        Threshold,
        CloseGap
    };

    bool matchesShortcutKey(int key) const;
    bool isSecondKeyOfVChord(int key, Qt::KeyboardModifiers mods) const;
    bool recoverSwallowedKey(QWidget *focusWidget, int key, Qt::KeyboardModifiers mods);
    bool cursorOverIgnoredWidget() const;
    bool isTextInputFocused() const;
    void startPanning();
    void resetPanAnchor(const QPointF &globalPos);
    void handlePanMove(const QPointF &globalPos);

    void startVHold();
    void cancelVHoldForChord();
    void resetActiveLayerDefaults();
    void applyOpacityPercent(int pct);
    void applyBlendIndex(int idx);

    void startGHold();
    void resetContiguousDefaults();
    void applyContiguousThreshold(int val);
    void applyContiguousGrow(int val);

    void startFHold();
    void resetFillDefaults();
    void applyFillThreshold(int val);
    void applyFillCloseGap(int val);

    QPointer<KisAction> m_action;
    bool m_panning = false;
    bool m_ctrlHeld = false;
    bool m_shiftHeld = false;
    bool m_zooming = false;
    qreal m_zoomStartY = 0.0;
    qreal m_zoomStartLevel = 1.0;
    QPointF m_lastPosF;
    QPointF m_panStartPos;
    QPointF m_panStartCenter;
    bool m_sawMoveSinceTick = false;
    QTimer m_panTimer;
    QTimer m_releaseDebounce;

    // V layer gesture state (vertical = opacity, horizontal = blend mode, V,V = reset)
    bool m_vHeld = false;
    VAxis m_vAxis = VAxis::None;
    bool m_vChordCleared = false;
    bool m_vStaleChord = false;
    bool m_maybePartialChord = false;
    bool m_seenBackPress = false;
    bool m_recoveringKey = false;
    QPoint m_vStartPos;
    int m_vStartOpacityPct = 100;
    int m_vLastOpacityPct = -1;
    int m_vStartBlendIdx = 0;
    int m_vLastBlendIdx = -1;
    QTimer m_vTickTimer;
    QTimer m_vReleaseDebounce;
    QElapsedTimer m_vHoldTimer;
    QElapsedTimer m_vLastTapTimer;

    // G Contiguous Selection gesture state (vertical = threshold, horizontal = grow/shrink)
    bool m_gHeld = false;
    bool m_gInitialized = false;
    GAxis m_gAxis = GAxis::None;
    QPoint m_gStartPos;
    int m_gStartThreshold = 8;
    int m_gLastThreshold = -1;
    int m_gStartGrow = 0;
    int m_gLastGrow = -9999;
    QTimer m_gTickTimer;
    QTimer m_gReleaseDebounce;
    QElapsedTimer m_gHoldTimer;
    QElapsedTimer m_gLastTapTimer;

    // F Fill Tool gesture state (vertical = threshold, horizontal = close gap, F,F = reset)
    bool m_fHeld = false;
    bool m_fInitialized = false;
    FAxis m_fAxis = FAxis::None;
    QPoint m_fStartPos;
    int m_fStartThreshold = 8;
    int m_fLastThreshold = -1;
    int m_fStartCloseGap = 0;
    int m_fLastCloseGap = -1;
    QTimer m_fTickTimer;
    QTimer m_fReleaseDebounce;
    QElapsedTimer m_fHoldTimer;
    QElapsedTimer m_fLastTapTimer;

    LayerGestureHud *m_hud = nullptr;
};

#endif // HOVER_PAN_PLUGIN_H
