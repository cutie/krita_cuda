/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisXsheetTimingOps.h"

#include <QList>
#include <QPair>
#include <QVector>
#include <algorithm>

#include <klocalizedstring.h>
#include <kundo2command.h>

#include "kis_command_utils.h"
#include "kis_image.h"
#include "kis_keyframe_channel.h"
#include "kis_node.h"
#include "kis_paint_device.h"
#include "kis_processing_applicator.h"
#include "kis_raster_keyframe_channel.h"

namespace KisXsheetTimingOps
{

namespace
{

KisRasterKeyframeChannel *rasterChannelForNode(KisNodeSP node)
{
    if (!node || !node->paintDevice()) return nullptr;
    return node->paintDevice()->keyframeChannel();
}

/// Collect all keyframes with time > afterFrame, remove them, and reinsert at time + delta.
/// Must hold KisKeyframeSP references while shifting so physical frames are never freed.
void shiftTrailingKeyframes(KisRasterKeyframeChannel *channel,
                            int afterFrame,
                            int delta,
                            KUndo2Command *parentCmd)
{
    if (delta == 0) return;

    QVector<QPair<int, KisKeyframeSP>> trailing;
    const QSet<int> allTimes = channel->allKeyframeTimes();
    for (int t : allTimes) {
        if (t > afterFrame) {
            if (KisKeyframeSP kf = channel->keyframeAt(t)) {
                trailing.append({t, kf});
            }
        }
    }
    if (trailing.isEmpty()) return;

    std::sort(trailing.begin(), trailing.end(),
              [](const auto &a, const auto &b) { return a.first < b.first; });

    for (const auto &entry : trailing) {
        channel->removeKeyframe(entry.first, parentCmd);
    }
    for (const auto &entry : trailing) {
        const int newTime = qMax(0, entry.first + delta);
        channel->insertKeyframe(newTime, entry.second, parentCmd);
    }
}

} // namespace

bool reframeOnStep(KisRasterKeyframeChannel *channel,
                   int startFrame,
                   int endFrame,
                   int step,
                   KUndo2Command *parentCmd)
{
    if (!channel || step < 1 || startFrame < 0 || endFrame < startFrame) {
        return false;
    }

    QVector<QPair<int, KisKeyframeSP>> inRange;
    const QSet<int> allTimes = channel->allKeyframeTimes();
    for (int t : allTimes) {
        if (t >= startFrame && t <= endFrame) {
            if (KisKeyframeSP kf = channel->keyframeAt(t)) {
                inRange.append({t, kf});
            }
        }
    }
    if (inRange.isEmpty()) {
        return false;
    }

    std::sort(inRange.begin(), inRange.end(),
              [](const auto &a, const auto &b) { return a.first < b.first; });

    const int oldSpan = endFrame - startFrame + 1;
    const int newSpan = inRange.size() * step;
    const int delta = newSpan - oldSpan;

    // Remove keyframes in [startFrame, endFrame] while holding SPs alive.
    // Skip removing frame 0 when we will immediately overwrite frame 0 via insertKeyframe
    // so KisRasterKeyframeChannel doesn't allocate a spurious blank frame 0.
    const bool willOverwriteZero = (startFrame == 0);
    for (const auto &entry : inRange) {
        if (entry.first == 0 && willOverwriteZero) continue;
        channel->removeKeyframe(entry.first, parentCmd);
    }

    // Shift anything after endFrame so nothing is overwritten or left with a gap
    if (delta > 0) {
        shiftTrailingKeyframes(channel, endFrame, delta, parentCmd);
    }

    // Re-place drawings on exact step cadence
    for (int i = 0; i < inRange.size(); ++i) {
        channel->insertKeyframe(startFrame + i * step, inRange[i].second, parentCmd);
    }

    if (delta < 0) {
        shiftTrailingKeyframes(channel, endFrame, delta, parentCmd);
    }

    return true;
}

bool reverseFrames(KisRasterKeyframeChannel *channel,
                   int startFrame,
                   int endFrame,
                   KUndo2Command *parentCmd)
{
    if (!channel || startFrame < 0 || endFrame <= startFrame) {
        return false;
    }

    const int span = endFrame - startFrame + 1;
    QVector<KisKeyframeSP> exposures(span);
    bool hasAny = false;
    for (int i = 0; i < span; ++i) {
        const int t = startFrame + i;
        KisKeyframeSP kf = channel->activeKeyframeAt(t);
        exposures[i] = kf;
        if (kf) hasAny = true;
    }
    if (!hasAny) {
        return false;
    }

    // Preserve what was active right after endFrame (so reversing doesn't leak into trailing frames)
    KisKeyframeSP trailingHold;
    const bool hasKeyAtEndPlus1 = !channel->keyframeAt(endFrame + 1).isNull();
    if (!hasKeyAtEndPlus1 && channel->nextKeyframeTime(endFrame) != -1) {
        trailingHold = channel->activeKeyframeAt(endFrame + 1);
    }

    // Reverse per-frame exposure sequence
    std::reverse(exposures.begin(), exposures.end());

    // Remove existing keyframes in [startFrame, endFrame] (exposures holds SPs alive).
    // Skip removing frame 0 if the reversed sequence writes a keyframe at frame 0.
    const bool willOverwriteZero = (startFrame == 0 && !exposures.isEmpty() && !exposures[0].isNull());
    QVector<int> toRemove;
    const QSet<int> allTimes = channel->allKeyframeTimes();
    for (int t : allTimes) {
        if (t >= startFrame && t <= endFrame) {
            if (t == 0 && willOverwriteZero) continue;
            toRemove.append(t);
        }
    }
    std::sort(toRemove.begin(), toRemove.end());
    for (int t : toRemove) {
        channel->removeKeyframe(t, parentCmd);
    }

    // Write back minimal keyframes (deduplicating consecutive identical keyframes = holds)
    KisKeyframeSP prevInserted;
    for (int i = 0; i < span; ++i) {
        KisKeyframeSP kf = exposures[i];
        if (!kf) continue;
        if (i == 0 || kf != prevInserted) {
            channel->insertKeyframe(startFrame + i, kf, parentCmd);
            prevInserted = kf;
        }
    }

    if (trailingHold && !hasKeyAtEndPlus1 && trailingHold != prevInserted) {
        channel->insertKeyframe(endFrame + 1, trailingHold, parentCmd);
    }

    return true;
}

bool swingFrames(KisRasterKeyframeChannel *channel,
                 int startFrame,
                 int endFrame,
                 KUndo2Command *parentCmd)
{
    if (!channel || startFrame < 0 || endFrame <= startFrame) {
        return false;
    }

    // Build run-length encoded list of (keyframe, duration) across [startFrame, endFrame]
    struct Run {
        KisKeyframeSP kf;
        int duration = 0;
    };
    QVector<Run> runs;
    for (int t = startFrame; t <= endFrame; ++t) {
        KisKeyframeSP kf = channel->activeKeyframeAt(t);
        if (!kf) continue;
        if (!runs.isEmpty() && runs.last().kf == kf) {
            runs.last().duration++;
        } else {
            runs.append({kf, 1});
        }
    }

    // Need at least 2 distinct drawings to swing back (interior return avoids doubling endpoints)
    if (runs.size() < 2) {
        return false;
    }

    // Compute return runs: if >= 3 drawings, mirror interior [n-2 .. 1]; if 2 drawings, mirror [0]
    QVector<Run> returnRuns;
    if (runs.size() >= 3) {
        for (int i = runs.size() - 2; i >= 1; --i) {
            returnRuns.append(runs[i]);
        }
    } else {
        returnRuns.append(runs[0]);
    }

    int returnLen = 0;
    for (const Run &r : returnRuns) {
        returnLen += r.duration;
    }
    if (returnLen <= 0) return false;

    shiftTrailingKeyframes(channel, endFrame, returnLen, parentCmd);

    int cursor = endFrame + 1;
    for (const Run &r : returnRuns) {
        channel->insertKeyframe(cursor, r.kf, parentCmd);
        cursor += r.duration;
    }

    return true;
}

bool cycleFrames(KisRasterKeyframeChannel *channel,
                 int startFrame,
                 int endFrame,
                 int repeatCount,
                 KUndo2Command *parentCmd)
{
    if (!channel || startFrame < 0 || endFrame < startFrame || repeatCount < 1) {
        return false;
    }

    const int span = endFrame - startFrame + 1;
    QVector<QPair<int, KisKeyframeSP>> pattern;
    KisKeyframeSP prev;
    for (int i = 0; i < span; ++i) {
        KisKeyframeSP kf = channel->activeKeyframeAt(startFrame + i);
        if (!kf) continue;
        if (i == 0 || kf != prev) {
            pattern.append({i, kf});
            prev = kf;
        }
    }
    if (pattern.isEmpty()) {
        return false;
    }

    const int totalAdded = span * repeatCount;
    shiftTrailingKeyframes(channel, endFrame, totalAdded, parentCmd);

    for (int rep = 0; rep < repeatCount; ++rep) {
        const int base = endFrame + 1 + rep * span;
        for (const auto &entry : pattern) {
            channel->insertKeyframe(base + entry.first, entry.second, parentCmd);
        }
    }

    return true;
}

void runReframeOnStep(KisImageSP image,
                      KisNodeSP node,
                      int startFrame,
                      int endFrame,
                      int step)
{
    if (!image || !rasterChannelForNode(node)) return;
    KUndo2Command *cmd = new KisCommandUtils::LambdaCommand(
        kundo2_i18n("Xsheet: Reframe on %1s", step),
        [node, startFrame, endFrame, step]() -> KUndo2Command * {
            KisRasterKeyframeChannel *ch = rasterChannelForNode(node);
            if (!ch) return nullptr;
            KUndo2Command *parent = new KUndo2Command();
            reframeOnStep(ch, startFrame, endFrame, step, parent);
            return parent;
        });
    KisProcessingApplicator::runSingleCommandStroke(image, cmd,
                                                    KisStrokeJobData::BARRIER,
                                                    KisStrokeJobData::EXCLUSIVE);
}

void runReverseFrames(KisImageSP image,
                      KisNodeSP node,
                      int startFrame,
                      int endFrame)
{
    if (!image || !rasterChannelForNode(node)) return;
    KUndo2Command *cmd = new KisCommandUtils::LambdaCommand(
        kundo2_i18n("Xsheet: Reverse Frames"),
        [node, startFrame, endFrame]() -> KUndo2Command * {
            KisRasterKeyframeChannel *ch = rasterChannelForNode(node);
            if (!ch) return nullptr;
            KUndo2Command *parent = new KUndo2Command();
            reverseFrames(ch, startFrame, endFrame, parent);
            return parent;
        });
    KisProcessingApplicator::runSingleCommandStroke(image, cmd,
                                                    KisStrokeJobData::BARRIER,
                                                    KisStrokeJobData::EXCLUSIVE);
}

void runSwingFrames(KisImageSP image,
                    KisNodeSP node,
                    int startFrame,
                    int endFrame)
{
    if (!image || !rasterChannelForNode(node)) return;
    KUndo2Command *cmd = new KisCommandUtils::LambdaCommand(
        kundo2_i18n("Xsheet: Swing (Ping-Pong) Frames"),
        [node, startFrame, endFrame]() -> KUndo2Command * {
            KisRasterKeyframeChannel *ch = rasterChannelForNode(node);
            if (!ch) return nullptr;
            KUndo2Command *parent = new KUndo2Command();
            swingFrames(ch, startFrame, endFrame, parent);
            return parent;
        });
    KisProcessingApplicator::runSingleCommandStroke(image, cmd,
                                                    KisStrokeJobData::BARRIER,
                                                    KisStrokeJobData::EXCLUSIVE);
}

void runCycleFrames(KisImageSP image,
                    KisNodeSP node,
                    int startFrame,
                    int endFrame,
                    int repeatCount)
{
    if (!image || !rasterChannelForNode(node) || repeatCount < 1) return;
    KUndo2Command *cmd = new KisCommandUtils::LambdaCommand(
        kundo2_i18np("Xsheet: Cycle Frames (+1 repeat)", "Xsheet: Cycle Frames (+%1 repeats)", repeatCount),
        [node, startFrame, endFrame, repeatCount]() -> KUndo2Command * {
            KisRasterKeyframeChannel *ch = rasterChannelForNode(node);
            if (!ch) return nullptr;
            KUndo2Command *parent = new KUndo2Command();
            cycleFrames(ch, startFrame, endFrame, repeatCount, parent);
            return parent;
        });
    KisProcessingApplicator::runSingleCommandStroke(image, cmd,
                                                    KisStrokeJobData::BARRIER,
                                                    KisStrokeJobData::EXCLUSIVE);
}

} // namespace KisXsheetTimingOps
