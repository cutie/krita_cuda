/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef ANIM_SCRUBBER_H
#define ANIM_SCRUBBER_H

#include <QElapsedTimer>
#include <QKeySequence>
#include <QList>
#include <QObject>
#include <QPoint>
#include <QPointer>
#include <QTimer>
#include <QVector>

class KisViewManager;
class KisImage;
class KisNode;

enum class AnimScrubMode : int {
    Normal = 0,
    Block = 1,
    SingleFrame = 2,
    Keyframe = 3
};

class AnimScrubber : public QObject
{
    Q_OBJECT
public:
    explicit AnimScrubber(KisViewManager *vm, QObject *parent = nullptr);
    ~AnimScrubber() override;

    AnimScrubMode scrubMode() const { return m_mode; }
    QString scrubModeName() const;
    void cycleScrubMode(int delta);

    bool isClipRangeLocked() const { return m_clipLocked; }
    void setClipRangeLocked(bool locked);
    void toggleClipRangeLocked();

    void stepFrame(int delta);
    void seekToFrame(int frame);

    void toggleReversePlay();
    void togglePingPongPlay();
    void stopTransport();

    void startFlip();
    void stopFlip();
    void beginScrub();
    void endScrub();

    static QVector<int> activeLayerKeyframes(KisViewManager *vm);
    static int lastKeyframeAcrossAllLayers(KisImage *img);
    static void playbackSpan(KisImage *img, int &outStart, int &outEnd);

Q_SIGNALS:
    void scrubModeChanged(AnimScrubMode mode);
    void clipLockChanged(bool locked);

protected:
    bool eventFilter(QObject *obj, QEvent *ev) override;

private Q_SLOTS:
    void slotScrubReleaseTimeout();
    void slotTransportTick();
    void slotFlipTick();

private:
    bool isDocumentAnimated() const;
    void effectiveRange(int &outStart, int &outEnd) const;
    bool matchesActionKey(const QEvent *ev, const QString &actionName) const;
    void handleScrubMove(const QPoint &globalPos);
    void toggleTransport(bool pingPong);
    void loadSettings();

    QPointer<KisViewManager> m_vm;
    AnimScrubMode m_mode = AnimScrubMode::Normal;
    bool m_clipLocked = false;

    // Scrub state
    bool m_scrubbing = false;
    QPoint m_lastCursor;
    QPoint m_scrubStartCursor;
    double m_accumPx = 0.0;
    float m_liveOnionStrength = 1.0f;
    float m_liveOnionBias = 0.0f;
    bool m_hasTiltAnchor = false;
    double m_tiltAnchor = 0.0;
    double m_tiltRangeDeg = 25.0;
    double m_tiltThresholdDeg = 3.0;
    int m_pxPerFrame = 22;
    bool m_fineEnabled = true;
    bool m_fineInvert = true;
    int m_fineModifier = 1; // 0=Shift, 1=Ctrl, 2=Alt
    double m_fineMult = 0.30;
    int m_adCooldownMs = 150;
    QElapsedTimer m_lastStepTimer;
    QTimer m_scrubReleaseTimer;

    // Reverse / Ping-Pong transport
    QTimer m_transportTimer;
    bool m_transportPingPong = false;
    int m_transportDir = -1;

    // Hold-to-flip state
    bool m_flipping = false;
    int m_flipReturnFrame = 0;
    QVector<int> m_flipFrames;
    int m_flipIdx = 0;
    QTimer m_flipTimer;
};

#endif // ANIM_SCRUBBER_H
