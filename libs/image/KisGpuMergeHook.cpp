/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisGpuMergeHook.h"

#include <atomic>

namespace
{
std::atomic<KisGpuMergeCallbacks *> s_callbacks{nullptr};
KisGpuMergeCallbacks s_storage{};
} // namespace

namespace KisGpuMergeHook
{

void registerCallbacks(const KisGpuMergeCallbacks &callbacks)
{
    s_storage = callbacks;
    s_callbacks.store(&s_storage, std::memory_order_release);
}

bool tryFastMerge(KisImage *image, KisNode *startNode, const QRect &changeRect, int lod)
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    if (!cb || !cb->tryFastMerge || !image || !startNode) {
        return false;
    }
    return cb->tryFastMerge(image, startNode, changeRect, lod);
}

void flushImageBarrier(KisImage *image, bool invalidateGpu)
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    if (cb && cb->flushImageBarrier && image) {
        cb->flushImageBarrier(image, invalidateGpu);
    }
}

void invalidateProjectionRect(KisImage *image, const QRect &rect)
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    if (cb && cb->invalidateProjectionRect && image && !rect.isEmpty()) {
        cb->invalidateProjectionRect(image, rect);
    }
}

void notifyImageDestroyed(KisImage *image)
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    if (cb && cb->notifyImageDestroyed && image) {
        cb->notifyImageDestroyed(image);
    }
}

void notifyDeviceDestroyed(const KisPaintDevice *device)
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    if (cb && cb->notifyDeviceDestroyed && device) {
        cb->notifyDeviceDestroyed(device);
    }
}

bool isGpuStrokeActive()
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    return cb && cb->isGpuStrokeActive && cb->isGpuStrokeActive();
}

bool isGpuTargetDevice(const KisPaintDevice *targetDevice)
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    if (!cb || !cb->isGpuTargetDevice || !targetDevice) {
        return false;
    }
    return cb->isGpuTargetDevice(targetDevice);
}

bool tryStampDab(KisPaintDevice *targetDevice,
                 const KoColorSpace *srcColorSpace,
                 const uint8_t *hostPixels,
                 int rowStrideBytes,
                 const uint8_t *hostMaskU8,
                 int maskRowStrideBytes,
                 const QRect &dstRect,
                 float opacity,
                 float flow,
                 float averageOpacity,
                 const QString &compositeOpId)
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    if (!cb || !cb->tryStampDab || !targetDevice || !srcColorSpace || !hostPixels) {
        return false;
    }
    return cb->tryStampDab(targetDevice,
                           srcColorSpace,
                           hostPixels,
                           rowStrideBytes,
                           hostMaskU8,
                           maskRowStrideBytes,
                           dstRect,
                           opacity,
                           flow,
                           averageOpacity,
                           compositeOpId);
}

bool tryApplyGaussianBlur(KisPaintDevice *device,
                          const QRect &rect,
                          qreal xRadius,
                          qreal yRadius,
                          const QBitArray &channelFlags)
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    if (!cb || !cb->tryApplyGaussianBlur || !device || rect.isEmpty()) {
        return false;
    }
    return cb->tryApplyGaussianBlur(device, rect, xRadius, yRadius, channelFlags);
}

bool tryApplyDilateOrErodeU8(KisPaintDevice *device,
                             const QRect &rect,
                             qreal radius,
                             bool erode)
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    if (!cb || !cb->tryApplyDilateOrErodeU8 || !device || rect.isEmpty()) {
        return false;
    }
    return cb->tryApplyDilateOrErodeU8(device, rect, radius, erode);
}

bool tryApplyColorFilter(KisPaintDevice *device,
                         const QRect &rect,
                         const QString &filterId,
                         const KisFilterConfiguration *config)
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    if (!cb || !cb->tryApplyColorFilter || !device || rect.isEmpty()) {
        return false;
    }
    return cb->tryApplyColorFilter(device, rect, filterId, config);
}

bool tryApplyMotionBlur(KisPaintDevice *device,
                        const QRect &rect,
                        qreal angleDegrees,
                        qreal lengthPx,
                        const QBitArray &channelFlags)
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    if (!cb || !cb->tryApplyMotionBlur || !device || rect.isEmpty()) {
        return false;
    }
    return cb->tryApplyMotionBlur(device, rect, angleDegrees, lengthPx, channelFlags);
}

bool tryApplyConvolution2D(KisPaintDevice *src,
                           KisPaintDevice *dst,
                           const QPoint &srcPos,
                           const QPoint &dstPos,
                           const QSize &areaSize,
                           const KisConvolutionKernel *kernel,
                           const QBitArray &channelFlags)
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    if (!cb || !cb->tryApplyConvolution2D || !src || !dst || !kernel || areaSize.isEmpty()) {
        return false;
    }
    return cb->tryApplyConvolution2D(src, dst, srcPos, dstPos, areaSize, kernel, channelFlags);
}

bool tryApplyPixelize(KisPaintDevice *device,
                      const QRect &applyRect,
                      int cellW,
                      int cellH)
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    if (!cb || !cb->tryApplyPixelize || !device || applyRect.isEmpty()) {
        return false;
    }
    return cb->tryApplyPixelize(device, applyRect, cellW, cellH);
}

bool tryApplyGradientMap(KisPaintDevice *device,
                         const QRect &applyRect,
                         const float *rgbaLut256x4,
                         bool nearest)
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    if (!cb || !cb->tryApplyGradientMap || !device || applyRect.isEmpty() || !rgbaLut256x4) {
        return false;
    }
    return cb->tryApplyGradientMap(device, applyRect, rgbaLut256x4, nearest);
}

bool tryApplyGradientFill(KisPaintDevice *device,
                          const QRect &applyRect,
                          const QPointF &start,
                          const QPointF &end,
                          int shape,
                          int repeat,
                          bool reverse,
                          bool copyMode,
                          float opacity,
                          const float *rgbaLut1024x4)
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    if (!cb || !cb->tryApplyGradientFill || !device || applyRect.isEmpty() || !rgbaLut1024x4) {
        return false;
    }
    return cb->tryApplyGradientFill(device, applyRect, start, end, shape, repeat, reverse, copyMode, opacity, rgbaLut1024x4);
}

bool tryTransformDeviceProjective(KisPaintDevice *srcDevice,
                                  KisPaintDevice *dstDevice,
                                  const QTransform &forwardTransform,
                                  const QRect &cropBounds,
                                  bool nearestNeighbor)
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    if (!cb || !cb->tryTransformDeviceProjective || !srcDevice || !dstDevice) {
        return false;
    }
    return cb->tryTransformDeviceProjective(srcDevice, dstDevice, forwardTransform, cropBounds, nearestNeighbor);
}

bool tryApplyRandomNoise(KisPaintDevice *device,
                         const QRect &applyRect,
                         int level,
                         int opacity,
                         bool grayscale,
                         uint64_t seedThreshold,
                         uint64_t seedRed,
                         uint64_t seedGreen,
                         uint64_t seedBlue)
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    if (!cb || !cb->tryApplyRandomNoise || !device || applyRect.isEmpty()) {
        return false;
    }
    return cb->tryApplyRandomNoise(device, applyRect, level, opacity, grayscale,
                                   seedThreshold, seedRed, seedGreen, seedBlue);
}

bool tryApplyWave(KisPaintDevice *device,
                  const QRect &applyRect,
                  int hWavelength,
                  int hShift,
                  int hAmplitude,
                  int hShape,
                  int vWavelength,
                  int vShift,
                  int vAmplitude,
                  int vShape)
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    if (!cb || !cb->tryApplyWave || !device || applyRect.isEmpty()) {
        return false;
    }
    return cb->tryApplyWave(device, applyRect, hWavelength, hShift, hAmplitude, hShape,
                            vWavelength, vShift, vAmplitude, vShape);
}

bool tryApplyOilPaint(KisPaintDevice *device,
                      const QRect &applyRect,
                      int brushSize,
                      int smoothness)
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    if (!cb || !cb->tryApplyOilPaint || !device || applyRect.isEmpty()) {
        return false;
    }
    return cb->tryApplyOilPaint(device, applyRect, brushSize, smoothness);
}

bool tryComputeHistogram(KisPaintDevice *device,
                         const QRect &bounds,
                         int mode,
                         bool skipTransparent,
                         float viewFrom,
                         float viewWidth,
                         uint32_t *outBins,
                         uint32_t *outLeft,
                         uint32_t *outRight,
                         int32_t *outTotalCount)
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    if (!cb || !cb->tryComputeHistogram || !device || bounds.isEmpty() || !outBins || !outLeft || !outRight || !outTotalCount) {
        return false;
    }
    return cb->tryComputeHistogram(device, bounds, mode, skipTransparent, viewFrom, viewWidth,
                                   outBins, outLeft, outRight, outTotalCount);
}

bool hasFloodFill()
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    return cb && cb->tryFloodFill;
}

bool isFloodSourceCached(KisPaintDevice *srcDevice, const QRect &boundingRect)
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    if (!cb || !cb->isFloodSourceCached || !srcDevice || boundingRect.isEmpty()) {
        return false;
    }
    return cb->isFloodSourceCached(srcDevice, boundingRect);
}

bool tryFloodFill(KisPaintDevice *srcDevice,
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
                  const QBitArray *channelFlags,
                  const quint8 *refPixel,
                  int growPx,
                  int featherPx)
{
    const KisGpuMergeCallbacks *cb = s_callbacks.load(std::memory_order_acquire);
    if (!cb || !cb->tryFloodFill || !srcDevice || (!outSelection && !dstFillDevice) || boundingRect.isEmpty() || !refRgba4 || !refPixel) {
        return false;
    }
    return cb->tryFloodFill(srcDevice, outSelection, dstFillDevice, startPoint, boundingRect,
                            threshold, softness, untilColor, refRgba4, fillRgba4, opacity, copyMode, outFillExtent,
                            channelFlags, refPixel, growPx, featherPx);
}

} // namespace KisGpuMergeHook
