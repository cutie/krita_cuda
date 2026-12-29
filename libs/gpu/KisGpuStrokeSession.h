/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_GPU_STROKE_SESSION_H
#define KIS_GPU_STROKE_SESSION_H

#include "kritagpu_export.h"
#include "KisGpuBlendKernels.h"
#include "KisGpuTileCache.h"

#include <QBitArray>
#include <QPointF>
#include <QRect>
#include <QString>
#include <QVector>
#include <functional>
#include <memory>

#include <kis_types.h>

class KoColor;
class KUndo2Command;
class KisBrush;
typedef QSharedPointer<KisBrush> KisBrushSP;
class KisDabShape;
class KisPaintInformation;
class KisTransaction;

/**
 * Coordinates VRAM-resident brush stamping, multi-layer blend-mode compositing,
 * zero-copy OpenGL canvas presentation, and stroke-end Undo/CPU coherency for
 * an active Krita painting stroke.
 */
class KRITAGPU_EXPORT KisGpuStrokeSession
{
public:
    KisGpuStrokeSession();
    ~KisGpuStrokeSession();

    KisGpuStrokeSession(const KisGpuStrokeSession &) = delete;
    KisGpuStrokeSession &operator=(const KisGpuStrokeSession &) = delete;

    /// Fast O(1) atomic check: returns true if at least one GPU stroke session is currently active.
    static bool hasActiveSessions();

    /// Testing hook: temporarily force CPU stroke fallback for A/B pixel-equivalence benchmarks & tests.
    static void setForceDisabledForTesting(bool disabled);
    static bool isForceDisabledForTesting();

    /// Lookup active GPU stroke session owning @p targetDevice (either temporaryTarget in Wash mode or paintDevice in Build-up).
    static KisGpuStrokeSession *forTargetDevice(const KisPaintDevice *targetDevice);
    /// Lookup active GPU stroke session owning @p maskDevice (Masked/Dual Brush secondary mask device).
    static KisGpuStrokeSession *forMaskTargetDevice(const KisPaintDevice *maskDevice);

    /// Returns the VRAM projection mirror if @p image currently has an authoritative GPU projection covering @p rect.
    static const KisGpuLayerMirror *validProjectionMirror(KisImageSP image, const QRect &rect);

    /// Run @p fn while holding the image residency mutex if @p image currently has an authoritative GPU projection covering @p rect.
    /// Prevents concurrent worker-thread GPU stack merges from clearing/modifying the projection mid-present.
    static bool withValidProjectionMirror(KisImageSP image,
                                          const QRect &rect,
                                          const std::function<bool(const KisGpuLayerMirror &)> &fn);

    /// Map a Krita KoCompositeOp ID string to KisCuda::GpuBlendMode (or BlendUnsupported).
    static KisCuda::GpuBlendMode mapBlendMode(const QString &compositeOpId);

    /// Fast pre-check (ignoring LoD) to decide whether a stroke should bypass CPU Instant Preview (LoD) and run directly on GPU at full resolution.
    static bool canAccelerateStroke(KisImageSP image, KisNodeSP targetNode, const QString &paintOpId,
                                    const QString &strokeCompositeOp = QString());

    /// Fast pre-check (ignoring LoD) to decide whether interactive Ctrl+T Transform Preview can run 100% in VRAM at full resolution.
    static bool canAccelerateTransform(KisImageSP image, KisNodeSP targetNode);

    /**
     * Start a zero-readback VRAM-authoritative live preview session for the Transform Tool (Ctrl+T).
     * @p srcDevice is the unmodified source pixels (cached portion of the layer or selection cutout).
     * Target layer's paintDevice is treated as the stationary base underneath the transformed pixels
     * (empty for whole-layer transforms, or unselected background pixels for selection cutouts).
     */
    static std::shared_ptr<KisGpuStrokeSession> tryBeginTransformPreview(KisImageSP image,
                                                                         KisNodeSP targetNode,
                                                                         KisPaintDeviceSP srcDevice);

    /// Update live GPU transform preview with a projective/affine matrix (Free Transform / Perspective).
    bool updateTransformProjective(const QTransform &forwardTransform,
                                   bool nearestNeighbor,
                                   QRect *outDirtyRect);

    /// Update live GPU transform preview with MLS Warp (0=Affine, 1=Rigid, 2=Similitude).
    bool updateTransformWarp(int warpType,
                             const QVector<QPointF> &origPoints,
                             const QVector<QPointF> &transfPoints,
                             qreal alpha,
                             QRect *outDirtyRect);

    /// End live GPU transform preview, releasing temporary VRAM tiles and restoring CPU/normal authority.
    void endTransformPreview(bool invalidateProjection = true);

    /**
     * Attempt to activate a VRAM-authoritative GPU stroke for @p targetNode on @p image.
     * Returns nullptr cleanly when any unsupported feature (filter/transform masks, layer styles,
     * clone layers, non-RGBA space, LoD > 0) requires Krita's stock CPU pipeline.
     */
    static std::shared_ptr<KisGpuStrokeSession> tryBeginStroke(KisImageSP image,
                                                               KisNodeSP targetNode,
                                                               KisPaintDeviceSP targetDevice,
                                                               KisSelectionSP activeSelection,
                                                               bool hasIndirectPainting,
                                                               const QString &indirectCompositeOp,
                                                               const QString &strokeCompositeOp,
                                                               qreal strokeOpacity,
                                                               const QBitArray &channelLockFlags,
                                                               const QString &paintOpId,
                                                               KisPaintDeviceSP maskTargetDevice = nullptr,
                                                               const QString &maskingCompositeOp = QString());

    bool isActive() const;
    KisImageSP image() const;
    bool matchesTargetNode(const KisNode *node) const;

    struct GpuPatternTextureInput {
        KisPaintDeviceSP maskDev;
        QRect maskBounds;
        int offsetX = 0;
        int offsetY = 0;
        QString modeId;
        float strength = 1.0f;
        bool softTexturing = false;
    };

    /**
     * Pure-GPU KisBrushOp dab stamp (supports KisAutoBrush circle/rect/gauss/soft-curve
     * AND predefined .gbr/.png/.svg/.abr/.gih brush tips, pattern texture, dab mirror,
     * masked/dual brush, and H/V canvas symmetry mirroring).
     */
    bool stampBrushDab(const KisBrushSP &brush,
                       const KoColor &paintColor,
                       const QPointF &cursorPos,
                       const KisDabShape &shape,
                       const KisPaintInformation &info,
                       qreal softnessFactor,
                       qreal lightnessStrength,
                       qreal dabOpacity,
                       qreal dabFlow,
                       qreal sharpnessThreshold,
                       bool mirrorHoriz,
                       bool mirrorVert,
                       const QPointF &axesCenter,
                       QRect *outDirtyRect,
                       bool isMaskingBrush = false,
                       bool dabFlipH = false,
                       bool dabFlipV = false,
                       const GpuPatternTextureInput *patternTex = nullptr);

    /**
     * Pure-GPU Color Smudge dab (Smearing & Dulling + Color Rate + persistent VRAM carry buffer).
     */
    bool stampColorSmudgeDab(const KisBrushSP &brush,
                             const QPointF &lastCenterPos,
                             const QPointF &newCenterPos,
                             const KisDabShape &shape,
                             const KisPaintInformation &info,
                             const KoColor &paintColor,
                             qreal opacity,
                             qreal smudgeRate,
                             qreal colorRate,
                             bool isDullingMode,
                             bool smearAlpha,
                             bool useOverlayMode,
                             QRect *outDirtyRect,
                             bool dabFlipH = false,
                             bool dabFlipV = false,
                             qreal smudgeRadiusPortion = 0.0,
                             bool crispEdge = false);

    /**
     * Universal GPU dab upload + composite for any Krita PaintOp writing via KisPainter::bltFixed / bitBlt.
     */
    bool stampUploadedDab(const KoColorSpace *srcColorSpace,
                          const uint8_t *hostPixels,
                          int rowStrideBytes,
                          const uint8_t *hostMaskU8,
                          int maskRowStrideBytes,
                          const QRect &dstRect,
                          qreal dabOpacity,
                          qreal dabFlow,
                          qreal averageOpacity,
                          const QString &compositeOpOverride = QString());

    /// Ensure all macro-tiles intersecting @p rect are composited into the VRAM image projection.
    bool ensureProjectionComposited(const QRect &rect);

    /**
     * Commit GPU-modified pixels back to CPU KisPaintDevices (recording exact KisTransaction undo
     * tiles for both Wash and Build-up modes, and syncing image->projection()) and end the session.
     */
    void commitStrokeToCpu(KisTransaction *existingTransaction, KUndo2Command *parentCommand);

    /// Discard uncommitted GPU stroke edits and restore CPU authority.
    void cancelStroke();

private:
    struct Private;
    Private *const m_d;
};

#endif // KIS_GPU_STROKE_SESSION_H
