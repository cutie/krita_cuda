/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_GPU_IMAGE_OPS_H
#define KIS_GPU_IMAGE_OPS_H

#include "kritagpu_export.h"

#include <QBitArray>
#include <QRect>
#include <QTransform>
#include <kis_types.h>

class KRITAGPU_EXPORT KisGpuImageOps
{
public:
    /**
     * CUDA-accelerated projective transform (Free Transform, Scale, Rotate, Shear, 4-Point Perspective).
     * Caches srcDevice in VRAM keyed by (device ptr, sequenceNumber) so interactive dragging does zero re-uploads.
     * Returns true on success, false to fall back to CPU KisTransformWorker.
     */
    static bool transformDeviceProjective(KisPaintDeviceSP srcDevice,
                                          KisPaintDeviceSP dstDevice,
                                          const QTransform &forwardTransform,
                                          const QRect &cropBounds,
                                          bool nearestNeighbor);

    /**
     * CUDA-accelerated Moving Least Squares (MLS) Warp Transform (Affine, Rigid, Similitude).
     * Reuses the same VRAM source-texture cache as projective transforms for interactive dragging.
     */
    static bool transformDeviceWarp(KisPaintDeviceSP srcDevice,
                                    KisPaintDeviceSP dstDevice,
                                    int warpType, // 0=Affine, 1=Rigid, 2=Similitude
                                    const QVector<QPointF> &origPoints,
                                    const QVector<QPointF> &transfPoints,
                                    qreal alpha,
                                    const QRect &cropBounds);

    /**
     * CUDA-accelerated 2-pass separable Gaussian blur for RGBA8/16/16F/32F and Alpha8 devices.
     * Accelerates Gaussian Blur filter, Filter Layers/Masks, Unsharp Mask, Selection Feather, and Layer Styles.
     */
    static bool applyGaussianBlur(KisPaintDeviceSP device,
                                  const QRect &rect,
                                  qreal xRadius,
                                  qreal yRadius,
                                  const QBitArray &channelFlags);

    /**
     * CUDA-accelerated circular disc dilate/erode for 1-byte U8 alpha/selection devices.
     * Accelerates Layer Styles (Stroke, Drop Shadow Spread, Inner Shadow Choke, Outer/Inner Glow, Bevel).
     */
    static bool applyDilateOrErodeU8(KisPaintDeviceSP device,
                                      const QRect &rect,
                                      qreal radius,
                                      bool erode);

    /**
     * CUDA-accelerated color adjustment filters (HSV/HSL/HSI/HSY, Invert, Desaturate, Color Balance, Threshold).
     * Accelerates both Filter dialogs and live Filter Layers/Masks.
     */
    static bool applyColorFilter(KisPaintDeviceSP device,
                                 const QRect &rect,
                                 const QString &filterId,
                                 const KisFilterConfigurationSP config);

    /**
     * CUDA-accelerated 1D directional Motion Blur (O(L) line integral instead of O(L^2) 2D convolution).
     */
    static bool applyMotionBlur(KisPaintDeviceSP device,
                                const QRect &rect,
                                qreal angleDegrees,
                                qreal lengthPx,
                                const QBitArray &channelFlags);

    /**
     * CUDA-accelerated general 2D spatial convolution (up to 15x15 odd kernels).
     * Accelerates Sharpen, Mean Removal, Emboss, Edge Detection (Sobel/Prewitt), Simple Blur, etc.
     */
    static bool applyConvolution2D(KisPaintDeviceSP src,
                                   KisPaintDeviceSP dst,
                                   const QPoint &srcPos,
                                   const QPoint &dstPos,
                                   const QSize &areaSize,
                                   const KisConvolutionKernel *kernel,
                                   const QBitArray &channelFlags);

    /**
     * Returns true if @p filterId has a CUDA GPU implementation so KisFilterStrokeStrategy
     * dispatches a single full-rect GPU pass instead of splitting into dozens of tiny CPU patches.
     */
    static bool isGpuAcceleratedFilter(const QString &filterId);

    /**
     * CUDA-accelerated Pixelize block-averaging filter.
     */
    static bool applyPixelize(KisPaintDeviceSP device,
                              const QRect &applyRect,
                              int cellW,
                              int cellH);

    /**
     * CUDA-accelerated Gradient Map filter (256-entry float4 RGBA LUT).
     */
    static bool applyGradientMap(KisPaintDeviceSP device,
                                 const QRect &applyRect,
                                 const float *rgbaLut256x4,
                                 bool nearest);

    /**
     * CUDA-accelerated Gradient Fill (Linear, BiLinear, Radial, Square, Conical, ConicalSymmetric).
     */
    static bool applyGradientFill(KisPaintDeviceSP device,
                                  const QRect &applyRect,
                                  const QPointF &start,
                                  const QPointF &end,
                                  int shape,
                                  int repeat,
                                  bool reverse,
                                  bool copyMode,
                                  float opacity,
                                  const float *rgbaLut1024x4);

    /**
     * CUDA-accelerated Random Noise filter.
     */
    static bool applyRandomNoise(KisPaintDeviceSP device,
                                 const QRect &applyRect,
                                 int level,
                                 int opacity,
                                 bool grayscale,
                                 uint64_t seedThreshold,
                                 uint64_t seedRed,
                                 uint64_t seedGreen,
                                 uint64_t seedBlue);

    /**
     * CUDA-accelerated Wave distortion filter (Sinusoidal & Triangle, horizontal + vertical).
     */
    static bool applyWave(KisPaintDeviceSP device,
                          const QRect &applyRect,
                          int hWavelength,
                          int hShift,
                          int hAmplitude,
                          int hShape,
                          int vWavelength,
                          int vShift,
                          int vAmplitude,
                          int vShape);

    /**
     * CUDA-accelerated Oil Paint filter (shared-memory 2-pass intensity-histogram filter).
     */
    static bool applyOilPaint(KisPaintDeviceSP device,
                              const QRect &applyRect,
                              int brushSize,
                              int smoothness);

    /**
     * CUDA-accelerated 256-bin shared-memory histogram for RGBA8/16/16F/32F.
     * mode: 0 = native 4ch (internal channel order), 1 = Generic RGB (3ch), 2 = Generic CIE Lab (3ch).
     */
    static bool computeHistogram(KisPaintDeviceSP device,
                                 const QRect &bounds,
                                 int mode,
                                 bool skipTransparent,
                                 float viewFrom,
                                 float viewWidth,
                                 uint32_t *outBins,
                                 uint32_t *outLeft,
                                 uint32_t *outRight,
                                 int32_t *outTotalCount);

    /**
     * Returns true if @p srcDevice at @p boundingRect is already resident and up-to-date
     * in the GPU flood-fill source cache (so GPU flood fill has zero source-read overhead).
     */
    static bool isFloodSourceCached(KisPaintDeviceSP srcDevice, const QRect &boundingRect);

    /**
     * CUDA-accelerated Flood Fill into an Alpha8 selection device (and optional direct color composite).
     * If @p dstFillDevice is non-null, composites @p fillRgba4 directly into @p dstFillDevice on GPU
     * (skipping CPU temporary fill device & bitBlt). Otherwise writes the Alpha8 mask into @p outSelection.
     * Optional @p growPx (>0 grow, <0 shrink) and @p featherPx (>0 Gaussian feather) run directly on
     * the GPU mask in VRAM before compositing or readback.
     */
    static bool floodFill(KisPaintDeviceSP srcDevice,
                          KisPaintDeviceSP outSelection,
                          KisPaintDeviceSP dstFillDevice,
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
                          int channelMask = 0x0F,
                          const quint8 *refPixel = nullptr,
                          int growPx = 0,
                          int featherPx = 0);

    /**
     * Acquire (or upload & cache) a premultiplied float4 CUDA texture object for @p srcDevice
     * together with its cached exactBounds (avoiding per-frame exactBounds() CPU scans during
     * live interactive transforms). Returns true on success (outTexObj == 0 if srcDevice is empty).
     */
    static bool acquireTransformSourceTex(KisPaintDeviceSP srcDevice,
                                          int cudaFmt,
                                          QRect *outSrcBounds,
                                          quint64 *outTexObj);

    /**
     * Evict any cached GPU textures / scratch references belonging to a destroyed KisPaintDevice.
     */
    static void notifyDeviceDestroyed(const KisPaintDevice *device);
};

#endif // KIS_GPU_IMAGE_OPS_H
