/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_GPU_MERGE_HOOK_H
#define KIS_GPU_MERGE_HOOK_H

#include <QBitArray>
#include <QPointF>
#include <QRect>
#include <QString>
#include <QTransform>
#include <cstdint>
#include "kis_types.h"
#include "kritaimage_export.h"

class KoColorSpace;
class KisConvolutionKernel;

struct KRITAIMAGE_EXPORT KisGpuMergeCallbacks {
    bool (*tryFastMerge)(KisImage *image, KisNode *startNode, const QRect &changeRect, int lod) = nullptr;
    void (*flushImageBarrier)(KisImage *image, bool invalidateGpu) = nullptr;
    void (*invalidateProjectionRect)(KisImage *image, const QRect &rect) = nullptr;
    void (*notifyImageDestroyed)(KisImage *image) = nullptr;
    void (*notifyDeviceDestroyed)(const KisPaintDevice *device) = nullptr;
    bool (*isGpuStrokeActive)() = nullptr;
    bool (*isGpuTargetDevice)(const KisPaintDevice *targetDevice) = nullptr;
    bool (*tryStampDab)(KisPaintDevice *targetDevice,
                        const KoColorSpace *srcColorSpace,
                        const uint8_t *hostPixels,
                        int rowStrideBytes,
                        const uint8_t *hostMaskU8,
                        int maskRowStrideBytes,
                        const QRect &dstRect,
                        float opacity,
                        float flow,
                        float averageOpacity,
                        const QString &compositeOpId) = nullptr;
    bool (*tryApplyGaussianBlur)(KisPaintDevice *device,
                                 const QRect &rect,
                                 qreal xRadius,
                                 qreal yRadius,
                                 const QBitArray &channelFlags) = nullptr;
    bool (*tryApplyDilateOrErodeU8)(KisPaintDevice *device,
                                    const QRect &rect,
                                    qreal radius,
                                    bool erode) = nullptr;
    bool (*tryApplyColorFilter)(KisPaintDevice *device,
                                const QRect &rect,
                                const QString &filterId,
                                const KisFilterConfiguration *config) = nullptr;
    bool (*tryApplyMotionBlur)(KisPaintDevice *device,
                               const QRect &rect,
                               qreal angleDegrees,
                               qreal lengthPx,
                               const QBitArray &channelFlags) = nullptr;
    bool (*tryApplyConvolution2D)(KisPaintDevice *src,
                                  KisPaintDevice *dst,
                                  const QPoint &srcPos,
                                  const QPoint &dstPos,
                                  const QSize &areaSize,
                                  const KisConvolutionKernel *kernel,
                                  const QBitArray &channelFlags) = nullptr;
    bool (*tryApplyPixelize)(KisPaintDevice *device,
                             const QRect &applyRect,
                             int cellW,
                             int cellH) = nullptr;
    bool (*tryApplyGradientMap)(KisPaintDevice *device,
                                const QRect &applyRect,
                                const float *rgbaLut256x4,
                                bool nearest) = nullptr;
    bool (*tryApplyGradientFill)(KisPaintDevice *device,
                                 const QRect &applyRect,
                                 const QPointF &start,
                                 const QPointF &end,
                                 int shape,
                                 int repeat,
                                 bool reverse,
                                 bool copyMode,
                                 float opacity,
                                 const float *rgbaLut1024x4) = nullptr;
    bool (*tryTransformDeviceProjective)(KisPaintDevice *srcDevice,
                                         KisPaintDevice *dstDevice,
                                         const QTransform &forwardTransform,
                                         const QRect &cropBounds,
                                         bool nearestNeighbor) = nullptr;
    bool (*tryApplyRandomNoise)(KisPaintDevice *device,
                                const QRect &applyRect,
                                int level,
                                int opacity,
                                bool grayscale,
                                uint64_t seedThreshold,
                                uint64_t seedRed,
                                uint64_t seedGreen,
                                uint64_t seedBlue) = nullptr;
    bool (*tryApplyWave)(KisPaintDevice *device,
                         const QRect &applyRect,
                         int hWavelength,
                         int hShift,
                         int hAmplitude,
                         int hShape,
                         int vWavelength,
                         int vShift,
                         int vAmplitude,
                         int vShape) = nullptr;
    bool (*tryApplyOilPaint)(KisPaintDevice *device,
                             const QRect &applyRect,
                             int brushSize,
                             int smoothness) = nullptr;
    bool (*tryComputeHistogram)(KisPaintDevice *device,
                                const QRect &bounds,
                                int mode,
                                bool skipTransparent,
                                float viewFrom,
                                float viewWidth,
                                uint32_t *outBins,
                                uint32_t *outLeft,
                                uint32_t *outRight,
                                int32_t *outTotalCount) = nullptr;
    bool (*isFloodSourceCached)(KisPaintDevice *srcDevice,
                                const QRect &boundingRect) = nullptr;
    bool (*tryFloodFill)(KisPaintDevice *srcDevice,
                         KisPaintDevice *outSelection,
                         KisPaintDevice *dstFillDevice,
                         const QPoint &startPoint,
                         const QRect &boundingRect,
                         int threshold,
                         int softness,
                         bool untilColor,
                         const float refRgba4[4],
                         const float fillRgba4[4],
                         float opacity,
                         bool copyMode,
                         QRect *outFillExtent,
                         const QBitArray *channelFlags,              // nullptr/empty = all channels
                         const quint8 *refPixel,                     // reference colour in the source's colour space
                         int growPx,
                         int featherPx) = nullptr;
};

namespace KisGpuMergeHook
{
KRITAIMAGE_EXPORT void registerCallbacks(const KisGpuMergeCallbacks &callbacks);
KRITAIMAGE_EXPORT bool tryFastMerge(KisImage *image, KisNode *startNode, const QRect &changeRect, int lod);
KRITAIMAGE_EXPORT void flushImageBarrier(KisImage *image, bool invalidateGpu = true);
KRITAIMAGE_EXPORT void invalidateProjectionRect(KisImage *image, const QRect &rect);
KRITAIMAGE_EXPORT void notifyImageDestroyed(KisImage *image);
KRITAIMAGE_EXPORT void notifyDeviceDestroyed(const KisPaintDevice *device);
KRITAIMAGE_EXPORT bool isGpuStrokeActive();
KRITAIMAGE_EXPORT bool isGpuTargetDevice(const KisPaintDevice *targetDevice);
KRITAIMAGE_EXPORT bool tryStampDab(KisPaintDevice *targetDevice,
                                   const KoColorSpace *srcColorSpace,
                                   const uint8_t *hostPixels,
                                   int rowStrideBytes,
                                   const uint8_t *hostMaskU8,
                                   int maskRowStrideBytes,
                                   const QRect &dstRect,
                                   float opacity,
                                   float flow,
                                   float averageOpacity,
                                   const QString &compositeOpId);
KRITAIMAGE_EXPORT bool tryApplyGaussianBlur(KisPaintDevice *device,
                                            const QRect &rect,
                                            qreal xRadius,
                                            qreal yRadius,
                                            const QBitArray &channelFlags);
KRITAIMAGE_EXPORT bool tryApplyDilateOrErodeU8(KisPaintDevice *device,
                                               const QRect &rect,
                                               qreal radius,
                                               bool erode);
KRITAIMAGE_EXPORT bool tryApplyColorFilter(KisPaintDevice *device,
                                           const QRect &rect,
                                           const QString &filterId,
                                           const KisFilterConfiguration *config);
KRITAIMAGE_EXPORT bool tryApplyMotionBlur(KisPaintDevice *device,
                                          const QRect &rect,
                                          qreal angleDegrees,
                                          qreal lengthPx,
                                          const QBitArray &channelFlags);
KRITAIMAGE_EXPORT bool tryApplyConvolution2D(KisPaintDevice *src,
                                             KisPaintDevice *dst,
                                             const QPoint &srcPos,
                                             const QPoint &dstPos,
                                             const QSize &areaSize,
                                             const KisConvolutionKernel *kernel,
                                             const QBitArray &channelFlags);
KRITAIMAGE_EXPORT bool tryApplyPixelize(KisPaintDevice *device,
                                        const QRect &applyRect,
                                        int cellW,
                                        int cellH);
KRITAIMAGE_EXPORT bool tryApplyGradientMap(KisPaintDevice *device,
                                           const QRect &applyRect,
                                           const float *rgbaLut256x4,
                                           bool nearest);
KRITAIMAGE_EXPORT bool tryApplyGradientFill(KisPaintDevice *device,
                                            const QRect &applyRect,
                                            const QPointF &start,
                                            const QPointF &end,
                                            int shape,
                                            int repeat,
                                            bool reverse,
                                            bool copyMode,
                                            float opacity,
                                            const float *rgbaLut1024x4);
KRITAIMAGE_EXPORT bool tryTransformDeviceProjective(KisPaintDevice *srcDevice,
                                                    KisPaintDevice *dstDevice,
                                                    const QTransform &forwardTransform,
                                                    const QRect &cropBounds,
                                                    bool nearestNeighbor);
KRITAIMAGE_EXPORT bool tryApplyRandomNoise(KisPaintDevice *device,
                                           const QRect &applyRect,
                                           int level,
                                           int opacity,
                                           bool grayscale,
                                           uint64_t seedThreshold,
                                           uint64_t seedRed,
                                           uint64_t seedGreen,
                                           uint64_t seedBlue);
KRITAIMAGE_EXPORT bool tryApplyWave(KisPaintDevice *device,
                                    const QRect &applyRect,
                                    int hWavelength,
                                    int hShift,
                                    int hAmplitude,
                                    int hShape,
                                    int vWavelength,
                                    int vShift,
                                    int vAmplitude,
                                    int vShape);
KRITAIMAGE_EXPORT bool tryApplyOilPaint(KisPaintDevice *device,
                                        const QRect &applyRect,
                                        int brushSize,
                                        int smoothness);
KRITAIMAGE_EXPORT bool tryComputeHistogram(KisPaintDevice *device,
                                           const QRect &bounds,
                                           int mode,
                                           bool skipTransparent,
                                           float viewFrom,
                                           float viewWidth,
                                           uint32_t *outBins,
                                           uint32_t *outLeft,
                                           uint32_t *outRight,
                                           int32_t *outTotalCount);
/// Whether a GPU flood fill is installed (it may still decline a given fill).
KRITAIMAGE_EXPORT bool hasFloodFill();
KRITAIMAGE_EXPORT bool isFloodSourceCached(KisPaintDevice *srcDevice, const QRect &boundingRect);
KRITAIMAGE_EXPORT bool tryFloodFill(KisPaintDevice *srcDevice,
                                    KisPaintDevice *outSelection,
                                    KisPaintDevice *dstFillDevice,
                                    const QPoint &startPoint,
                                    const QRect &boundingRect,
                                    int threshold,
                                    int softness,
                                    bool untilColor,
                                    const float refRgba4[4],
                                    const float fillRgba4[4],
                                    float opacity,
                                    bool copyMode,
                                    QRect *outFillExtent,
                                    const QBitArray *channelFlags = nullptr,
                                    const quint8 *refPixel = nullptr,
                                    int growPx = 0,
                                    int featherPx = 0);
} // namespace KisGpuMergeHook

#endif // KIS_GPU_MERGE_HOOK_H
