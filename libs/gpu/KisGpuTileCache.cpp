/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisGpuTileCache.h"
#include "KisCudaContext.h"

#include <QHash>
#include <QMutex>
#include <QMutexLocker>
#include <QReadWriteLock>
#include <QVector>
#include <QtConcurrent>

#include <KoColor.h>
#include <KoColorModelStandardIds.h>
#include <KoColorSpace.h>
#include <kis_paint_device.h>
#include <kis_paint_device_frames_interface.h>
#include <kis_random_accessor_ng.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

KisGpuPixelFormat kisGpuFormatFromColorSpace(const KoColorSpace *cs)
{
    if (!cs) {
        return KisGpuPixelFormat::Unsupported;
    }
    const QString model = cs->colorModelId().id();
    const QString depth = cs->colorDepthId().id();

    if (model == AlphaColorModelID.id() && depth == Integer8BitsColorDepthID.id()) {
        return KisGpuPixelFormat::Alpha8;
    } else if (model == RGBAColorModelID.id()) {
        if (depth == Integer8BitsColorDepthID.id()) return KisGpuPixelFormat::RGBA8;
        if (depth == Integer16BitsColorDepthID.id()) return KisGpuPixelFormat::RGBA16;
        if (depth == Float16BitsColorDepthID.id()) return KisGpuPixelFormat::RGBA16F;
        if (depth == Float32BitsColorDepthID.id()) return KisGpuPixelFormat::RGBA32F;
    } else if (model == GrayAColorModelID.id()) {
        if (depth == Integer8BitsColorDepthID.id()) return KisGpuPixelFormat::GrayA8;
        if (depth == Integer16BitsColorDepthID.id()) return KisGpuPixelFormat::GrayA16;
    } else if (model == CMYKAColorModelID.id()) {
        if (depth == Integer8BitsColorDepthID.id()) return KisGpuPixelFormat::CMYKA8;
        if (depth == Integer16BitsColorDepthID.id()) return KisGpuPixelFormat::CMYKA16;
    } else if (model == LABAColorModelID.id()) {
        if (depth == Integer16BitsColorDepthID.id()) return KisGpuPixelFormat::LABA16;
    }
    return KisGpuPixelFormat::Unsupported;
}

int kisGpuBytesPerPixel(KisGpuPixelFormat fmt)
{
    switch (fmt) {
    case KisGpuPixelFormat::Alpha8:   return 1;
    case KisGpuPixelFormat::GrayA8:   return 2;
    case KisGpuPixelFormat::RGBA8:    return 4;
    case KisGpuPixelFormat::GrayA16:  return 4;
    case KisGpuPixelFormat::CMYKA8:   return 5;
    case KisGpuPixelFormat::RGBA16:   return 8;
    case KisGpuPixelFormat::RGBA16F:  return 8;
    case KisGpuPixelFormat::LABA16:   return 8;
    case KisGpuPixelFormat::CMYKA16:  return 10;
    case KisGpuPixelFormat::RGBA32F:  return 16;
    case KisGpuPixelFormat::Unsupported:
    default:
        return 0;
    }
}

// -- KisGpuSlabPool ----------------------------------------------------------

struct KisGpuSlabPool::Private {
    static constexpr size_t SLAB_BYTES = 64ull * 1024 * 1024; // 64 MiB slabs
    struct Slab {
        uint8_t *base = nullptr;
        int deviceId = 0;
        int tileBytes = 0;
        int totalTiles = 0;
        QVector<uint8_t *> freeTiles;
    };
    struct FreedSlab {
        uint8_t *base = nullptr;
        int deviceId = 0;
    };

    mutable QMutex mutex;
    QVector<Slab> slabs; // kept sorted by base address for O(log N) freeTile lookup
    size_t totalAllocated = 0;
    size_t totalUsed = 0;

    int findSlabIndexLocked(uint8_t *ptr) const
    {
        auto it = std::upper_bound(slabs.constBegin(), slabs.constEnd(), ptr,
                                   [](uint8_t *p, const Slab &s) { return p < s.base; });
        if (it == slabs.constBegin()) return -1;
        --it;
        if (ptr >= it->base && ptr < it->base + SLAB_BYTES) {
            return int(it - slabs.constBegin());
        }
        return -1;
    }

    uint8_t *allocSlabAndTakeFirstLocked(int tileBytes)
    {
        KisCudaContext *ctx = KisCudaContext::instance();
        if (!ctx->isAvailable()) {
            return nullptr;
        }
        const int primaryDev = ctx->primaryDevice();
        cudaSetDevice(primaryDev);
        size_t freeMem = 0, totalMem = 0;
        cudaMemGetInfo(&freeMem, &totalMem);

        uint8_t *ptr = nullptr;
        int devId = primaryDev;
        // Spill seamlessly to GPU1 over NVLink when GPU0 drops below 2 GiB free
        if (freeMem < (2ull * 1024 * 1024 * 1024) && ctx->hasNvLinkPeerAccess() && ctx->deviceCount() >= 2) {
            cudaSetDevice(1);
            if (cudaMalloc(reinterpret_cast<void **>(&ptr), SLAB_BYTES) == cudaSuccess) {
                devId = 1;
            }
            cudaSetDevice(primaryDev);
        }

        if (!ptr) {
            if (cudaMalloc(reinterpret_cast<void **>(&ptr), SLAB_BYTES) != cudaSuccess) {
                return nullptr;
            }
            devId = primaryDev;
        }

        const size_t count = SLAB_BYTES / size_t(tileBytes);
        Slab s;
        s.base = ptr;
        s.deviceId = devId;
        s.tileBytes = tileBytes;
        s.totalTiles = int(count);
        s.freeTiles.reserve(int(count));
        for (size_t i = 1; i < count; ++i) {
            s.freeTiles.append(ptr + i * size_t(tileBytes));
        }

        auto pos = std::lower_bound(slabs.begin(), slabs.end(), ptr,
                                    [](const Slab &a, uint8_t *p) { return a.base < p; });
        slabs.insert(pos, std::move(s));
        totalAllocated += SLAB_BYTES;
        totalUsed += size_t(tileBytes);
        return ptr;
    }

    void collectReclaimableSlabsLocked(int keepWarmPerTileSize, QVector<FreedSlab> &outToFree)
    {
        const int primaryDev = KisCudaContext::instance()->primaryDevice();
        QHash<int, int> warmKeptByTileBytes;
        for (int i = slabs.size() - 1; i >= 0; --i) {
            const Slab &s = slabs[i];
            if (s.freeTiles.size() != s.totalTiles) {
                continue;
            }
            // Always immediately reclaim spilled GPU1 slabs; keep at most keepWarmPerTileSize
            // warm slabs on the primary GPU per tile size so stroke indirect buffers stay O(1).
            bool keep = false;
            if (s.deviceId == primaryDev && keepWarmPerTileSize > 0) {
                int &kept = warmKeptByTileBytes[s.tileBytes];
                if (kept < keepWarmPerTileSize) {
                    ++kept;
                    keep = true;
                }
            }
            if (!keep) {
                outToFree.append({s.base, s.deviceId});
                totalAllocated -= SLAB_BYTES;
                slabs.removeAt(i);
            }
        }
    }

    static void releaseCudaSlabs(const QVector<FreedSlab> &toFree)
    {
        if (toFree.isEmpty()) return;
        KisCudaContext *ctx = KisCudaContext::instance();
        if (!ctx->isAvailable()) return;
        // Wait for any in-flight GPU work before returning backing slabs to CUDA
        ctx->synchronizeCompute();
        const int primaryDev = ctx->primaryDevice();
        for (const FreedSlab &fs : toFree) {
            cudaSetDevice(fs.deviceId);
            cudaFree(fs.base);
        }
        cudaSetDevice(primaryDev);
    }
};

KisGpuSlabPool *KisGpuSlabPool::instance()
{
    static KisGpuSlabPool s_pool;
    return &s_pool;
}

KisGpuSlabPool::KisGpuSlabPool()
    : m_d(new Private)
{
}

KisGpuSlabPool::~KisGpuSlabPool()
{
    if (KisCudaContext::instance()->isAvailable()) {
        const int primaryDev = KisCudaContext::instance()->primaryDevice();
        for (const Private::Slab &slab : m_d->slabs) {
            cudaSetDevice(slab.deviceId);
            cudaFree(slab.base);
        }
        cudaSetDevice(primaryDev);
    }
    delete m_d;
}

uint8_t *KisGpuSlabPool::allocateTile(int bytesPerPixel)
{
    if (bytesPerPixel <= 0) {
        return nullptr;
    }
    const int tileBytes = KisCuda::MACRO_TILE_PIXELS * bytesPerPixel;
    const int primaryDev = KisCudaContext::instance()->primaryDevice();
    QMutexLocker lock(&m_d->mutex);

    // Best-fit selection: prefer primary GPU and the fullest partially-used slab so
    // less-used slabs naturally empty out and get reclaimed back to CUDA.
    int bestIdx = -1;
    int bestFreeCount = INT_MAX;
    bool bestIsPrimary = false;
    for (int i = 0; i < m_d->slabs.size(); ++i) {
        const Private::Slab &s = m_d->slabs[i];
        if (s.tileBytes != tileBytes || s.freeTiles.isEmpty()) {
            continue;
        }
        const bool isPrimary = (s.deviceId == primaryDev);
        const int fc = s.freeTiles.size();
        if (bestIdx < 0 || (isPrimary && !bestIsPrimary) ||
            (isPrimary == bestIsPrimary && fc < bestFreeCount)) {
            bestIdx = i;
            bestFreeCount = fc;
            bestIsPrimary = isPrimary;
        }
    }
    if (bestIdx >= 0) {
        m_d->totalUsed += size_t(tileBytes);
        return m_d->slabs[bestIdx].freeTiles.takeLast();
    }
    return m_d->allocSlabAndTakeFirstLocked(tileBytes);
}

void KisGpuSlabPool::freeTile(uint8_t *ptr, int bytesPerPixel)
{
    if (!ptr || bytesPerPixel <= 0) {
        return;
    }
    const int tileBytes = KisCuda::MACRO_TILE_PIXELS * bytesPerPixel;
    QVector<Private::FreedSlab> toFree;
    {
        QMutexLocker lock(&m_d->mutex);
        const int idx = m_d->findSlabIndexLocked(ptr);
        if (idx >= 0) {
            Private::Slab &s = m_d->slabs[idx];
            s.freeTiles.append(ptr);
            if (m_d->totalUsed >= size_t(tileBytes)) {
                m_d->totalUsed -= size_t(tileBytes);
            }
            if (s.freeTiles.size() == s.totalTiles) {
                m_d->collectReclaimableSlabsLocked(/*keepWarmPerTileSize=*/1, toFree);
            }
        }
    }
    Private::releaseCudaSlabs(toFree);
}

void KisGpuSlabPool::freeTiles(const QVector<uint8_t *> &ptrs, int bytesPerPixel)
{
    if (ptrs.isEmpty() || bytesPerPixel <= 0) {
        return;
    }
    const int tileBytes = KisCuda::MACRO_TILE_PIXELS * bytesPerPixel;
    QVector<Private::FreedSlab> toFree;
    {
        QMutexLocker lock(&m_d->mutex);
        bool anyEmptied = false;
        for (uint8_t *ptr : ptrs) {
            if (!ptr) continue;
            const int idx = m_d->findSlabIndexLocked(ptr);
            if (idx >= 0) {
                Private::Slab &s = m_d->slabs[idx];
                s.freeTiles.append(ptr);
                if (m_d->totalUsed >= size_t(tileBytes)) {
                    m_d->totalUsed -= size_t(tileBytes);
                }
                if (s.freeTiles.size() == s.totalTiles) {
                    anyEmptied = true;
                }
            }
        }
        if (anyEmptied) {
            m_d->collectReclaimableSlabsLocked(/*keepWarmPerTileSize=*/1, toFree);
        }
    }
    Private::releaseCudaSlabs(toFree);
}

size_t KisGpuSlabPool::trimUnusedSlabs()
{
    QVector<Private::FreedSlab> toFree;
    {
        QMutexLocker lock(&m_d->mutex);
        m_d->collectReclaimableSlabsLocked(/*keepWarmPerTileSize=*/0, toFree);
    }
    Private::releaseCudaSlabs(toFree);
    return size_t(toFree.size()) * Private::SLAB_BYTES;
}

size_t KisGpuSlabPool::allocatedBytes() const
{
    QMutexLocker lock(&m_d->mutex);
    return m_d->totalAllocated;
}

size_t KisGpuSlabPool::usedBytes() const
{
    QMutexLocker lock(&m_d->mutex);
    return m_d->totalUsed;
}

// -- KisGpuLayerMirror -------------------------------------------------------

namespace {
inline uint64_t packCoord(int col, int row)
{
    return (uint64_t(uint32_t(col)) << 32) | uint64_t(uint32_t(row));
}

// Lock-free per-tile writer: unlike KisPaintDevice::writeBytes() which acquires an exclusive
// QWriteLocker(&m_lock) on KisTiledDataManager (serializing all worker threads), KisRandomAccessorNG
// locks individual 64x64 tiles so parallel threads writing disjoint macro-tiles scale linearly!
void writeRectViaAccessor(KisPaintDevice *dev,
                          const uint8_t *src,
                          size_t srcRowStride,
                          int x,
                          int y,
                          int w,
                          int h,
                          int bpp)
{
    if (!dev || !src || w <= 0 || h <= 0) return;
    KisRandomAccessorSP acc = dev->createRandomAccessorNG();
    int curY = y;
    int rowsRem = h;
    int srcY = 0;
    while (rowsRem > 0) {
        const int numRows = std::min(rowsRem, int(acc->numContiguousRows(curY)));
        int curX = x;
        int colsRem = w;
        int srcX = 0;
        while (colsRem > 0) {
            const int numCols = std::min(colsRem, int(acc->numContiguousColumns(curX)));
            acc->moveTo(curX, curY);
            uint8_t *dstTile = acc->rawData();
            const int tileStride = acc->rowStride(curX, curY);
            const uint8_t *srcPtr = src + size_t(srcY) * srcRowStride + size_t(srcX) * size_t(bpp);
            const size_t lineBytes = size_t(numCols) * size_t(bpp);
            for (int r = 0; r < numRows; ++r) {
                std::memcpy(dstTile, srcPtr, lineBytes);
                dstTile += tileStride;
                srcPtr += srcRowStride;
            }
            curX += numCols;
            srcX += numCols;
            colsRem -= numCols;
        }
        curY += numRows;
        srcY += numRows;
        rowsRem -= numRows;
    }
}
} // namespace

struct MacroTileRecord {
    uint8_t *d_ptr = nullptr;
    KisGpuTileState state = KisGpuTileState::CpuValid;
};

struct KisGpuLayerMirror::Private {
    mutable QReadWriteLock rwLock;
    KisGpuPixelFormat format = KisGpuPixelFormat::Unsupported;
    int bpp = 0;
    int syncedSeqNo = -1;
    int syncedFrameId = -1;
    int syncedOffX = 0;
    int syncedOffY = 0;
    bool hasSyncedSeqNo = false;
    std::atomic<uint64_t> lastUsed{0};
    QHash<uint64_t, MacroTileRecord> tiles;
};

static inline int mirrorDeviceFrameId(KisPaintDevice *dev)
{
    return (dev && dev->framesInterface()) ? dev->framesInterface()->currentFrameId() : -1;
}

KisGpuLayerMirror::KisGpuLayerMirror(const KoColorSpace *colorSpace)
    : m_d(new Private)
{
    m_d->format = kisGpuFormatFromColorSpace(colorSpace);
    m_d->bpp = kisGpuBytesPerPixel(m_d->format);
}

KisGpuLayerMirror::~KisGpuLayerMirror()
{
    if (m_d->bpp > 0 && !m_d->tiles.isEmpty()) {
        QVector<uint8_t *> ptrs;
        ptrs.reserve(m_d->tiles.size());
        for (auto it = m_d->tiles.constBegin(); it != m_d->tiles.constEnd(); ++it) {
            if (it.value().d_ptr) {
                ptrs.append(it.value().d_ptr);
            }
        }
        KisGpuSlabPool::instance()->freeTiles(ptrs, m_d->bpp);
    }
    delete m_d;
}

KisGpuPixelFormat KisGpuLayerMirror::format() const { return m_d->format; }
int KisGpuLayerMirror::bytesPerPixel() const { return m_d->bpp; }
bool KisGpuLayerMirror::isSupported() const { return m_d->bpp > 0 && KisCudaContext::instance()->isAvailable(); }
int KisGpuLayerMirror::residentTileCount() const
{
    QReadLocker l(&m_d->rwLock);
    return m_d->tiles.size();
}

uint8_t *KisGpuLayerMirror::tileDevicePtr(int macroCol, int macroRow) const
{
    QReadLocker l(&m_d->rwLock);
    auto it = m_d->tiles.constFind(packCoord(macroCol, macroRow));
    return it != m_d->tiles.constEnd() ? it.value().d_ptr : nullptr;
}

void KisGpuLayerMirror::fillTilePtrGrid(int c0, int r0, int cols, int rows, uint8_t **outPtrs) const
{
    QReadLocker l(&m_d->rwLock);
    for (int r = 0; r < rows; ++r) {
        uint8_t **rowOut = outPtrs + size_t(r) * size_t(cols);
        for (int c = 0; c < cols; ++c) {
            auto it = m_d->tiles.constFind(packCoord(c0 + c, r0 + r));
            rowOut[c] = (it != m_d->tiles.constEnd()) ? it.value().d_ptr : nullptr;
        }
    }
}

KisGpuTileState KisGpuLayerMirror::tileState(int macroCol, int macroRow) const
{
    QReadLocker l(&m_d->rwLock);
    auto it = m_d->tiles.constFind(packCoord(macroCol, macroRow));
    return it != m_d->tiles.constEnd() ? it.value().state : KisGpuTileState::CpuValid;
}

bool KisGpuLayerMirror::ensureGpuValid(KisPaintDeviceSP dev, const QRect &rect, cudaStream_t stream)
{
    Q_UNUSED(stream);
    if (!isSupported() || !dev || rect.isEmpty()) {
        return false;
    }
    KisCudaContext *ctx = KisCudaContext::instance();
    // Always DMA on the dedicated uploadStream so syncing the H2D transfer NEVER stalls
    // behind in-flight brush dab / composite kernels already queued on computeStream!
    // Once cudaStreamSynchronize(uploadStream) returns on the host, subsequent launches on
    // computeStream are guaranteed to observe the uploaded tiles.
    cudaStream_t st = ctx->uploadStream();

    const int c0 = pixelToMacroCoord(rect.left());
    const int c1 = pixelToMacroCoord(rect.right());
    const int r0 = pixelToMacroCoord(rect.top());
    const int r1 = pixelToMacroCoord(rect.bottom());

    // Fast path: check under shared read lock first so hot interactive dabs avoid write-lock & hash mutation
    {
        QReadLocker l(&m_d->rwLock);
        bool allValid = true;
        for (int r = r0; r <= r1 && allValid; ++r) {
            for (int c = c0; c <= c1; ++c) {
                auto it = m_d->tiles.constFind(packCoord(c, r));
                if (it == m_d->tiles.constEnd() || !it.value().d_ptr || it.value().state == KisGpuTileState::CpuValid) {
                    allValid = false;
                    break;
                }
            }
        }
        if (allValid) {
            return true;
        }
    }

    struct PendingUpload {
        int col;
        int row;
        uint8_t *d_ptr;
    };
    QVector<PendingUpload> uploads;
    {
        QWriteLocker l(&m_d->rwLock);
        for (int r = r0; r <= r1; ++r) {
            for (int c = c0; c <= c1; ++c) {
                const uint64_t key = packCoord(c, r);
                MacroTileRecord &rec = m_d->tiles[key];
                if (!rec.d_ptr) {
                    rec.d_ptr = KisGpuSlabPool::instance()->allocateTile(m_d->bpp);
                    if (!rec.d_ptr) {
                        return false;
                    }
                    rec.state = KisGpuTileState::CpuValid;
                }
                if (rec.state == KisGpuTileState::CpuValid) {
                    uploads.append({c, r, rec.d_ptr});
                    rec.state = KisGpuTileState::Synced;
                }
            }
        }
    }

    if (uploads.isEmpty()) {
        return true;
    }

    const size_t tileBytes = size_t(KisCuda::MACRO_TILE_PIXELS) * m_d->bpp;
    const size_t totalBytes = tileBytes * size_t(uploads.size());
    QMutexLocker stagingLock(ctx->stagingUsageMutex());
    uint8_t *staging = ctx->acquireStagingBuffer(totalBytes);
    if (!staging) {
        return false;
    }

    cudaSetDevice(ctx->primaryDevice());
    auto readTileFn = [&](int i) {
        uint8_t *hostTile = staging + size_t(i) * tileBytes;
        dev->readBytes(hostTile,
                       uploads[i].col * KisCuda::MACRO_TILE_DIM,
                       uploads[i].row * KisCuda::MACRO_TILE_DIM,
                       KisCuda::MACRO_TILE_DIM,
                       KisCuda::MACRO_TILE_DIM);
    };
    if (uploads.size() >= 4) {
        QVector<int> indices(uploads.size());
        for (int i = 0; i < uploads.size(); ++i) indices[i] = i;
        QtConcurrent::blockingMap(indices, readTileFn);
    } else {
        for (int i = 0; i < uploads.size(); ++i) readTileFn(i);
    }
    for (int i = 0; i < uploads.size(); ++i) {
        cudaMemcpyAsync(uploads[i].d_ptr, staging + size_t(i) * tileBytes, tileBytes, cudaMemcpyHostToDevice, st);
    }
    cudaStreamSynchronize(st);
    m_d->syncedSeqNo = dev->sequenceNumber();
    m_d->syncedFrameId = mirrorDeviceFrameId(dev.data());
    m_d->syncedOffX = dev->x();
    m_d->syncedOffY = dev->y();
    m_d->hasSyncedSeqNo = true;
    return true;
}

bool KisGpuLayerMirror::ensureAllocated(const QRect &rect, const uint8_t *defaultPixel, cudaStream_t stream)
{
    if (!isSupported() || rect.isEmpty()) {
        return false;
    }
    KisCudaContext *ctx = KisCudaContext::instance();
    cudaStream_t st = stream ? stream : ctx->computeStream();

    const int c0 = pixelToMacroCoord(rect.left());
    const int c1 = pixelToMacroCoord(rect.right());
    const int r0 = pixelToMacroCoord(rect.top());
    const int r1 = pixelToMacroCoord(rect.bottom());

    // Fast path: check under shared read lock first
    {
        QReadLocker l(&m_d->rwLock);
        bool allAllocated = true;
        for (int r = r0; r <= r1 && allAllocated; ++r) {
            for (int c = c0; c <= c1; ++c) {
                auto it = m_d->tiles.constFind(packCoord(c, r));
                if (it == m_d->tiles.constEnd() || !it.value().d_ptr) {
                    allAllocated = false;
                    break;
                }
            }
        }
        if (allAllocated) {
            return true;
        }
    }

    QVector<uint8_t *> newTiles;
    {
        QWriteLocker l(&m_d->rwLock);
        for (int r = r0; r <= r1; ++r) {
            for (int c = c0; c <= c1; ++c) {
                MacroTileRecord &rec = m_d->tiles[packCoord(c, r)];
                if (!rec.d_ptr) {
                    rec.d_ptr = KisGpuSlabPool::instance()->allocateTile(m_d->bpp);
                    if (!rec.d_ptr) {
                        return false;
                    }
                    rec.state = KisGpuTileState::Synced;
                    newTiles.append(rec.d_ptr);
                }
            }
        }
    }

    if (!newTiles.isEmpty()) {
        cudaSetDevice(ctx->primaryDevice());
        const size_t ptrBytes = size_t(newTiles.size()) * sizeof(uint8_t *);
        void *d_list = ctx->acquireDeviceScratch(ptrBytes);
        cudaMemcpyAsync(d_list, newTiles.constData(), ptrBytes, cudaMemcpyHostToDevice, st);
        uint8_t zeroPixel[16] = {0};
        KisCuda::launchFillMacroTiles(reinterpret_cast<uint8_t *const *>(d_list),
                                      newTiles.size(),
                                      defaultPixel ? defaultPixel : zeroPixel,
                                      m_d->bpp,
                                      st);
    }
    return true;
}

void KisGpuLayerMirror::markGpuDirty(const QRect &rect)
{
    if (rect.isEmpty()) return;
    QWriteLocker l(&m_d->rwLock);
    const int c0 = pixelToMacroCoord(rect.left());
    const int c1 = pixelToMacroCoord(rect.right());
    const int r0 = pixelToMacroCoord(rect.top());
    const int r1 = pixelToMacroCoord(rect.bottom());
    for (int r = r0; r <= r1; ++r) {
        for (int c = c0; c <= c1; ++c) {
            auto it = m_d->tiles.find(packCoord(c, r));
            if (it != m_d->tiles.end()) {
                it.value().state = KisGpuTileState::GpuValid;
            }
        }
    }
}

void KisGpuLayerMirror::markTilesGpuDirty(const QVector<QPair<int, int>> &coords)
{
    if (coords.isEmpty()) return;
    QWriteLocker l(&m_d->rwLock);
    for (const auto &cr : coords) {
        auto it = m_d->tiles.find(packCoord(cr.first, cr.second));
        if (it != m_d->tiles.end()) {
            it.value().state = KisGpuTileState::GpuValid;
        }
    }
}

void KisGpuLayerMirror::invalidateFromCpu(const QRect &rect)
{
    if (rect.isEmpty()) return;
    QWriteLocker l(&m_d->rwLock);
    const int c0 = pixelToMacroCoord(rect.left());
    const int c1 = pixelToMacroCoord(rect.right());
    const int r0 = pixelToMacroCoord(rect.top());
    const int r1 = pixelToMacroCoord(rect.bottom());
    for (int r = r0; r <= r1; ++r) {
        for (int c = c0; c <= c1; ++c) {
            auto it = m_d->tiles.find(packCoord(c, r));
            if (it != m_d->tiles.end()) {
                it.value().state = KisGpuTileState::CpuValid;
            }
        }
    }
}

void KisGpuLayerMirror::invalidateAllFromCpu()
{
    QWriteLocker l(&m_d->rwLock);
    for (auto it = m_d->tiles.begin(); it != m_d->tiles.end(); ++it) {
        it.value().state = KisGpuTileState::CpuValid;
    }
}

void KisGpuLayerMirror::releaseAllTiles()
{
    QVector<uint8_t *> ptrs;
    int bpp = 0;
    {
        QWriteLocker l(&m_d->rwLock);
        bpp = m_d->bpp;
        if (bpp > 0 && !m_d->tiles.isEmpty()) {
            ptrs.reserve(m_d->tiles.size());
            for (auto it = m_d->tiles.constBegin(); it != m_d->tiles.constEnd(); ++it) {
                if (it.value().d_ptr) {
                    ptrs.append(it.value().d_ptr);
                }
            }
        }
        m_d->tiles.clear();
        m_d->hasSyncedSeqNo = false;
    }
    if (!ptrs.isEmpty()) {
        KisGpuSlabPool::instance()->freeTiles(ptrs, bpp);
    }
}

size_t KisGpuLayerMirror::releaseCleanTiles()
{
    QVector<uint8_t *> ptrs;
    int bpp = 0;
    {
        QWriteLocker l(&m_d->rwLock);
        bpp = m_d->bpp;
        if (bpp > 0 && !m_d->tiles.isEmpty()) {
            for (auto it = m_d->tiles.begin(); it != m_d->tiles.end();) {
                if (it.value().state != KisGpuTileState::GpuValid) {
                    if (it.value().d_ptr) {
                        ptrs.append(it.value().d_ptr);
                    }
                    it = m_d->tiles.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }
    if (!ptrs.isEmpty()) {
        KisGpuSlabPool::instance()->freeTiles(ptrs, bpp);
    }
    return size_t(ptrs.size()) * size_t(KisCuda::MACRO_TILE_PIXELS) * size_t(bpp);
}

size_t KisGpuLayerMirror::residentBytes() const
{
    QReadLocker l(&m_d->rwLock);
    return size_t(m_d->tiles.size()) * size_t(KisCuda::MACRO_TILE_PIXELS) * size_t(m_d->bpp);
}

void KisGpuLayerMirror::touch(uint64_t stamp)
{
    m_d->lastUsed.store(stamp, std::memory_order_relaxed);
}

uint64_t KisGpuLayerMirror::lastUsedStamp() const
{
    return m_d->lastUsed.load(std::memory_order_relaxed);
}

void KisGpuLayerMirror::syncSequenceNumber(KisPaintDeviceSP dev)
{
    if (!dev) return;
    const int seq = dev->sequenceNumber();
    const int fid = mirrorDeviceFrameId(dev.data());
    const int ox = dev->x();
    const int oy = dev->y();
    if (!m_d->hasSyncedSeqNo || m_d->syncedSeqNo != seq ||
        m_d->syncedFrameId != fid || m_d->syncedOffX != ox || m_d->syncedOffY != oy) {
        invalidateAllFromCpu();
        m_d->syncedSeqNo = seq;
        m_d->syncedFrameId = fid;
        m_d->syncedOffX = ox;
        m_d->syncedOffY = oy;
        m_d->hasSyncedSeqNo = true;
    }
}

void KisGpuLayerMirror::recordSequenceNumber(KisPaintDeviceSP dev)
{
    if (!dev) return;
    m_d->syncedSeqNo = dev->sequenceNumber();
    m_d->syncedFrameId = mirrorDeviceFrameId(dev.data());
    m_d->syncedOffX = dev->x();
    m_d->syncedOffY = dev->y();
    m_d->hasSyncedSeqNo = true;
}

bool KisGpuLayerMirror::flushToCpu(KisPaintDeviceSP dev, const QRect &rect, cudaStream_t stream)
{
    if (!isSupported() || !dev || rect.isEmpty()) {
        return false;
    }
    KisCudaContext *ctx = KisCudaContext::instance();
    cudaStream_t st = stream ? stream : ctx->readbackStream();

    const int c0 = pixelToMacroCoord(rect.left());
    const int c1 = pixelToMacroCoord(rect.right());
    const int r0 = pixelToMacroCoord(rect.top());
    const int r1 = pixelToMacroCoord(rect.bottom());

    struct PendingReadback {
        int col;
        int row;
        uint8_t *d_ptr;
    };
    QVector<PendingReadback> dirty;
    {
        QWriteLocker l(&m_d->rwLock);
        for (int r = r0; r <= r1; ++r) {
            for (int c = c0; c <= c1; ++c) {
                auto it = m_d->tiles.find(packCoord(c, r));
                if (it != m_d->tiles.end() && it.value().d_ptr && it.value().state == KisGpuTileState::GpuValid) {
                    const QRect tileRect(c * KisCuda::MACRO_TILE_DIM, r * KisCuda::MACRO_TILE_DIM,
                                         KisCuda::MACRO_TILE_DIM, KisCuda::MACRO_TILE_DIM);
                    dirty.append({c, r, it.value().d_ptr});
                    if (rect.contains(tileRect)) {
                        it.value().state = KisGpuTileState::Synced;
                    }
                }
            }
        }
    }

    if (dirty.isEmpty()) {
        return true;
    }

    const size_t tileBytes = size_t(KisCuda::MACRO_TILE_PIXELS) * m_d->bpp;
    const size_t totalBytes = tileBytes * size_t(dirty.size());
    QMutexLocker stagingLock(ctx->stagingUsageMutex());
    uint8_t *staging = ctx->acquireStagingBuffer(totalBytes);
    if (!staging) {
        return false;
    }

    cudaSetDevice(ctx->primaryDevice());
    if (st != ctx->computeStream()) {
        // Ensure any in-flight GPU dab/composite kernels have retired before readback DMA
        ctx->synchronizeCompute();
    }
    for (int i = 0; i < dirty.size(); ++i) {
        cudaMemcpyAsync(staging + size_t(i) * tileBytes,
                        dirty[i].d_ptr,
                        tileBytes,
                        cudaMemcpyDeviceToHost,
                        st);
    }
    cudaStreamSynchronize(st);

    const int bpp = m_d->bpp;
    const size_t srcRowBytes = size_t(KisCuda::MACRO_TILE_DIM) * size_t(bpp);
    KisPaintDevice *rawDev = dev.data();
    auto writeTileFn = [&](int i) {
        const uint8_t *srcTile = staging + size_t(i) * tileBytes;
        const QRect tileRect(dirty[i].col * KisCuda::MACRO_TILE_DIM,
                             dirty[i].row * KisCuda::MACRO_TILE_DIM,
                             KisCuda::MACRO_TILE_DIM,
                             KisCuda::MACRO_TILE_DIM);
        const QRect sub = tileRect & rect;
        if (!sub.isEmpty()) {
            const int offX = sub.x() - tileRect.x();
            const int offY = sub.y() - tileRect.y();
            writeRectViaAccessor(rawDev,
                                 srcTile + size_t(offY) * srcRowBytes + size_t(offX) * size_t(bpp),
                                 srcRowBytes,
                                 sub.x(), sub.y(), sub.width(), sub.height(), bpp);
        }
    };

    // Macro-tiles are 256x256 (4x4 disjoint 64x64 Krita tiles) when the device offset is
    // 64px-aligned. If a layer was moved to an unaligned offset, adjacent macro-tiles overlap
    // shared 64x64 Krita tiles, so fall back to sequential writes to avoid concurrent races.
    const bool tileAligned = ((dev->x() & 63) == 0) && ((dev->y() & 63) == 0);
    if (tileAligned && dirty.size() >= 4) {
        QVector<int> indices(dirty.size());
        for (int i = 0; i < dirty.size(); ++i) indices[i] = i;
        QtConcurrent::blockingMap(indices, writeTileFn);
    } else {
        for (int i = 0; i < dirty.size(); ++i) writeTileFn(i);
    }
    m_d->syncedSeqNo = dev->sequenceNumber();
    m_d->syncedFrameId = mirrorDeviceFrameId(dev.data());
    m_d->syncedOffX = dev->x();
    m_d->syncedOffY = dev->y();
    m_d->hasSyncedSeqNo = true;
    return true;
}

std::future<void> KisGpuLayerMirror::flushToCpuAsync(KisPaintDeviceSP dev, const QRect &rect, cudaStream_t stream)
{
    if (!isSupported() || !dev || rect.isEmpty()) {
        return std::future<void>();
    }
    KisCudaContext *ctx = KisCudaContext::instance();
    cudaStream_t st = stream ? stream : ctx->readbackStream();

    const int c0 = pixelToMacroCoord(rect.left());
    const int c1 = pixelToMacroCoord(rect.right());
    const int r0 = pixelToMacroCoord(rect.top());
    const int r1 = pixelToMacroCoord(rect.bottom());

    struct PendingReadback {
        int col;
        int row;
        uint8_t *d_ptr;
    };
    QVector<PendingReadback> dirty;
    {
        QWriteLocker l(&m_d->rwLock);
        for (int r = r0; r <= r1; ++r) {
            for (int c = c0; c <= c1; ++c) {
                auto it = m_d->tiles.find(packCoord(c, r));
                if (it != m_d->tiles.end() && it.value().d_ptr && it.value().state == KisGpuTileState::GpuValid) {
                    const QRect tileRect(c * KisCuda::MACRO_TILE_DIM, r * KisCuda::MACRO_TILE_DIM,
                                         KisCuda::MACRO_TILE_DIM, KisCuda::MACRO_TILE_DIM);
                    dirty.append({c, r, it.value().d_ptr});
                    if (rect.contains(tileRect)) {
                        it.value().state = KisGpuTileState::Synced;
                    }
                }
            }
        }
    }
    if (dirty.isEmpty()) {
        return std::future<void>();
    }

    const int bpp = m_d->bpp;
    const size_t tileBytes = size_t(KisCuda::MACRO_TILE_PIXELS) * size_t(bpp);
    const size_t totalBytes = tileBytes * size_t(dirty.size());

    // DMA directly into dedicated reusable pinned asyncReadbackBuffer (zero std::vector allocation,
    // zero OS page-faults, zero extra memcpy, and zero contention with stagingUsageMutex).
    auto readbackLock = std::make_shared<std::unique_lock<std::mutex>>(*ctx->asyncReadbackUsageMutex());
    uint8_t *pinnedBuf = ctx->acquireAsyncReadbackBuffer(totalBytes);
    if (!pinnedBuf) {
        return std::future<void>();
    }

    cudaSetDevice(ctx->primaryDevice());
    if (st != ctx->computeStream()) {
        ctx->synchronizeCompute();
    }
    for (int i = 0; i < dirty.size(); ++i) {
        cudaMemcpyAsync(pinnedBuf + size_t(i) * tileBytes,
                        dirty[i].d_ptr,
                        tileBytes,
                        cudaMemcpyDeviceToHost,
                        st);
    }
    cudaStreamSynchronize(st);

    const uint8_t *base = pinnedBuf;
    return std::async(std::launch::async, [dev, dirty, rect, bpp, tileBytes, base, readbackLock]() mutable {
        const size_t srcRowBytes = size_t(KisCuda::MACRO_TILE_DIM) * size_t(bpp);
        KisPaintDevice *rawDev = dev.data();
        auto writeTileFn = [&](int i) {
            const uint8_t *srcTile = base + size_t(i) * tileBytes;
            const QRect tileRect(dirty[i].col * KisCuda::MACRO_TILE_DIM,
                                 dirty[i].row * KisCuda::MACRO_TILE_DIM,
                                 KisCuda::MACRO_TILE_DIM,
                                 KisCuda::MACRO_TILE_DIM);
            const QRect sub = tileRect & rect;
            if (!sub.isEmpty()) {
                const int offX = sub.x() - tileRect.x();
                const int offY = sub.y() - tileRect.y();
                writeRectViaAccessor(rawDev,
                                     srcTile + size_t(offY) * srcRowBytes + size_t(offX) * size_t(bpp),
                                     srcRowBytes,
                                     sub.x(), sub.y(), sub.width(), sub.height(), bpp);
            }
        };
        const bool tileAligned = ((rawDev->x() & 63) == 0) && ((rawDev->y() & 63) == 0);
        if (tileAligned && dirty.size() >= 4) {
            QVector<int> indices(dirty.size());
            for (int i = 0; i < dirty.size(); ++i) indices[i] = i;
            QtConcurrent::blockingMap(indices, writeTileFn);
        } else {
            for (int i = 0; i < dirty.size(); ++i) writeTileFn(i);
        }
        // Release asyncReadbackUsageMutex BEFORE dev (KisPaintDeviceSP) can destruct
        readbackLock.reset();
    });
}

// -- KisGpuStrokeDispatcher --------------------------------------------------

bool KisGpuStrokeDispatcher::stampCircleDabAndComposite(KisGpuLayerMirror &activeLayer,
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
                                                        cudaStream_t stream)
{
    if (!activeLayer.isSupported() || diameter <= 0.0 || effectiveAlpha <= 0.0) {
        return false;
    }
    const KisGpuPixelFormat fmt = activeLayer.format();
    if (fmt != KisGpuPixelFormat::RGBA8 && fmt != KisGpuPixelFormat::RGBA16) {
        return false;
    }

    const double radiusX = std::max(0.5, diameter * 0.5);
    const double radiusY = std::max(0.5, radiusX * std::max(0.01, aspectRatio));
    const double maxR = std::ceil(std::max(radiusX, radiusY)) + 2.0;

    QRect dabRect(int(std::floor(center.x() - maxR)),
                  int(std::floor(center.y() - maxR)),
                  int(maxR * 2.0) + 1,
                  int(maxR * 2.0) + 1);
    if (!clipBounds.isEmpty()) {
        dabRect &= clipBounds;
    }
    if (dabRect.isEmpty()) {
        return true;
    }

    KisCudaContext *ctx = KisCudaContext::instance();
    cudaStream_t st = stream ? stream : ctx->computeStream();

    if (outputProjection) {
        outputProjection->ensureAllocated(dabRect, nullptr, st);
    }

    const int c0 = KisGpuLayerMirror::pixelToMacroCoord(dabRect.left());
    const int c1 = KisGpuLayerMirror::pixelToMacroCoord(dabRect.right());
    const int r0 = KisGpuLayerMirror::pixelToMacroCoord(dabRect.top());
    const int r1 = KisGpuLayerMirror::pixelToMacroCoord(dabRect.bottom());

    QVector<KisCuda::TileCompositeJob> jobs;
    jobs.reserve((c1 - c0 + 1) * (r1 - r0 + 1));

    for (int r = r0; r <= r1; ++r) {
        for (int c = c0; c <= c1; ++c) {
            uint8_t *layerPtr = activeLayer.tileDevicePtr(c, r);
            if (!layerPtr) {
                continue;
            }
            KisCuda::TileCompositeJob job{};
            job.originX = c * KisCuda::MACRO_TILE_DIM;
            job.originY = r * KisCuda::MACRO_TILE_DIM;
            job.layerTile = layerPtr;
            job.belowTile = backdropBelow ? backdropBelow->tileDevicePtr(c, r) : nullptr;
            job.aboveTile = overlayAbove ? overlayAbove->tileDevicePtr(c, r) : nullptr;
            job.projTile = outputProjection ? outputProjection->tileDevicePtr(c, r) : nullptr;
            jobs.append(job);
        }
    }

    if (jobs.isEmpty()) {
        return true;
    }

    KisCuda::CircleDabParams params{};
    params.centerX = float(center.x());
    params.centerY = float(center.y());
    params.invRadiusX = float(1.0 / radiusX);
    params.invRadiusY = float(1.0 / radiusY);
    params.cosAngle = float(std::cos(angleRadians));
    params.sinAngle = float(std::sin(angleRadians));
    params.hardness = float(hardness);
    params.effectiveAlpha = float(effectiveAlpha);
    params.layerOpacity = float(layerOpacity);
    params.minX = dabRect.left();
    params.minY = dabRect.top();
    params.maxX = dabRect.left() + dabRect.width();
    params.maxY = dabRect.top() + dabRect.height();

    if (fmt == KisGpuPixelFormat::RGBA8) {
        std::memcpy(params.colorU8, paintColor.data(), 4);
    } else if (fmt == KisGpuPixelFormat::RGBA16) {
        std::memcpy(params.colorU16, paintColor.data(), 8);
    }

    cudaSetDevice(ctx->primaryDevice());
    const size_t jobBytes = size_t(jobs.size()) * sizeof(KisCuda::TileCompositeJob);
    void *d_jobs = ctx->acquireDeviceScratch(jobBytes);
    cudaMemcpyAsync(d_jobs, jobs.constData(), jobBytes, cudaMemcpyHostToDevice, st);

    if (fmt == KisGpuPixelFormat::RGBA8) {
        KisCuda::launchCircleDabAndCompositeU8(
            reinterpret_cast<const KisCuda::TileCompositeJob *>(d_jobs),
            jobs.size(),
            params,
            st);
    } else {
        KisCuda::launchCircleDabAndCompositeU16(
            reinterpret_cast<const KisCuda::TileCompositeJob *>(d_jobs),
            jobs.size(),
            params,
            st);
    }

    activeLayer.markGpuDirty(dabRect);
    if (outputProjection) {
        outputProjection->markGpuDirty(dabRect);
    }
    return true;
}
