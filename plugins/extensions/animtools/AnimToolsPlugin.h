/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef ANIM_TOOLS_PLUGIN_H
#define ANIM_TOOLS_PLUGIN_H

#include <QPointer>
#include <QSet>
#include <QUuid>
#include <QVariantList>
#include <KisActionPlugin.h>
#include <kis_node.h>
#include <kis_types.h>

class AnimScrubber;
class AnimShiftTrace;
class AnimTimelineRuler;
class QLabel;
class QPushButton;
class QWidget;

class AnimToolsPlugin : public KisActionPlugin
{
    Q_OBJECT
public:
    AnimToolsPlugin(QObject *parent, const QVariantList &);
    ~AnimToolsPlugin() override;

private Q_SLOTS:
    void slotViewChanged();
    void slotActiveNodeChanged(KisNodeSP node);

    void slotCycleScrubNext();
    void slotCycleScrubPrev();
    void slotToggleOnion();
    void slotToggleReversePlay();
    void slotTogglePingPongPlay();
    void slotResetStartEnd();
    void slotSetClipStart();
    void slotSetClipEnd();
    void slotFirstFrameToggleLocks();
    void slotToggleClipLock();
    void slotAddFrame();
    void slotDuplicateFrame();
    void slotToggleFrameLock();
    void slotToggleRuler();
    void slotStepBack();
    void slotStepForward();

    void slotShiftTraceToggle();
    void slotShiftTraceEdit();
    void slotShiftTraceReset();
    void slotShiftTraceFlipPrev();
    void slotShiftTraceFlipNext();

    void slotXsheetStep(int step);
    void slotXsheetReverse();
    void slotXsheetSwing();
    void slotXsheetCycle();

    void slotExitLevelView();
    void slotToggleLevelView();
    void refreshLevelViewBanner();

private:
    bool eventFilter(QObject *obj, QEvent *ev) override;
    void positionLevelViewBanner();
    AnimTimelineRuler *ensureRuler();
    void jumpToKeyframeIndex(int oneBasedIndex);
    void applyFrameLockState(KisNodeSP node);
    bool activeClipRange(int &outStart, int &outEnd) const;

    AnimScrubber *m_scrubber = nullptr;
    AnimShiftTrace *m_shiftTrace = nullptr;
    QPointer<AnimTimelineRuler> m_ruler;
    QPointer<QWidget> m_levelBanner;
    QPointer<QLabel> m_levelBannerLabel;
    QPointer<QPushButton> m_levelRefBgBtn;
    QPointer<QPushButton> m_levelBackBtn;
    QPointer<QWidget> m_refBgOverlay;
    QPointer<QWidget> m_bannerCanvasWidget;
    bool m_refBgEnabled {false};
    int m_lastBannerStyle {-1};
    bool m_refreshingBanner {false};

    QSet<QUuid> m_lockedLayers;
    bool m_hasSavedClipRange = false;
    int m_savedClipStart = 0;
    int m_savedClipEnd = 0;
};

#endif // ANIM_TOOLS_PLUGIN_H
