/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_XSHEET_TIMING_OPS_H
#define KIS_XSHEET_TIMING_OPS_H

#include "kis_types.h"
#include "kritaimage_export.h"

class KisRasterKeyframeChannel;
class KUndo2Command;

/**
 * OpenToonz-style Xsheet exposure/timing operations operating purely on
 * Krita's stock KisRasterKeyframeChannel and cloned frames (100% stock .kra
 * compatible, zero pixel duplication, full undo/redo).
 */
namespace KisXsheetTimingOps
{

/// Low-level channel operations (execute immediately and append undo children to parentCmd).
/// Returns true if any keyframes were modified.
KRITAIMAGE_EXPORT bool reframeOnStep(KisRasterKeyframeChannel *channel,
                                     int startFrame,
                                     int endFrame,
                                     int step,
                                     KUndo2Command *parentCmd);

KRITAIMAGE_EXPORT bool reverseFrames(KisRasterKeyframeChannel *channel,
                                     int startFrame,
                                     int endFrame,
                                     KUndo2Command *parentCmd);

KRITAIMAGE_EXPORT bool swingFrames(KisRasterKeyframeChannel *channel,
                                   int startFrame,
                                   int endFrame,
                                   KUndo2Command *parentCmd);

KRITAIMAGE_EXPORT bool cycleFrames(KisRasterKeyframeChannel *channel,
                                   int startFrame,
                                   int endFrame,
                                   int repeatCount,
                                   KUndo2Command *parentCmd);

/// High-level image stroke wrappers (safe barrier-locked undoable execution).
KRITAIMAGE_EXPORT void runReframeOnStep(KisImageSP image,
                                        KisNodeSP node,
                                        int startFrame,
                                        int endFrame,
                                        int step);

KRITAIMAGE_EXPORT void runReverseFrames(KisImageSP image,
                                        KisNodeSP node,
                                        int startFrame,
                                        int endFrame);

KRITAIMAGE_EXPORT void runSwingFrames(KisImageSP image,
                                      KisNodeSP node,
                                      int startFrame,
                                      int endFrame);

KRITAIMAGE_EXPORT void runCycleFrames(KisImageSP image,
                                      KisNodeSP node,
                                      int startFrame,
                                      int endFrame,
                                      int repeatCount);

} // namespace KisXsheetTimingOps

#endif // KIS_XSHEET_TIMING_OPS_H
