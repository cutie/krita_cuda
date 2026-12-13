/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_GPU_TILE_CACHE_H
#define KIS_GPU_TILE_CACHE_H

#include "kritagpu_export.h"
#include "KisCudaKernels.h"

#include <QPair>
#include <QPointF>
#include <QRect>
#include <QVector>
#include <cstdint>
#include <future>
#include <kis_types.h>

class KoColor;
class KoColorSpace;

enum class KisGpuPixelFormat {
    Unsupported = 0,
    Alpha8,   // 1 B/px  (KisSelection / KisTransparencyMask)
    RGBA8,    // 4 B/px  (Krita BGRA8)
    RGBA16,   // 8 B/px  (Krita BGRA16)
    RGBA16F,  // 8 B/px  (Krita RGBA16F)
    RGBA32F,  // 16 B/px (Krita RGBA32F)
    GrayA8,   // 2 B/px
    GrayA16,  // 4 B/px
    CMYKA8,   // 5 B/px
    CMYKA16,  // 10 B/px
    LABA16,   // 8 B/px
};

enum class KisGpuTileState : uint8_t {
    CpuValid = 0, // KisTiledDataManager holds latest pixels
    GpuValid = 1, // VRAM holds latest pixels (needs async flush before CPU read)
    Synced   = 2, // Both CPU and VRAM hold identical pixels
};

KRITAGPU_EXPORT KisGpuPixelFormat kisGpuFormatFromColorSpace(const KoColorSpace *cs);
KRITAGPU_EXPORT int kisGpuBytesPerPixel(KisGpuPixelFormat fmt);

/**
 * Pooled VRAM slab allocator for 256x256 macro-tiles across GPU0 + NVLink GPU1.
 * Zero cudaMalloc calls during brush strokes.
 */
class KRITAGPU_EXPORT KisGpuSlabPool
{
public:
    static KisGpuSlabPool *instance();

    uint8_t *allocateTile(int bytesPerPixel);
    void freeTile(uint8_t *ptr, int bytesPerPixel);
    void freeTiles(const QVector<uint8_t *> &ptrs, int bytesPerPixel);
    size_t trimUnusedSlabs();
    size_t allocatedBytes() const;
    size_t usedBytes() const;

private:
    KisGpuSlabPool();
    ~KisGpuSlabPool();

    struct Private;
    Private *const m_d;
};

/**
 * Sparse 256x256 VRAM macro-tile mirror for a single KisPaintDevice (layer or projection),
 * with explicit CPU <-> GPU coherency tracking.
 */
class KRITAGPU_EXPORT KisGpuLayerMirror
{
public:
    explicit KisGpuLayerMirror(const KoColorSpace *colorSpace);
    ~KisGpuLayerMirror();

    KisGpuLayerMirror(const KisGpuLayerMirror &) = delete;
    KisGpuLayerMirror &operator=(const KisGpuLayerMirror &) = delete;

    KisGpuPixelFormat format() const;
    int bytesPerPixel() const;
    bool isSupported() const;

    // Upload any CpuValid macro-tiles intersecting rect from KisPaintDevice into VRAM.
    bool ensureGpuValid(KisPaintDeviceSP dev, const QRect &rect, cudaStream_t stream = nullptr);

    // Allocate empty/default-filled VRAM macro-tiles for an output-only projection plane.
    bool ensureAllocated(const QRect &rect, const uint8_t *defaultPixel = nullptr, cudaStream_t stream = nullptr);

    // Mark intersecting macro-tiles as modified on GPU (CPU copy now stale until flushed).
    void markGpuDirty(const QRect &rect);
    void markTilesGpuDirty(const QVector<QPair<int, int>> &coords);

    // Mark intersecting macro-tiles as modified on CPU (VRAM copy will re-upload on next ensureGpuValid).
    void invalidateFromCpu(const QRect &rect);
    void invalidateAllFromCpu();

    // Recycle all resident VRAM macro-tiles back to KisGpuSlabPool immediately (O(1) per tile).
    void releaseAllTiles();
    // Recycle only clean (non-GpuValid) macro-tiles back to KisGpuSlabPool; returns bytes freed.
    size_t releaseCleanTiles();
    size_t residentBytes() const;
    void touch(uint64_t stamp);
    uint64_t lastUsedStamp() const;

    // Track KisPaintDevice::sequenceNumber() so persistent mirrors stay hot in VRAM across strokes
    // and automatically invalidate when any CPU tool/undo mutates the KisPaintDevice.
    void syncSequenceNumber(KisPaintDeviceSP dev);
    void recordSequenceNumber(KisPaintDeviceSP dev);

    // Flush all GpuValid macro-tiles intersecting rect back into KisPaintDevice (clipped to rect).
    bool flushToCpu(KisPaintDeviceSP dev, const QRect &rect, cudaStream_t stream = nullptr);

    // Snapshot dirty VRAM macro-tiles synchronously via DMA (~5 ms), then write them into KisPaintDevice asynchronously.
    std::future<void> flushToCpuAsync(KisPaintDeviceSP dev, const QRect &rect, cudaStream_t stream = nullptr);

    // Direct lookup of a resident 256x256 VRAM macro-tile by macro-grid coordinates (col = x >> 8, row = y >> 8).
    uint8_t *tileDevicePtr(int macroCol, int macroRow) const;
    void fillTilePtrGrid(int c0, int r0, int cols, int rows, uint8_t **outPtrs) const;
    KisGpuTileState tileState(int macroCol, int macroRow) const;
    int residentTileCount() const;

    static int pixelToMacroCoord(int px) { return px >= 0 ? (px / KisCuda::MACRO_TILE_DIM) : ((px - KisCuda::MACRO_TILE_DIM + 1) / KisCuda::MACRO_TILE_DIM); }

private:
    struct Private;
    Private *const m_d;
};

/**
 * High-speed stroke & 3-plane layer compositor dispatcher operating directly on KisGpuLayerMirror VRAM tiles.
 */
class KRITAGPU_EXPORT KisGpuStrokeDispatcher
{
public:
    static bool stampCircleDabAndComposite(KisGpuLayerMirror &activeLayer,
                                           const KisGpuLayerMirror *backdropBelow,
                                           const KisGpuLayerMirror *overlayAbove,
                                           KisGpuLayerMirror *outputProjection,
                                           const QPointF &center,
                                           double diameter,
                                           double aspectRatio,
                                           double angleRadians,
                                           double hardness,
                                           double effectiveAlpha,
                                           double layerOpacity,
                                           const KoColor &paintColor,
                                           const QRect &clipBounds,
                                           cudaStream_t stream = nullptr);
};

#endif // KIS_GPU_TILE_CACHE_H
