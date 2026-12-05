/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef ANIM_TIMELINE_RULER_H
#define ANIM_TIMELINE_RULER_H

#include "AnimScrubber.h"

#include <QMap>
#include <QPoint>
#include <QPointer>
#include <QRectF>
#include <QSet>
#include <QVector>
#include <QWidget>

class KisViewManager;
class KisImage;

class AnimTimelineRuler : public QWidget
{
    Q_OBJECT
public:
    explicit AnimTimelineRuler(KisViewManager *vm, AnimScrubber *scrubber, QWidget *parent = nullptr);

    void setRulerEnabled(bool enabled);
    bool isRulerEnabled() const { return m_enabled; }
    void toggleRuler();

    void setFrameLocked(bool locked);
    void setOnionBadge(const QString &badge);

    void attachToImage(KisImage *image);
    void refreshNow();

Q_SIGNALS:
    void requestSetClipStart();
    void requestSetClipEnd();
    void requestToggleOnion();
    void requestToggleClipLock();
    void requestTogglePlay();

protected:
    void paintEvent(QPaintEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;

private Q_SLOTS:
    void slotTimeChanged(int time);
    void slotKeyframesChanged();

private:
    struct LayerLane {
        QString name;
        int colorLabel = 0;
        bool isActive = false;
        QVector<int> keyframes;
    };

    void ensureParentedToCanvas();
    int frameFromX(double x) const;
    double xForFrame(int frame) const;
    QRectF trackRect() const;
    void syncVisibility();
    void loadPosition();
    void savePosition();

    QPointer<KisViewManager> m_vm;
    QPointer<AnimScrubber> m_scrubber;
    QPointer<KisImage> m_connectedImage;

    bool m_enabled = true;
    bool m_frameLocked = false;
    QString m_onionBadge;

    int m_currentTime = 0;
    int m_startFrame = 0;
    int m_endFrame = 24;
    int m_fps = 24;
    QVector<LayerLane> m_lanes;

    // Interactive rects updated on paint
    QRectF m_btnStartRect;
    QRectF m_btnEndRect;
    QRectF m_btnOnionRect;
    QRectF m_btnLockRect;
    QRectF m_modeBadgeRect;
    QRectF m_fpsBadgeRect;
    QRectF m_playRevRect;
    QRectF m_playFwdRect;
    QRectF m_playPpRect;

    bool m_seeking = false;
    bool m_moving = false;
    QPoint m_moveStartGlobal;
    QPoint m_moveStartPos;
};

#endif // ANIM_TIMELINE_RULER_H
