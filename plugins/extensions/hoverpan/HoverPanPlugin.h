/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HOVER_PAN_PLUGIN_H
#define HOVER_PAN_PLUGIN_H

#include <QElapsedTimer>
#include <QPoint>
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

    bool matchesShortcutKey(int key) const;
    bool cursorOverIgnoredWidget() const;
    bool isTextInputFocused() const;
    void startPanning();

    void startVHold();
    void cancelVHoldForChord();
    void resetActiveLayerDefaults();
    void applyOpacityPercent(int pct);
    void applyBlendIndex(int idx);

    void startGHold();
    void resetContiguousDefaults();
    void applyContiguousThreshold(int val);
    void applyContiguousGrow(int val);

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

    // V layer gesture state (vertical = opacity, horizontal = blend mode, V,V = reset)
    bool m_vHeld = false;
    VAxis m_vAxis = VAxis::None;
    bool m_vChordCleared = false;
    bool m_vStaleChord = false;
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

    LayerGestureHud *m_hud = nullptr;
};

#endif // HOVER_PAN_PLUGIN_H
