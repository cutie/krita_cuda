/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef ANIM_SHIFT_TRACE_H
#define ANIM_SHIFT_TRACE_H

#include <QObject>
#include <QPointF>
#include <QPointer>
#include <QTransform>
#include <QWidget>

class KisViewManager;
class KisCanvas2;

class AnimShiftTraceHud : public QWidget
{
    Q_OBJECT
public:
    explicit AnimShiftTraceHud(QWidget *parent = nullptr);
    void updateState(bool editMode, int activeGhost, bool hasOffsets, const QString &flipLabel);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    bool m_editMode = false;
    int m_activeGhost = 0;
    bool m_hasOffsets = false;
    QString m_flipLabel;
};

/**
 * OpenToonz-style Shift & Trace interactive controller for Krita.
 * Temporarily shifts, rotates, or scales the previous (-1) and next (+1)
 * onion-skin ghost frames in viewport space without modifying layer pixels.
 */
class AnimShiftTrace : public QObject
{
    Q_OBJECT
public:
    explicit AnimShiftTrace(KisViewManager *vm, QObject *parent = nullptr);
    ~AnimShiftTrace() override;

    bool isEditMode() const { return m_editMode; }

    void toggleEnabled();
    void toggleEditMode();
    void exitEditMode();
    void resetAll();
    void resetActiveGhost();
    void toggleFlipPrev();
    void toggleFlipNext();
    void refreshHud();

protected:
    bool eventFilter(QObject *obj, QEvent *ev) override;

private:
    KisCanvas2 *activeCanvas() const;
    QPointF activeGhostPivotImage() const;
    void ensureOnionSkinOn();
    void positionHud();

    QPointer<KisViewManager> m_vm;
    QPointer<AnimShiftTraceHud> m_hud;
    bool m_editMode = false;
    int m_activeGhost = 0; // 0 = prev (-1), 1 = next (+1)

    // Active drag state
    bool m_dragging = false;
    QPointF m_dragStartImage;
    QPointF m_dragStartWidget;
    QPointF m_dragPivotImage;
    QTransform m_dragBaseTransform;
};

#endif // ANIM_SHIFT_TRACE_H
