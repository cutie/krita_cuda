/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisGpuImageOps.h"
#include "KisCudaContext.h"
#include "KisGpuBlendKernels.h"
#include "KisGpuImageOpsKernels.h"
#include "KisGpuProfiler.h"
#include "KisGpuTileCache.h"

#include <QHash>
#include <functional>
#include <QMutex>
#include <QMutexLocker>
#include <QtConcurrent>
#include <QtMath>

#include <KoColor.h>
#include <KoColorSpace.h>
#include <KisLevelsCurve.h>
#include <filter/kis_filter_configuration.h>
#include <kis_convolution_kernel.h>
#include <kis_cubic_curve.h>
#include <kis_paint_device.h>
#include <kis_paint_device_frames_interface.h>
#include <kis_random_accessor_ng.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <vector>

namespace
{

QMutex s_opsMutex;
void drainPendingFloodEvictsLocked();

struct StripJob {
    int y;
    int h;
    size_t byteOffset;
};

void parallelReadBytes(KisPaintDeviceSP dev, uint8_t *dst, const QRect &rect, int bpp)
{
    const int w = rect.width();
    const int h = rect.height();
    if (w <= 0 || h <= 0) return;
    if (h < 256 || int64_t(w) * int64_t(h) < 262144) {
        dev->readBytes(dst, rect.x(), rect.y(), w, h);
        return;
    }
    const size_t rowBytes = size_t(w) * size_t(bpp);
    const int stripH = std::max(64, ((h + 15) / 16 + 63) & ~63);
    QVector<StripJob> strips;
    strips.reserve((h + stripH - 1) / stripH);
    for (int ly = 0; ly < h; ly += stripH) {
        const int sh = std::min(stripH, h - ly);
        strips.push_back({rect.y() + ly, sh, size_t(ly) * rowBytes});
    }
    const int rx = rect.x();
    KisPaintDevice *rawDev = dev.data();
    QtConcurrent::blockingMap(strips, [rawDev, dst, rx, w](const StripJob &s) {
        rawDev->readBytes(dst + s.byteOffset, rx, s.y, w, s.h);
    });
}

void parallelWriteBytes(KisPaintDeviceSP dev, const uint8_t *src, const QRect &rect, int bpp)
{
    const int w = rect.width();
    const int h = rect.height();
    if (w <= 0 || h <= 0) return;
    if (h < 128 || int64_t(w) * int64_t(h) < 131072) {
        dev->writeBytes(src, rect.x(), rect.y(), w, h);
        return;
    }
    // Align strips to 64px tile rows (accounting for device offset) so concurrent
    // KisRandomAccessorNG writers touch strictly disjoint 64x64 tiles without
    // serializing on KisTiledDataManager::m_lock (which writeBytes() locks exclusively).
    const size_t rowBytes = size_t(w) * size_t(bpp);
    const int y0 = rect.y();
    const int yEnd = rect.y() + h;
    const int devY = dev->y();
    const int targetStrip = std::max(64, ((h + 15) / 16 + 63) & ~63);
    QVector<StripJob> strips;
    int curY = y0;
    while (curY < yEnd) {
        int nextY = curY + targetStrip;
        if (nextY < yEnd) {
            const int rem = (((nextY - devY) % 64) + 64) % 64;
            if (rem != 0) nextY += (64 - rem);
            if (nextY > yEnd) nextY = yEnd;
        } else {
            nextY = yEnd;
        }
        strips.push_back({curY, nextY - curY, size_t(curY - y0) * rowBytes});
        curY = nextY;
    }
    const int rx = rect.x();
    KisPaintDevice *rawDev = dev.data();
    QtConcurrent::blockingMap(strips, [rawDev, src, rx, w, bpp, rowBytes](const StripJob &s) {
        KisRandomAccessorSP acc = rawDev->createRandomAccessorNG();
        const uint8_t *stripSrc = src + s.byteOffset;
        int y = s.y;
        int rowsLeft = s.h;
        while (rowsLeft > 0) {
            acc->moveTo(rx, y);
            const int numRows = std::min(rowsLeft, acc->numContiguousRows(y));
            int x = rx;
            int colsLeft = w;
            while (colsLeft > 0) {
                acc->moveTo(x, y);
                const int numCols = std::min(colsLeft, acc->numContiguousColumns(x));
                const int dstStride = acc->rowStride(x, y);
                uint8_t *dstPtr = acc->rawData();
                const uint8_t *srcPtr = stripSrc + size_t(y - s.y) * rowBytes + size_t(x - rx) * size_t(bpp);
                const size_t copyBytes = size_t(numCols) * size_t(bpp);
                for (int row = 0; row < numRows; ++row) {
                    std::memcpy(dstPtr + size_t(row) * size_t(dstStride),
                                srcPtr + size_t(row) * rowBytes,
                                copyBytes);
                }
                x += numCols;
                colsLeft -= numCols;
            }
            y += numRows;
            rowsLeft -= numRows;
        }
    });
}

struct GpuScratchPool {
    void *bufA = nullptr;
    size_t capA = 0;
    void *bufB = nullptr;
    size_t capB = 0;
    void *bufOrig = nullptr;
    size_t capOrig = 0;
    void *devRaw = nullptr;
    size_t capRaw = 0;
    uint8_t *hostStaging = nullptr;
    size_t capHost = 0;
    float *wH = nullptr;
    size_t capWH = 0;
    float *wV = nullptr;
    size_t capWV = 0;
    cudaStream_t opsStream = nullptr;

    static GpuScratchPool *instance()
    {
        static GpuScratchPool s_pool;
        return &s_pool;
    }

    cudaStream_t stream()
    {
        if (!opsStream && KisCudaContext::instance()->isAvailable()) {
            cudaSetDevice(KisCudaContext::instance()->primaryDevice());
            cudaStreamCreateWithFlags(&opsStream, cudaStreamNonBlocking);
        }
        return opsStream ? opsStream : KisCudaContext::instance()->computeStream();
    }

    template<typename T>
    static T *ensure(T *&ptr, size_t &cap, size_t needBytes)
    {
        if (needBytes <= cap && ptr) return ptr;
        if (ptr) cudaFree(ptr);
        ptr = nullptr;
        cap = 0;
        const size_t allocBytes = std::max<size_t>(needBytes, 4096);
        if (cudaMalloc(reinterpret_cast<void **>(&ptr), allocBytes) == cudaSuccess) {
            cap = allocBytes;
            return ptr;
        }
        cudaGetLastError();
        // Low-VRAM recovery: reclaim unused slab pool VRAM and retry once
        KisGpuSlabPool::instance()->trimUnusedSlabs();
        if (cudaMalloc(reinterpret_cast<void **>(&ptr), allocBytes) == cudaSuccess) {
            cap = allocBytes;
        } else {
            cudaGetLastError();
            ptr = nullptr;
        }
        return ptr;
    }

    void releaseDeviceScratch()
    {
        if (opsStream) cudaStreamSynchronize(opsStream);
        if (bufA) { cudaFree(bufA); bufA = nullptr; capA = 0; }
        if (bufB) { cudaFree(bufB); bufB = nullptr; capB = 0; }
        if (bufOrig) { cudaFree(bufOrig); bufOrig = nullptr; capOrig = 0; }
        if (devRaw) { cudaFree(devRaw); devRaw = nullptr; capRaw = 0; }
        if (wH) { cudaFree(wH); wH = nullptr; capWH = 0; }
        if (wV) { cudaFree(wV); wV = nullptr; capWV = 0; }
    }

    uint8_t *ensureHost(size_t needBytes)
    {
        if (needBytes <= capHost && hostStaging) return hostStaging;
        if (hostStaging) cudaFreeHost(hostStaging);
        hostStaging = nullptr;
        capHost = 0;
        const size_t allocBytes = std::max<size_t>(needBytes, 4ull * 1024 * 1024);
        if (cudaHostAlloc(reinterpret_cast<void **>(&hostStaging), allocBytes, cudaHostAllocPortable) == cudaSuccess) {
            capHost = allocBytes;
        }
        return hostStaging;
    }

    void *ensureRaw(size_t needBytes)
    {
        return ensure(devRaw, capRaw, needBytes);
    }

    ~GpuScratchPool()
    {
        if (KisCudaContext::instance()->isAvailable()) {
            if (bufA) cudaFree(bufA);
            if (bufB) cudaFree(bufB);
            if (bufOrig) cudaFree(bufOrig);
            if (devRaw) cudaFree(devRaw);
            if (hostStaging) cudaFreeHost(hostStaging);
            if (wH) cudaFree(wH);
            if (wV) cudaFree(wV);
            if (opsStream) cudaStreamDestroy(opsStream);
        }
    }
};

int toCudaFmt(KisGpuPixelFormat f)
{
    switch (f) {
    case KisGpuPixelFormat::RGBA8:   return KisCuda::FmtBGRA8;
    case KisGpuPixelFormat::RGBA16:  return KisCuda::FmtBGRA16;
    case KisGpuPixelFormat::RGBA16F: return KisCuda::FmtRGBA16F;
    case KisGpuPixelFormat::RGBA32F: return KisCuda::FmtRGBA32F;
    case KisGpuPixelFormat::Alpha8:  return KisCuda::FmtAlpha8Op;
    default: return -1;
    }
}

uint8_t channelMaskFor(const QBitArray &flags, int cudaFmt)
{
    if (flags.size() != 4) return KisCuda::CHANNEL_MASK_ALL;
    uint8_t m = 0;
    if (cudaFmt == KisCuda::FmtBGRA8 || cudaFmt == KisCuda::FmtBGRA16) {
        if (flags.testBit(2)) m |= 1u;
        if (flags.testBit(1)) m |= 2u;
        if (flags.testBit(0)) m |= 4u;
        if (flags.testBit(3)) m |= 8u;
    } else {
        if (flags.testBit(0)) m |= 1u;
        if (flags.testBit(1)) m |= 2u;
        if (flags.testBit(2)) m |= 4u;
        if (flags.testBit(3)) m |= 8u;
    }
    return m;
}

inline int deviceFrameId(KisPaintDevice *dev)
{
    return (dev && dev->framesInterface()) ? dev->framesInterface()->currentFrameId() : -1;
}

struct CachedTransformTex {
    cudaArray_t array = nullptr;
    cudaTextureObject_t texObj = 0;
    QRect bounds;
    int seqNo = -1;
    int frameId = -1;
    QPoint offset;
    const KoColorSpace *cs = nullptr;
    size_t bytes = 0;
    uint64_t lastUsed = 0;
};

class TransformSourceTexCache
{
public:
    static constexpr int MAX_ENTRIES = 4;
    static constexpr size_t MAX_BYTES = 512ull * 1024 * 1024; // 512 MiB cap

    static TransformSourceTexCache *instance()
    {
        static TransformSourceTexCache s_cache;
        return &s_cache;
    }

    void evictOneLocked(const KisPaintDevice *dev)
    {
        const quintptr key = reinterpret_cast<quintptr>(dev);
        auto it = m_entries.find(key);
        if (it != m_entries.end()) {
            if (it->texObj) cudaDestroyTextureObject(it->texObj);
            if (it->array) cudaFreeArray(it->array);
            if (m_totalBytes >= it->bytes) m_totalBytes -= it->bytes;
            m_entries.erase(it);
            m_entryCount.store(m_entries.size(), std::memory_order_relaxed);
        }
    }

    void drainPendingEvictionsLocked()
    {
        if (!m_hasPendingEvictions.load(std::memory_order_acquire)) return;
        QVector<const KisPaintDevice *> pending;
        {
            QMutexLocker pl(&m_pendingMutex);
            pending.swap(m_pendingEvictions);
            m_hasPendingEvictions.store(false, std::memory_order_release);
        }
        for (const KisPaintDevice *d : pending) {
            evictOneLocked(d);
        }
    }

    void clearAll()
    {
        if (m_entryCount.load(std::memory_order_relaxed) == 0 &&
            !m_hasPendingEvictions.load(std::memory_order_acquire)) return;
        QMutexLocker lock(&m_mutex);
        if (m_hasPendingEvictions.load(std::memory_order_acquire)) {
            QMutexLocker pl(&m_pendingMutex);
            m_pendingEvictions.clear();
            m_hasPendingEvictions.store(false, std::memory_order_release);
        }
        for (auto &e : m_entries) {
            if (e.texObj) cudaDestroyTextureObject(e.texObj);
            if (e.array) cudaFreeArray(e.array);
        }
        m_entries.clear();
        m_totalBytes = 0;
        m_entryCount.store(0, std::memory_order_relaxed);
    }

    void evictDevice(const KisPaintDevice *dev)
    {
        if (!dev) return;
        if (m_entryCount.load(std::memory_order_relaxed) == 0 &&
            !m_hasPendingEvictions.load(std::memory_order_acquire)) return;
        // Called from ~KisPaintDevice() on arbitrary threads (including while m_mutex or
        // s_opsMutex may already be held). Never block on m_mutex: defer via a leaf lock.
        if (m_mutex.tryLock()) {
            drainPendingEvictionsLocked();
            evictOneLocked(dev);
            m_mutex.unlock();
        } else {
            QMutexLocker pl(&m_pendingMutex);
            m_pendingEvictions.append(dev);
            m_hasPendingEvictions.store(true, std::memory_order_release);
        }
    }

    bool lookupCachedBounds(KisPaintDeviceSP srcDevice, QRect *outBounds)
    {
        if (!srcDevice || !outBounds) return false;
        QMutexLocker lock(&m_mutex);
        drainPendingEvictionsLocked();
        const quintptr key = reinterpret_cast<quintptr>(srcDevice.data());
        auto it = m_entries.find(key);
        if (it != m_entries.end() && it->seqNo == srcDevice->sequenceNumber() &&
            it->frameId == deviceFrameId(srcDevice.data()) &&
            it->offset == QPoint(srcDevice->x(), srcDevice->y()) &&
            it->cs == srcDevice->colorSpace()) {
            *outBounds = it->bounds;
            return true;
        }
        return false;
    }

    cudaTextureObject_t getOrUpload(KisPaintDeviceSP srcDevice, const QRect &srcBounds, int cudaFmt,
                                    bool allowCache = true, cudaArray_t *outUncachedArray = nullptr)
    {
        if (outUncachedArray) *outUncachedArray = nullptr;
        QMutexLocker lock(&m_mutex);
        drainPendingEvictionsLocked();
        const quintptr key = reinterpret_cast<quintptr>(srcDevice.data());
        const int seq = srcDevice->sequenceNumber();
        const int fid = deviceFrameId(srcDevice.data());
        const QPoint off(srcDevice->x(), srcDevice->y());
        auto it = m_entries.find(key);
        if (allowCache && it != m_entries.end() && it->seqNo == seq && it->frameId == fid &&
            it->offset == off && it->bounds == srcBounds && it->cs == srcDevice->colorSpace()) {
            it->lastUsed = ++m_clock;
            return it->texObj;
        }
        if (it != m_entries.end()) {
            if (it->texObj) cudaDestroyTextureObject(it->texObj);
            if (it->array) cudaFreeArray(it->array);
            if (m_totalBytes >= it->bytes) m_totalBytes -= it->bytes;
            m_entries.erase(it);
            m_entryCount.store(m_entries.size(), std::memory_order_relaxed);
        }

        const int w = srcBounds.width();
        const int h = srcBounds.height();
        const int bpp = int(srcDevice->colorSpace()->pixelSize());
        const size_t rawBytes = size_t(w) * size_t(h) * size_t(bpp);
        const size_t f4Bytes = size_t(w) * size_t(h) * sizeof(float4);

        // True LRU eviction to keep cache within MAX_ENTRIES and MAX_BYTES
        if (allowCache) {
            while (!m_entries.isEmpty() && (m_entries.size() >= MAX_ENTRIES || m_totalBytes + f4Bytes > MAX_BYTES)) {
                auto oldest = m_entries.begin();
                for (auto e = m_entries.begin(); e != m_entries.end(); ++e) {
                    if (e->lastUsed < oldest->lastUsed) {
                        oldest = e;
                    }
                }
                if (oldest->texObj) cudaDestroyTextureObject(oldest->texObj);
                if (oldest->array) cudaFreeArray(oldest->array);
                if (m_totalBytes >= oldest->bytes) m_totalBytes -= oldest->bytes;
                m_entries.erase(oldest);
            }
            m_entryCount.store(m_entries.size(), std::memory_order_relaxed);
        }

        KisCudaContext *ctx = KisCudaContext::instance();
        cudaSetDevice(ctx->primaryDevice());
        GpuScratchPool *pool = GpuScratchPool::instance();
        cudaStream_t st = pool->stream();

        uint8_t *staging = pool->ensureHost(rawBytes);
        if (!staging) return 0;
        parallelReadBytes(srcDevice, staging, srcBounds, bpp);

        uint8_t *d_raw = reinterpret_cast<uint8_t *>(pool->ensureRaw(rawBytes));
        float4 *d_f4 = reinterpret_cast<float4 *>(GpuScratchPool::ensure(
            pool->bufA, pool->capA, f4Bytes));
        if (!d_raw || !d_f4) return 0;
        cudaMemcpyAsync(d_raw, staging, rawBytes, cudaMemcpyHostToDevice, st);
        KisCuda::launchUnpackToPremulFloat4(d_raw, d_f4, w * h, cudaFmt, st);

        const cudaChannelFormatDesc desc = cudaCreateChannelDesc<float4>();
        cudaArray_t arr = nullptr;
        if (cudaMallocArray(&arr, &desc, size_t(w), size_t(h)) != cudaSuccess) {
            return 0;
        }
        cudaMemcpy2DToArrayAsync(arr, 0, 0, d_f4, size_t(w) * sizeof(float4),
                                 size_t(w) * sizeof(float4), size_t(h), cudaMemcpyDeviceToDevice, st);
        cudaStreamSynchronize(st);

        cudaResourceDesc res{};
        res.resType = cudaResourceTypeArray;
        res.res.array.array = arr;
        cudaTextureDesc td{};
        td.addressMode[0] = cudaAddressModeBorder;
        td.addressMode[1] = cudaAddressModeBorder;
        td.filterMode = cudaFilterModeLinear;
        td.readMode = cudaReadModeElementType;
        td.normalizedCoords = 0;
        cudaTextureObject_t texObj = 0;
        if (cudaCreateTextureObject(&texObj, &res, &td, nullptr) != cudaSuccess) {
            cudaFreeArray(arr);
            return 0;
        }

        if (allowCache) {
            srcDevice->markGpuTracked();
            CachedTransformTex e;
            e.array = arr;
            e.texObj = texObj;
            e.bounds = srcBounds;
            e.seqNo = seq;
            e.frameId = fid;
            e.offset = off;
            e.cs = srcDevice->colorSpace();
            e.bytes = f4Bytes;
            e.lastUsed = ++m_clock;
            m_entries.insert(key, e);
            m_totalBytes += f4Bytes;
            m_entryCount.store(m_entries.size(), std::memory_order_relaxed);
        } else if (outUncachedArray) {
            *outUncachedArray = arr;
        }
        return texObj;
    }

    ~TransformSourceTexCache()
    {
        if (KisCudaContext::instance()->isAvailable()) {
            for (auto &e : m_entries) {
                if (e.texObj) cudaDestroyTextureObject(e.texObj);
                if (e.array) cudaFreeArray(e.array);
            }
        }
    }

private:
    QMutex m_mutex;
    QMutex m_pendingMutex; // leaf lock only: never held across any other lock or CUDA call
    QVector<const KisPaintDevice *> m_pendingEvictions;
    std::atomic<bool> m_hasPendingEvictions{false};
    QHash<quintptr, CachedTransformTex> m_entries;
    size_t m_totalBytes = 0;
    uint64_t m_clock = 0;
    std::atomic<int> m_entryCount{0};
};

inline void decodeCpuPixel(int cudaFmt, const quint8 *px, float out[4])
{
    switch (cudaFmt) {
    case KisCuda::FmtBGRA8:
        out[0] = px[2] * (1.0f / 255.0f);
        out[1] = px[1] * (1.0f / 255.0f);
        out[2] = px[0] * (1.0f / 255.0f);
        out[3] = px[3] * (1.0f / 255.0f);
        break;
    case KisCuda::FmtBGRA16: {
        const uint16_t *p = reinterpret_cast<const uint16_t *>(px);
        out[0] = p[2] * (1.0f / 65535.0f);
        out[1] = p[1] * (1.0f / 65535.0f);
        out[2] = p[0] * (1.0f / 65535.0f);
        out[3] = p[3] * (1.0f / 65535.0f);
        break;
    }
    case KisCuda::FmtRGBA32F:
        std::memcpy(out, px, 4 * sizeof(float));
        break;
    case KisCuda::FmtAlpha8Op:
        out[0] = out[1] = out[2] = 0.0f;
        out[3] = px[0] * (1.0f / 255.0f);
        break;
    default:
        out[0] = out[1] = out[2] = out[3] = 0.0f;
        break;
    }
}

inline void encodeCpuPixel(int cudaFmt, const float c[4], quint8 *dst)
{
    auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); };
    switch (cudaFmt) {
    case KisCuda::FmtBGRA8:
        dst[0] = uint8_t(std::lround(clamp01(c[2]) * 255.0f));
        dst[1] = uint8_t(std::lround(clamp01(c[1]) * 255.0f));
        dst[2] = uint8_t(std::lround(clamp01(c[0]) * 255.0f));
        dst[3] = uint8_t(std::lround(clamp01(c[3]) * 255.0f));
        break;
    case KisCuda::FmtBGRA16: {
        uint16_t *p = reinterpret_cast<uint16_t *>(dst);
        p[0] = uint16_t(std::lround(clamp01(c[2]) * 65535.0f));
        p[1] = uint16_t(std::lround(clamp01(c[1]) * 65535.0f));
        p[2] = uint16_t(std::lround(clamp01(c[0]) * 65535.0f));
        p[3] = uint16_t(std::lround(clamp01(c[3]) * 65535.0f));
        break;
    }
    case KisCuda::FmtRGBA32F:
        std::memcpy(dst, c, 4 * sizeof(float));
        break;
    case KisCuda::FmtAlpha8Op:
        dst[0] = uint8_t(std::lround(clamp01(c[3]) * 255.0f));
        break;
    default:
        break;
    }
}

bool fastCpuSparseDownscaleTransform(KisPaintDeviceSP srcDevice,
                                     KisPaintDeviceSP dstDevice,
                                     const QRect &dstBounds,
                                     const KisCuda::ProjectiveTransformParams &p,
                                     int bpp)
{
    const int dstW = dstBounds.width();
    const int dstH = dstBounds.height();
    std::vector<uint8_t> dstBuf(size_t(dstW) * size_t(dstH) * size_t(bpp), 0);

    const int stripH = std::max(16, (dstH + 15) / 16);
    QVector<int> stripStarts;
    for (int y = 0; y < dstH; y += stripH) stripStarts.append(y);

    auto runStrip = [&](int yStart) {
        const int yEnd = std::min(dstH, yStart + stripH);
        KisRandomConstAccessorSP acc = srcDevice->createRandomConstAccessorNG();
        auto samplePremul = [&](int sx, int sy, float pm[4]) {
            if (sx < 0 || sy < 0 || sx >= p.srcW || sy >= p.srcH) {
                pm[0] = pm[1] = pm[2] = pm[3] = 0.0f;
                return;
            }
            acc->moveTo(p.srcOriginX + sx, p.srcOriginY + sy);
            float c[4];
            decodeCpuPixel(p.colorFmt, acc->oldRawData(), c);
            const float a = std::clamp(c[3], 0.0f, 1.0f);
            pm[0] = c[0] * a;
            pm[1] = c[1] * a;
            pm[2] = c[2] * a;
            pm[3] = a;
        };

        for (int ly = yStart; ly < yEnd; ++ly) {
            const float dy = float(p.dstOriginY + ly) + 0.5f;
            uint8_t *dstRow = dstBuf.data() + size_t(ly) * size_t(dstW) * size_t(bpp);
            for (int lx = 0; lx < dstW; ++lx) {
                const float dx = float(p.dstOriginX + lx) + 0.5f;
                const float w = p.invM[6] * dx + p.invM[7] * dy + p.invM[8];
                float out[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                if (std::fabs(w) > 1e-7f) {
                    const float invW = 1.0f / w;
                    const float sx = (p.invM[0] * dx + p.invM[1] * dy + p.invM[2]) * invW - float(p.srcOriginX);
                    const float sy = (p.invM[3] * dx + p.invM[4] * dy + p.invM[5]) * invW - float(p.srcOriginY);
                    if (sx >= 0.0f && sy >= 0.0f && sx < float(p.srcW) && sy < float(p.srcH)) {
                        if (p.nearestNeighbor) {
                            acc->moveTo(p.srcOriginX + int(std::floor(sx)), p.srcOriginY + int(std::floor(sy)));
                            decodeCpuPixel(p.colorFmt, acc->oldRawData(), out);
                        } else {
                            const float fx = sx - 0.5f;
                            const float fy = sy - 0.5f;
                            const int x0 = int(std::floor(fx));
                            const int y0 = int(std::floor(fy));
                            const float tx = fx - float(x0);
                            const float ty = fy - float(y0);
                            float c00[4], c10[4], c01[4], c11[4];
                            samplePremul(x0,     y0,     c00);
                            samplePremul(x0 + 1, y0,     c10);
                            samplePremul(x0,     y0 + 1, c01);
                            samplePremul(x0 + 1, y0 + 1, c11);
                            const float w00 = (1.0f - tx) * (1.0f - ty);
                            const float w10 = tx * (1.0f - ty);
                            const float w01 = (1.0f - tx) * ty;
                            const float w11 = tx * ty;
                            const float pmA = c00[3] * w00 + c10[3] * w10 + c01[3] * w01 + c11[3] * w11;
                            if (pmA > 1e-6f) {
                                const float invA = 1.0f / pmA;
                                out[0] = (c00[0] * w00 + c10[0] * w10 + c01[0] * w01 + c11[0] * w11) * invA;
                                out[1] = (c00[1] * w00 + c10[1] * w10 + c01[1] * w01 + c11[1] * w11) * invA;
                                out[2] = (c00[2] * w00 + c10[2] * w10 + c01[2] * w01 + c11[2] * w11) * invA;
                                out[3] = pmA;
                            }
                        }
                    }
                }
                encodeCpuPixel(p.colorFmt, out, dstRow + size_t(lx) * size_t(bpp));
            }
        }
    };

    if (stripStarts.size() > 1) {
        QtConcurrent::blockingMap(stripStarts, runStrip);
    } else if (!stripStarts.isEmpty()) {
        runStrip(stripStarts[0]);
    }

    dstDevice->clear();
    parallelWriteBytes(dstDevice, dstBuf.data(), dstBounds, bpp);
    return true;
}

void sparseParallelWriteBytes(KisPaintDeviceSP dev,
                              const uint8_t *src,
                              const QRect &fillExt,
                              const QRect &boundingRect,
                              const uint8_t *activeTiles,
                              int tileCols,
                              int bpp);

} // namespace

bool KisGpuImageOps::acquireTransformSourceTex(KisPaintDeviceSP srcDevice,
                                               int cudaFmt,
                                               QRect *outSrcBounds,
                                               quint64 *outTexObj)
{
    if (outSrcBounds) *outSrcBounds = QRect();
    if (outTexObj) *outTexObj = 0;
    if (!srcDevice || !KisCudaContext::instance()->isAvailable()) return false;

    QRect srcBounds;
    if (!TransformSourceTexCache::instance()->lookupCachedBounds(srcDevice, &srcBounds)) {
        srcBounds = srcDevice->exactBounds();
    }
    if (outSrcBounds) *outSrcBounds = srcBounds;
    if (srcBounds.isEmpty()) {
        return true;
    }
    if (srcBounds.width() > 16384 || srcBounds.height() > 16384) return false;

    QMutexLocker opsLock(&s_opsMutex);
    drainPendingFloodEvictsLocked();
    cudaTextureObject_t tex = TransformSourceTexCache::instance()->getOrUpload(
        srcDevice, srcBounds, cudaFmt, /*allowCache=*/true, nullptr);
    if (!tex) return false;
    if (outTexObj) *outTexObj = static_cast<quint64>(tex);
    return true;
}

bool KisGpuImageOps::transformDeviceProjective(KisPaintDeviceSP srcDevice,
                                               KisPaintDeviceSP dstDevice,
                                               const QTransform &forwardTransform,
                                               const QRect &cropBounds,
                                               bool nearestNeighbor)
{
    if (!srcDevice || !dstDevice || !KisCudaContext::instance()->isAvailable()) return false;
    if (*srcDevice->colorSpace() != *dstDevice->colorSpace()) return false;

    const KisGpuPixelFormat fmt = kisGpuFormatFromColorSpace(srcDevice->colorSpace());
    const int cudaFmt = toCudaFmt(fmt);
    if (cudaFmt < 0) return false;

    const bool allowCache = (srcDevice.data() != dstDevice.data());
    QRect srcBounds;
    if (!allowCache || !TransformSourceTexCache::instance()->lookupCachedBounds(srcDevice, &srcBounds)) {
        srcBounds = srcDevice->exactBounds();
    }
    if (srcBounds.isEmpty()) {
        dstDevice->clear();
        return true;
    }
    // Limit texture size to 16384x16384 (GPU hardware limit)
    if (srcBounds.width() > 16384 || srcBounds.height() > 16384) return false;

    bool invertible = false;
    const QTransform inv = forwardTransform.inverted(&invertible);
    if (!invertible) return false;

    QRect dstBounds = forwardTransform.mapRect(QRectF(srcBounds)).toAlignedRect().adjusted(-1, -1, 1, 1);
    if (!cropBounds.isEmpty()) {
        dstBounds &= cropBounds;
    }
    if (dstBounds.isEmpty()) {
        dstDevice->clear();
        return true;
    }
    if (dstBounds.width() > 16384 || dstBounds.height() > 16384) return false;

    const bool prof = KisGpuProfiler::enabled();
    QElapsedTimer tOp;
    if (prof) tOp.start();

    const int bpp = kisGpuBytesPerPixel(fmt);
    KisCuda::ProjectiveTransformParams p{};
    p.colorFmt = cudaFmt;
    p.srcOriginX = srcBounds.x();
    p.srcOriginY = srcBounds.y();
    p.srcW = srcBounds.width();
    p.srcH = srcBounds.height();
    p.dstOriginX = dstBounds.x();
    p.dstOriginY = dstBounds.y();
    p.dstW = dstBounds.width();
    p.dstH = dstBounds.height();
    p.nearestNeighbor = nearestNeighbor ? 1 : 0;
    // QTransform maps (x, y, 1) via row-vector [x y 1] * [m11 m12 m13; m21 m22 m23; m31 m32 m33]
    p.invM[0] = float(inv.m11()); p.invM[1] = float(inv.m21()); p.invM[2] = float(inv.m31());
    p.invM[3] = float(inv.m12()); p.invM[4] = float(inv.m22()); p.invM[5] = float(inv.m32());
    p.invM[6] = float(inv.m13()); p.invM[7] = float(inv.m23()); p.invM[8] = float(inv.m33());

    const int64_t srcPixels = int64_t(srcBounds.width()) * int64_t(srcBounds.height());
    const int64_t dstPixels = int64_t(dstBounds.width()) * int64_t(dstBounds.height());

    // Fast path for heavy thumbnail downscales (e.g. 4399x4730 -> 240x258):
    // sample only the few needed source pixels directly in parallel on CPU without
    // acquiring s_opsMutex, reading 167 MB, or allocating 333-670 MB of GPU cudaArray VRAM!
    if (!allowCache && dstPixels <= 262144 && srcPixels >= dstPixels * 4 && cudaFmt != KisCuda::FmtRGBA16F) {
        fastCpuSparseDownscaleTransform(srcDevice, dstDevice, dstBounds, p, bpp);
        if (prof) {
            KisGpuProfiler::log("TRANSFORM_CPU_THUMB src=%dx%d dst=%dx%d ms=%.2fms",
                                srcBounds.width(), srcBounds.height(),
                                dstBounds.width(), dstBounds.height(),
                                tOp.nsecsElapsed() * 1e-6);
        }
        return true;
    }

    QMutexLocker opsLock(&s_opsMutex);
    drainPendingFloodEvictsLocked();

    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    GpuScratchPool *pool = GpuScratchPool::instance();
    cudaStream_t st = pool->stream();

    const size_t dstBytes = size_t(dstBounds.width()) * size_t(dstBounds.height()) * size_t(bpp);

    if (!allowCache) {
        // One-shot in-place GPU transform: sample directly from linear d_srcRaw
        // (avoids 4x float4 unpack, cudaMallocArray, D2D copy, and cudaFreeArray).
        const size_t srcBytes = size_t(srcPixels) * size_t(bpp);
        uint8_t *h_buf = pool->ensureHost(std::max(srcBytes, dstBytes));
        uint8_t *d_src = reinterpret_cast<uint8_t *>(pool->ensureRaw(srcBytes));
        uint8_t *d_dst = reinterpret_cast<uint8_t *>(GpuScratchPool::ensure(pool->bufB, pool->capB, dstBytes));
        if (!h_buf || !d_src || !d_dst) return false;

        parallelReadBytes(srcDevice, h_buf, srcBounds, bpp);
        cudaMemcpyAsync(d_src, h_buf, srcBytes, cudaMemcpyHostToDevice, st);
        KisCuda::launchProjectiveTransformRaw(d_src, d_dst, p, st);
        cudaMemcpyAsync(h_buf, d_dst, dstBytes, cudaMemcpyDeviceToHost, st);
        cudaStreamSynchronize(st);

        dstDevice->clear();
        parallelWriteBytes(dstDevice, h_buf, dstBounds, bpp);
    } else {
        cudaTextureObject_t srcTex = TransformSourceTexCache::instance()->getOrUpload(
            srcDevice, srcBounds, cudaFmt, /*allowCache=*/true, nullptr);
        if (!srcTex) return false;

        const int tileCols = (dstBounds.width() + 63) / 64;
        const int tileRows = (dstBounds.height() + 63) / 64;
        const size_t tileBitmapBytes = size_t(tileCols) * size_t(tileRows);

        void *d_dst = pool->ensureRaw(dstBytes);
        uint8_t *h_dst = pool->ensureHost(dstBytes + tileBitmapBytes);
        uint8_t *d_activeTiles = reinterpret_cast<uint8_t *>(GpuScratchPool::ensure(pool->wH, pool->capWH, tileBitmapBytes));
        if (!d_dst || !h_dst || !d_activeTiles) return false;

        uint8_t *h_activeTiles = h_dst + dstBytes;
        KisCuda::launchProjectiveTransform(srcTex, reinterpret_cast<uint8_t *>(d_dst), p, st, d_activeTiles, tileCols);
        cudaMemcpyAsync(h_dst, d_dst, dstBytes, cudaMemcpyDeviceToHost, st);
        cudaMemcpyAsync(h_activeTiles, d_activeTiles, tileBitmapBytes, cudaMemcpyDeviceToHost, st);
        cudaStreamSynchronize(st);

        if (dstDevice != srcDevice && !dstDevice->exactBounds().isEmpty()) {
            dstDevice->clear();
        } else if (dstDevice == srcDevice) {
            dstDevice->clear();
        }
        sparseParallelWriteBytes(dstDevice, h_dst, dstBounds, dstBounds, h_activeTiles, tileCols, bpp);
    }

    if (prof) {
        KisGpuProfiler::log("TRANSFORM_GPU src=%dx%d dst=%dx%d ms=%.2fms",
                            srcBounds.width(), srcBounds.height(),
                            dstBounds.width(), dstBounds.height(),
                            tOp.nsecsElapsed() * 1e-6);
    }
    return true;
}

bool KisGpuImageOps::transformDeviceWarp(KisPaintDeviceSP srcDevice,
                                         KisPaintDeviceSP dstDevice,
                                         int warpType,
                                         const QVector<QPointF> &origPoints,
                                         const QVector<QPointF> &transfPoints,
                                         qreal alpha,
                                         const QRect &cropBounds)
{
    if (!srcDevice || !dstDevice || !KisCudaContext::instance()->isAvailable()) return false;
    if (*srcDevice->colorSpace() != *dstDevice->colorSpace()) return false;
    if (origPoints.size() < 2 || origPoints.size() != transfPoints.size() || origPoints.size() > KisCuda::MAX_WARP_POINTS) {
        return false;
    }
    if (warpType < 0 || warpType > 2) return false;

    const KisGpuPixelFormat fmt = kisGpuFormatFromColorSpace(srcDevice->colorSpace());
    const int cudaFmt = toCudaFmt(fmt);
    if (cudaFmt < 0) return false;

    QRect srcBounds;
    if (srcDevice.data() == dstDevice.data() || !TransformSourceTexCache::instance()->lookupCachedBounds(srcDevice, &srcBounds)) {
        srcBounds = srcDevice->exactBounds();
    }
    if (srcBounds.isEmpty()) {
        dstDevice->clear();
        return true;
    }
    if (srcBounds.width() > 16384 || srcBounds.height() > 16384) return false;

    // Compute output bounds covering srcBounds + transformed control points (with margin)
    QRectF dstF(srcBounds);
    for (const QPointF &pt : transfPoints) {
        dstF |= QRectF(pt.x() - 1.0, pt.y() - 1.0, 2.0, 2.0);
    }
    // Expand by maximum control-point displacement so warped extremities are never clipped
    qreal maxDisp = 0.0;
    for (int i = 0; i < origPoints.size(); ++i) {
        const QPointF d = transfPoints[i] - origPoints[i];
        maxDisp = std::max(maxDisp, std::hypot(d.x(), d.y()));
    }
    const int pad = int(std::ceil(maxDisp)) + 4;
    QRect dstBounds = srcBounds.adjusted(-pad, -pad, pad, pad);
    if (!cropBounds.isEmpty()) {
        dstBounds &= cropBounds;
    }
    if (dstBounds.isEmpty()) {
        dstDevice->clear();
        return true;
    }
    if (dstBounds.width() > 16384 || dstBounds.height() > 16384) return false;

    const bool prof = KisGpuProfiler::enabled();
    QElapsedTimer tOp;
    if (prof) tOp.start();

    QMutexLocker opsLock(&s_opsMutex);
    drainPendingFloodEvictsLocked();
    cudaTextureObject_t srcTex = TransformSourceTexCache::instance()->getOrUpload(srcDevice, srcBounds, cudaFmt);
    if (!srcTex) return false;

    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    GpuScratchPool *pool = GpuScratchPool::instance();
    cudaStream_t st = pool->stream();

    const int bpp = kisGpuBytesPerPixel(fmt);
    const size_t dstBytes = size_t(dstBounds.width()) * size_t(dstBounds.height()) * size_t(bpp);
    const int tileCols = (dstBounds.width() + 63) / 64;
    const int tileRows = (dstBounds.height() + 63) / 64;
    const size_t tileBitmapBytes = size_t(tileCols) * size_t(tileRows);

    void *d_dst = pool->ensureRaw(dstBytes);
    uint8_t *h_dst = pool->ensureHost(dstBytes);
    uint8_t *d_activeTiles = reinterpret_cast<uint8_t *>(GpuScratchPool::ensure(pool->wH, pool->capWH, tileBitmapBytes));
    if (!d_dst || !h_dst || !d_activeTiles) return false;

    KisCuda::GpuWarpParams p{};
    p.colorFmt = cudaFmt;
    p.warpType = warpType;
    p.srcOriginX = srcBounds.x();
    p.srcOriginY = srcBounds.y();
    p.srcW = srcBounds.width();
    p.srcH = srcBounds.height();
    p.dstOriginX = dstBounds.x();
    p.dstOriginY = dstBounds.y();
    p.dstW = dstBounds.width();
    p.dstH = dstBounds.height();
    p.numPoints = origPoints.size();
    p.alpha = float(alpha);
    for (int i = 0; i < origPoints.size(); ++i) {
        p.dstPtsX[i] = float(transfPoints[i].x());
        p.dstPtsY[i] = float(transfPoints[i].y());
        p.srcPtsX[i] = float(origPoints[i].x());
        p.srcPtsY[i] = float(origPoints[i].y());
    }

    KisCuda::launchWarpTransform(srcTex, reinterpret_cast<uint8_t *>(d_dst), p, st, d_activeTiles, tileCols);
    std::vector<uint8_t> h_activeTiles(tileBitmapBytes);
    cudaMemcpyAsync(h_dst, d_dst, dstBytes, cudaMemcpyDeviceToHost, st);
    cudaMemcpyAsync(h_activeTiles.data(), d_activeTiles, tileBitmapBytes, cudaMemcpyDeviceToHost, st);
    cudaStreamSynchronize(st);

    dstDevice->clear();
    sparseParallelWriteBytes(dstDevice, h_dst, dstBounds, dstBounds, h_activeTiles.data(), tileCols, bpp);

    if (prof) {
        KisGpuProfiler::log("WARP_GPU type=%d pts=%d dst=%dx%d ms=%.2fms",
                            warpType, origPoints.size(), dstBounds.width(), dstBounds.height(),
                            tOp.nsecsElapsed() * 1e-6);
    }
    return true;
}

bool KisGpuImageOps::applyGaussianBlur(KisPaintDeviceSP device,
                                       const QRect &rect,
                                       qreal xRadius,
                                       qreal yRadius,
                                       const QBitArray &channelFlags)
{
    if (!device || rect.isEmpty() || !KisCudaContext::instance()->isAvailable()) return false;
    if (xRadius <= 0.0 && yRadius <= 0.0) return true;
    // Allow LoD filter previews (>= 64x64) to run pure CUDA
    if (int64_t(rect.width()) * int64_t(rect.height()) < 4096 && xRadius < 3.0 && yRadius < 3.0) {
        return false;
    }

    const KisGpuPixelFormat fmt = kisGpuFormatFromColorSpace(device->colorSpace());
    const int cudaFmt = toCudaFmt(fmt);
    if (cudaFmt < 0) return false;

    const auto buildWeights = [](qreal radius) -> std::vector<float> {
        if (radius <= 0.0) return {1.0f};
        const double sigma = 0.3 * radius + 0.3;
        const int kSize = 6 * int(std::ceil(sigma)) + 1;
        const int halfK = kSize / 2;
        std::vector<float> w(static_cast<size_t>(kSize));
        double sum = 0.0;
        const double inv2s2 = 1.0 / (2.0 * sigma * sigma);
        for (int i = 0; i < kSize; ++i) {
            const double d = double(i - halfK);
            const double v = std::exp(-d * d * inv2s2);
            w[size_t(i)] = float(v);
            sum += v;
        }
        const float invSum = float(1.0 / sum);
        for (float &v : w) v *= invSum;
        return w;
    };

    const std::vector<float> wH = buildWeights(xRadius);
    const std::vector<float> wV = buildWeights(yRadius);
    const int halfH = int(wH.size()) / 2;
    const int halfV = int(wV.size()) / 2;

    const QRect srcRect = rect.adjusted(-halfH, -halfV, halfH, halfV);
    const int srcW = srcRect.width();
    const int srcH = srcRect.height();
    const int dstW = rect.width();
    const int dstH = rect.height();
    const int bpp = kisGpuBytesPerPixel(fmt);

    const size_t srcRawBytes = size_t(srcW) * size_t(srcH) * size_t(bpp);
    const size_t dstRawBytes = size_t(dstW) * size_t(dstH) * size_t(bpp);
    const size_t srcF4Bytes = size_t(srcW) * size_t(srcH) * sizeof(float4);
    const size_t midF4Bytes = size_t(dstW) * size_t(srcH) * sizeof(float4);
    const size_t dstF4Bytes = size_t(dstW) * size_t(dstH) * sizeof(float4);

    const bool prof = KisGpuProfiler::enabled();
    QElapsedTimer tBlur;
    if (prof) tBlur.start();

    QMutexLocker opsLock(&s_opsMutex);

    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    cudaStream_t st = GpuScratchPool::instance()->stream();
    GpuScratchPool *pool = GpuScratchPool::instance();

    uint8_t *staging = GpuScratchPool::instance()->ensureHost(std::max(srcRawBytes, dstRawBytes));
    if (!staging) return false;

    parallelReadBytes(device, staging, srcRect, bpp);

    const uint8_t chMask = (cudaFmt == KisCuda::FmtAlpha8Op) ? KisCuda::CHANNEL_MASK_ALL : channelMaskFor(channelFlags, cudaFmt);
    const bool needOrigDst = (chMask != KisCuda::CHANNEL_MASK_ALL);

    uint8_t *d_raw = reinterpret_cast<uint8_t *>(GpuScratchPool::instance()->ensureRaw(std::max(srcRawBytes, dstRawBytes)));
    float4 *d_bufA = reinterpret_cast<float4 *>(GpuScratchPool::ensure(pool->bufA, pool->capA, std::max(srcF4Bytes, dstF4Bytes)));
    float4 *d_bufB = reinterpret_cast<float4 *>(GpuScratchPool::ensure(pool->bufB, pool->capB, midF4Bytes));
    float *d_wH = GpuScratchPool::ensure(pool->wH, pool->capWH, wH.size() * sizeof(float));
    float *d_wV = GpuScratchPool::ensure(pool->wV, pool->capWV, wV.size() * sizeof(float));
    uint8_t *d_origDst = needOrigDst
        ? reinterpret_cast<uint8_t *>(GpuScratchPool::ensure(pool->bufOrig, pool->capOrig, dstRawBytes))
        : nullptr;

    if (!d_raw || !d_bufA || !d_bufB || !d_wH || !d_wV || (needOrigDst && !d_origDst)) {
        return false;
    }

    cudaMemcpyAsync(d_raw, staging, srcRawBytes, cudaMemcpyHostToDevice, st);
    cudaMemcpyAsync(d_wH, wH.data(), wH.size() * sizeof(float), cudaMemcpyHostToDevice, st);
    cudaMemcpyAsync(d_wV, wV.data(), wV.size() * sizeof(float), cudaMemcpyHostToDevice, st);
    KisCuda::launchUnpackToPremulFloat4(d_raw, d_bufA, srcW * srcH, cudaFmt, st);

    if (needOrigDst) {
        cudaStreamSynchronize(st);
        parallelReadBytes(device, staging, rect, bpp);
        cudaMemcpyAsync(d_origDst, staging, dstRawBytes, cudaMemcpyHostToDevice, st);
    }

    // Pass 1: Horizontal blur (srcW x srcH -> dstW x srcH, offset X = halfH)
    KisCuda::launchGaussianBlurPass(d_bufA, d_bufB, srcW, srcH, dstW, srcH, halfH, 0, d_wH, halfH, 1, st);
    // Pass 2: Vertical blur (dstW x srcH -> dstW x dstH, offset Y = halfV)
    KisCuda::launchGaussianBlurPass(d_bufB, d_bufA, dstW, srcH, dstW, dstH, 0, halfV, d_wV, halfV, 0, st);

    KisCuda::launchPackFromPremulFloat4(d_bufA, d_origDst, d_raw, dstW * dstH, cudaFmt, chMask, st);
    cudaMemcpyAsync(staging, d_raw, dstRawBytes, cudaMemcpyDeviceToHost, st);
    cudaStreamSynchronize(st);

    parallelWriteBytes(device, staging, rect, bpp);

    if (prof) {
        KisGpuProfiler::log("GAUSS_BLUR_GPU rect=%dx%d r=%.1fx%.1f ms=%.2fms",
                            dstW, dstH, xRadius, yRadius, tBlur.nsecsElapsed() * 1e-6);
    }
    return true;
}

bool KisGpuImageOps::applyColorFilter(KisPaintDeviceSP device,
                                      const QRect &rect,
                                      const QString &filterId,
                                      const KisFilterConfigurationSP config)
{
    if (!device || rect.isEmpty() || !KisCudaContext::instance()->isAvailable()) return false;
    const int64_t nPixels = int64_t(rect.width()) * int64_t(rect.height());
    // Allow even small LoD filter previews (>= 64x64) to execute pure CUDA
    if (nPixels < 4096 || nPixels > 256LL * 1024LL * 1024LL) return false;

    const KisGpuPixelFormat fmt = kisGpuFormatFromColorSpace(device->colorSpace());
    const int cudaFmt = toCudaFmt(fmt);
    if (cudaFmt < 0) return false;
    if (cudaFmt == KisCuda::FmtAlpha8Op &&
        filterId != QLatin1String("invert") &&
        filterId != QLatin1String("threshold") &&
        filterId != QLatin1String("posterize")) {
        return false;
    }

    // 1D Per-Channel LUT path for Levels (per-channel mode) and Color Adjustment Curves (perchannel)
    if ((filterId == QLatin1String("levels") || filterId == QLatin1String("perchannel")) && config) {
        float lutRGBA[4 * 256];
        auto fillIdentity = [&](int ch) {
            for (int i = 0; i < 256; ++i) lutRGBA[ch * 256 + i] = float(i) * (1.0f / 255.0f);
        };
        for (int ch = 0; ch < 4; ++ch) fillIdentity(ch);

        // Both filters store their per-channel curves in stock's virtual-channel layout
        // (KisMultiChannelUtils::getVirtualChannels): 8 = [all colours, R, G, B, A, H, S, L]
        // (Krita 5.1+), 6 = [all colours, R, G, B, A, L], 4 = [R, G, B, A] (< 3.0). Stock
        // applies the R/G/B/A curves first, then "all colours" to R, G and B (never alpha),
        // then H/S/L. A used H/S/L curve has no 1D LUT form: the CPU path takes it.
        // `transferAt(i)`: slot i's 256-entry transfer, empty for identity / missing.
        auto lutFromLayout = [&](int nT, const std::function<QVector<quint16>(int)> &transferAt) -> bool {
            if (nT != 8 && nT != 6 && nT != 4) return false;
            for (int vi = 5; vi < nT; ++vi) {
                if (!transferAt(vi).isEmpty()) return false;
            }
            const bool hasMaster = (nT >= 6);
            const QVector<quint16> masterT = hasMaster ? transferAt(0) : QVector<quint16>();
            const int baseIdx = hasMaster ? 1 : 0;
            for (int ch = 0; ch < 4; ++ch) {
                const QVector<quint16> chT = transferAt(baseIdx + ch);
                for (int i = 0; i < 256; ++i) {
                    float v = chT.isEmpty() ? (float(i) * (1.0f / 255.0f)) : (float(chT[i]) * (1.0f / 65535.0f));
                    if (ch < 3 && !masterT.isEmpty()) {
                        const float mf = std::clamp(v, 0.0f, 1.0f) * 255.0f;
                        const int m0 = std::min(255, std::max(0, int(std::floor(mf))));
                        const int m1 = std::min(255, m0 + 1);
                        const float mt = mf - float(m0);
                        v = (float(masterT[m0]) * (1.0f - mt) + float(masterT[m1]) * mt) * (1.0f / 65535.0f);
                    }
                    lutRGBA[ch * 256 + i] = v;
                }
            }
            return true;
        };

        bool lutReady = false;
        if (filterId == QLatin1String("levels")) {
            if (config->getString("mode", "lightness") == QLatin1String("channels")) {
                // the alpha curve is slot 4 in the current layout (was read as slot 3,
                // with every colour curve one slot off)
                lutReady = lutFromLayout(config->getInt("number_of_channels", 0), [&](int i) {
                    const QString s = config->getString(QStringLiteral("channel_%1").arg(i), QString());
                    if (s.isEmpty()) return QVector<quint16>();
                    const KisLevelsCurve lc(s);
                    return lc.isIdentity() ? QVector<quint16>() : lc.uint16Transfer(256);
                });
                if (!lutReady) return false;            // a layout or H/S/L curve the LUT can't do
            } else {
                // Default Levels Lightness mode: apply 1D lightness transfer preserving hue/saturation
                const QString ls = config->getString(QStringLiteral("lightness"), QString());
                const KisLevelsCurve lc = ls.isEmpty() ? KisLevelsCurve() : KisLevelsCurve(ls);
                if (lc.isIdentity()) return true;
                const QVector<quint16> t = lc.uint16Transfer(256);
                float lutL[256];
                for (int i = 0; i < 256; ++i) lutL[i] = float(t[i]) * (1.0f / 65535.0f);

                const bool prof = KisGpuProfiler::enabled();
                QElapsedTimer tOp;
                if (prof) tOp.start();

                QMutexLocker opsLock(&s_opsMutex);
                KisCudaContext *ctx = KisCudaContext::instance();
                cudaSetDevice(ctx->primaryDevice());
                cudaStream_t st = GpuScratchPool::instance()->stream();
                GpuScratchPool *pool = GpuScratchPool::instance();

                const int bpp = kisGpuBytesPerPixel(fmt);
                const size_t rawBytes = size_t(nPixels) * size_t(bpp);
                uint8_t *staging = GpuScratchPool::instance()->ensureHost(rawBytes);
                uint8_t *d_px = reinterpret_cast<uint8_t *>(GpuScratchPool::instance()->ensureRaw(rawBytes));
                float *d_lut = GpuScratchPool::ensure(pool->wH, pool->capWH, sizeof(lutL));
                if (!staging || !d_px || !d_lut) return false;

                parallelReadBytes(device, staging, rect, bpp);
                cudaMemcpyAsync(d_px, staging, rawBytes, cudaMemcpyHostToDevice, st);
                cudaMemcpyAsync(d_lut, lutL, sizeof(lutL), cudaMemcpyHostToDevice, st);
                KisCuda::launchLightnessLutFilter(d_px, int(nPixels), cudaFmt, d_lut, st);
                cudaMemcpyAsync(staging, d_px, rawBytes, cudaMemcpyDeviceToHost, st);
                cudaStreamSynchronize(st);
                parallelWriteBytes(device, staging, rect, bpp);

                if (prof) {
                    KisGpuProfiler::log("LEVELS_LIGHTNESS_GPU rect=%dx%d ms=%.2fms",
                                        rect.width(), rect.height(), tOp.nsecsElapsed() * 1e-6);
                }
                return true;
            }
        } else {
            // perchannel (Color Adjustment Curves): the same layout, curves in curve%1
            lutReady = lutFromLayout(config->getInt("nTransfers", 0), [&](int i) {
                const QString s = config->getString(QStringLiteral("curve%1").arg(i), QString());
                if (s.isEmpty()) return QVector<quint16>();
                const KisCubicCurve cc(s);
                return cc.isIdentity() ? QVector<quint16>() : cc.uint16Transfer(256);
            });
        }

        if (lutReady) {
            const bool prof = KisGpuProfiler::enabled();
            QElapsedTimer tOp;
            if (prof) tOp.start();

            QMutexLocker opsLock(&s_opsMutex);
            KisCudaContext *ctx = KisCudaContext::instance();
            cudaSetDevice(ctx->primaryDevice());
            cudaStream_t st = GpuScratchPool::instance()->stream();
            GpuScratchPool *pool = GpuScratchPool::instance();

            const int bpp = kisGpuBytesPerPixel(fmt);
            const size_t rawBytes = size_t(nPixels) * size_t(bpp);
            uint8_t *staging = GpuScratchPool::instance()->ensureHost(rawBytes);
            uint8_t *d_px = reinterpret_cast<uint8_t *>(GpuScratchPool::instance()->ensureRaw(rawBytes));
            float *d_lut = GpuScratchPool::ensure(pool->wH, pool->capWH, sizeof(lutRGBA));
            if (!staging || !d_px || !d_lut) return false;

            parallelReadBytes(device, staging, rect, bpp);
            cudaMemcpyAsync(d_px, staging, rawBytes, cudaMemcpyHostToDevice, st);
            cudaMemcpyAsync(d_lut, lutRGBA, sizeof(lutRGBA), cudaMemcpyHostToDevice, st);
            KisCuda::launchChannelLutFilter(d_px, int(nPixels), cudaFmt, d_lut, st);
            cudaMemcpyAsync(staging, d_px, rawBytes, cudaMemcpyDeviceToHost, st);
            cudaStreamSynchronize(st);
            parallelWriteBytes(device, staging, rect, bpp);

            if (prof) {
                KisGpuProfiler::log("LUT_FILTER_GPU id=%s rect=%dx%d ms=%.2fms",
                                    filterId.toUtf8().constData(), rect.width(), rect.height(),
                                    tOp.nsecsElapsed() * 1e-6);
            }
            return true;
        }
        return false;
    }

    KisCuda::GpuColorFilterParams p{};
    p.colorFmt = cudaFmt;

    if (filterId == QLatin1String("invert")) {
        p.op = KisCuda::ColorFilterInvert;
    } else if (filterId == QLatin1String("desaturate")) {
        p.op = KisCuda::ColorFilterDesaturate;
        p.subType = config ? config->getInt("type", 0) : 0;
    } else if (filterId == QLatin1String("hsvadjustment")) {
        if (!config) return false;
        const int type = config->getInt("type", 1);
        const bool colorize = config->getBool("colorize", false);
        const bool compat = config->getBool("compatibilityMode", true);
        // Handle modern non-colorize HSV(0), HSL(1), HSI(2), HSY(3) on GPU
        if (colorize || compat || type < 0 || type > 3) return false;
        p.op = KisCuda::ColorFilterHsv;
        p.subType = type;
        p.p0 = float(config->getInt("h", 0)) / 180.0f;
        p.p1 = float(config->getInt("s", 0)) / 100.0f;
        p.p2 = float(config->getInt("v", 0)) / 100.0f;
        const auto luma = device->colorSpace()->lumaCoefficients();
        p.lumaR = float(luma[0]);
        p.lumaG = float(luma[1]);
        p.lumaB = float(luma[2]);
    } else if (filterId == QLatin1String("colorbalance")) {
        if (!config) return false;
        p.op = KisCuda::ColorFilterColorBalance;
        p.subType = config->getBool("preserve_luminosity", true) ? 1 : 0;
        p.cbShadows[0] = float(config->getInt("cyan_red_shadows", 0)) * 0.01f;
        p.cbShadows[1] = float(config->getInt("magenta_green_shadows", 0)) * 0.01f;
        p.cbShadows[2] = float(config->getInt("yellow_blue_shadows", 0)) * 0.01f;
        p.cbMidtones[0] = float(config->getInt("cyan_red_midtones", 0)) * 0.01f;
        p.cbMidtones[1] = float(config->getInt("magenta_green_midtones", 0)) * 0.01f;
        p.cbMidtones[2] = float(config->getInt("yellow_blue_midtones", 0)) * 0.01f;
        p.cbHighlights[0] = float(config->getInt("cyan_red_highlights", 0)) * 0.01f;
        p.cbHighlights[1] = float(config->getInt("magenta_green_highlights", 0)) * 0.01f;
        p.cbHighlights[2] = float(config->getInt("yellow_blue_highlights", 0)) * 0.01f;
    } else if (filterId == QLatin1String("threshold")) {
        if (!config) return false;
        p.op = KisCuda::ColorFilterThreshold;
        p.p0 = float(config->getInt("threshold", 128)) / 255.0f;
        const auto luma = device->colorSpace()->lumaCoefficients();
        p.lumaR = float(luma[0]);
        p.lumaG = float(luma[1]);
        p.lumaB = float(luma[2]);
    } else if (filterId == QLatin1String("posterize")) {
        if (!config) return false;
        p.op = KisCuda::ColorFilterPosterize;
        p.p0 = float(std::max(2, config->getInt("steps", 16)));
    } else if (filterId == QLatin1String("asc-cdl")) {
        if (!config) return false;
        p.op = KisCuda::ColorFilterAscCdl;
        const KoColorSpace *cs = device->colorSpace();
        KoColor black(Qt::black, cs);
        KoColor white(Qt::white, cs);
        KoColor slope = config->getColor("slope", white);
        KoColor offset = config->getColor("offset", black);
        KoColor power = config->getColor("power", white);
        slope.convertTo(cs); offset.convertTo(cs); power.convertTo(cs);
        QColor qs = slope.toQColor(), qo = offset.toQColor(), qp = power.toQColor();
        p.cbShadows[0] = float(qs.redF());    p.cbShadows[1] = float(qs.greenF());    p.cbShadows[2] = float(qs.blueF());
        p.cbMidtones[0] = float(qo.redF());   p.cbMidtones[1] = float(qo.greenF());   p.cbMidtones[2] = float(qo.blueF());
        p.cbHighlights[0] = float(qp.redF()); p.cbHighlights[1] = float(qp.greenF()); p.cbHighlights[2] = float(qp.blueF());
    } else if (filterId == QLatin1String("normalize")) {
        p.op = KisCuda::ColorFilterNormalize;
    } else if (filterId == QLatin1String("colortoalpha")) {
        if (!config) return false;
        p.op = KisCuda::ColorFilterColorToAlpha;
        const QColor target = config->getColor("targetcolor", KoColor(Qt::white, device->colorSpace())).toQColor();
        p.cbShadows[0] = float(target.redF());
        p.cbShadows[1] = float(target.greenF());
        p.cbShadows[2] = float(target.blueF());
        p.p0 = float(std::clamp(config->getInt("threshold", 100), 1, 255)) / 255.0f;
    } else if (filterId == QLatin1String("dodge") || filterId == QLatin1String("burn")) {
        if (!config) return false;
        p.op = KisCuda::ColorFilterDodgeBurn;
        const int t = std::clamp(config->getInt("type", 0), 0, 2); // 0=midtones,1=highlights,2=shadows
        p.subType = (filterId == QLatin1String("dodge")) ? t : (t + 3);
        p.p0 = float(config->getDouble("exposure", 0.5));
    } else {
        return false;
    }

    const bool prof = KisGpuProfiler::enabled();
    QElapsedTimer tOp;
    if (prof) tOp.start();

    QMutexLocker opsLock(&s_opsMutex);
    drainPendingFloodEvictsLocked();
    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    cudaStream_t st = GpuScratchPool::instance()->stream();

    const int bpp = kisGpuBytesPerPixel(fmt);
    const size_t rawBytes = size_t(nPixels) * size_t(bpp);
    uint8_t *staging = GpuScratchPool::instance()->ensureHost(rawBytes);
    uint8_t *d_px = reinterpret_cast<uint8_t *>(GpuScratchPool::instance()->ensureRaw(rawBytes));
    if (!staging || !d_px) return false;

    parallelReadBytes(device, staging, rect, bpp);
    cudaMemcpyAsync(d_px, staging, rawBytes, cudaMemcpyHostToDevice, st);
    KisCuda::launchColorFilter(d_px, int(nPixels), p, st);
    cudaMemcpyAsync(staging, d_px, rawBytes, cudaMemcpyDeviceToHost, st);
    cudaStreamSynchronize(st);
    parallelWriteBytes(device, staging, rect, bpp);

    if (prof) {
        KisGpuProfiler::log("COLOR_FILTER_GPU id=%s rect=%dx%d ms=%.2fms",
                            filterId.toUtf8().constData(), rect.width(), rect.height(),
                            tOp.nsecsElapsed() * 1e-6);
    }
    return true;
}

bool KisGpuImageOps::applyMotionBlur(KisPaintDeviceSP device,
                                     const QRect &rect,
                                     qreal angleDegrees,
                                     qreal lengthPx,
                                     const QBitArray &channelFlags)
{
    if (!device || rect.isEmpty() || !KisCudaContext::instance()->isAvailable()) return false;
    if (lengthPx <= 0.5) return true;
    if (int64_t(rect.width()) * int64_t(rect.height()) < 4096 && lengthPx < 4.0) return false;

    const KisGpuPixelFormat fmt = kisGpuFormatFromColorSpace(device->colorSpace());
    const int cudaFmt = toCudaFmt(fmt);
    if (cudaFmt < 0) return false;

    const double rad = angleDegrees * (M_PI / 180.0);
    const double cosA = std::cos(rad);
    const double sinA = std::sin(rad);
    const int halfW = int(std::ceil(0.5 * lengthPx * std::fabs(cosA))) + 1;
    const int halfH = int(std::ceil(0.5 * lengthPx * std::fabs(sinA))) + 1;
    const int numSamples = std::max(3, int(std::ceil(lengthPx)) | 1);
    const float stepLen = float(lengthPx / double(numSamples - 1));
    const float dxStep = float(cosA) * stepLen;
    const float dyStep = float(sinA) * stepLen;

    const QRect srcRect = rect.adjusted(-halfW, -halfH, halfW, halfH);
    const int srcW = srcRect.width();
    const int srcH = srcRect.height();
    const int dstW = rect.width();
    const int dstH = rect.height();
    const int bpp = kisGpuBytesPerPixel(fmt);

    const size_t srcRawBytes = size_t(srcW) * size_t(srcH) * size_t(bpp);
    const size_t dstRawBytes = size_t(dstW) * size_t(dstH) * size_t(bpp);
    const size_t srcF4Bytes = size_t(srcW) * size_t(srcH) * sizeof(float4);
    const size_t dstF4Bytes = size_t(dstW) * size_t(dstH) * sizeof(float4);

    const bool prof = KisGpuProfiler::enabled();
    QElapsedTimer tOp;
    if (prof) tOp.start();

    QMutexLocker opsLock(&s_opsMutex);
    drainPendingFloodEvictsLocked();
    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    cudaStream_t st = GpuScratchPool::instance()->stream();
    GpuScratchPool *pool = GpuScratchPool::instance();

    uint8_t *staging = GpuScratchPool::instance()->ensureHost(std::max(srcRawBytes, dstRawBytes));
    if (!staging) return false;
    parallelReadBytes(device, staging, srcRect, bpp);

    const uint8_t chMask = (cudaFmt == KisCuda::FmtAlpha8Op) ? KisCuda::CHANNEL_MASK_ALL : channelMaskFor(channelFlags, cudaFmt);
    const bool needOrigDst = (chMask != KisCuda::CHANNEL_MASK_ALL);

    uint8_t *d_raw = reinterpret_cast<uint8_t *>(GpuScratchPool::instance()->ensureRaw(std::max(srcRawBytes, dstRawBytes)));
    float4 *d_srcF4 = reinterpret_cast<float4 *>(GpuScratchPool::ensure(pool->bufA, pool->capA, srcF4Bytes));
    float4 *d_dstF4 = reinterpret_cast<float4 *>(GpuScratchPool::ensure(pool->bufB, pool->capB, dstF4Bytes));
    uint8_t *d_origDst = needOrigDst
        ? reinterpret_cast<uint8_t *>(GpuScratchPool::ensure(pool->bufOrig, pool->capOrig, dstRawBytes))
        : nullptr;
    if (!d_raw || !d_srcF4 || !d_dstF4 || (needOrigDst && !d_origDst)) return false;

    cudaMemcpyAsync(d_raw, staging, srcRawBytes, cudaMemcpyHostToDevice, st);
    KisCuda::launchUnpackToPremulFloat4(d_raw, d_srcF4, srcW * srcH, cudaFmt, st);

    if (needOrigDst) {
        cudaStreamSynchronize(st);
        parallelReadBytes(device, staging, rect, bpp);
        cudaMemcpyAsync(d_origDst, staging, dstRawBytes, cudaMemcpyHostToDevice, st);
    }

    KisCuda::launchMotionBlur(d_srcF4, d_dstF4, srcW, srcH, dstW, dstH, halfW, halfH, dxStep, dyStep, numSamples, st);
    KisCuda::launchPackFromPremulFloat4(d_dstF4, d_origDst, d_raw, dstW * dstH, cudaFmt, chMask, st);
    cudaMemcpyAsync(staging, d_raw, dstRawBytes, cudaMemcpyDeviceToHost, st);
    cudaStreamSynchronize(st);

    parallelWriteBytes(device, staging, rect, bpp);

    if (prof) {
        KisGpuProfiler::log("MOTION_BLUR_GPU rect=%dx%d len=%.1f angle=%.1f ms=%.2fms",
                            dstW, dstH, lengthPx, angleDegrees, tOp.nsecsElapsed() * 1e-6);
    }
    return true;
}

bool KisGpuImageOps::applyConvolution2D(KisPaintDeviceSP src,
                                        KisPaintDeviceSP dst,
                                        const QPoint &srcPos,
                                        const QPoint &dstPos,
                                        const QSize &areaSize,
                                        const KisConvolutionKernel *kernel,
                                        const QBitArray &channelFlags)
{
    if (!src || !dst || !kernel || areaSize.isEmpty() || !KisCudaContext::instance()->isAvailable()) return false;
    if (*src->colorSpace() != *dst->colorSpace()) return false;

    const int kW = int(kernel->width());
    const int kH = int(kernel->height());
    if (kW <= 0 || kH <= 0 || (kW & 1) == 0 || (kH & 1) == 0 || kW * kH > 4225) return false;

    const int64_t nPixels = int64_t(areaSize.width()) * int64_t(areaSize.height());
    if (nPixels < 4096) return false;

    const KisGpuPixelFormat fmt = kisGpuFormatFromColorSpace(src->colorSpace());
    const int cudaFmt = toCudaFmt(fmt);
    if (cudaFmt < 0) return false;

    const double factor = kernel->factor();
    const float invFactor = (std::fabs(factor) > 1e-9) ? float(1.0 / factor) : 1.0f;
    const float offset = float(kernel->offset());

    std::vector<float> hKernel(static_cast<size_t>(kW * kH));
    const Eigen::Matrix<qreal, Eigen::Dynamic, Eigen::Dynamic> &mat = *kernel->data();
    for (int r = 0; r < kH; ++r) {
        for (int c = 0; c < kW; ++c) {
            hKernel[static_cast<size_t>(r * kW + c)] = float(mat(r, c));
        }
    }

    const int halfW = kW / 2;
    const int halfH = kH / 2;
    const QRect srcRect(srcPos.x() - halfW, srcPos.y() - halfH, areaSize.width() + 2 * halfW, areaSize.height() + 2 * halfH);
    const QRect dstRect(dstPos, areaSize);
    const int srcW = srcRect.width();
    const int srcH = srcRect.height();
    const int dstW = dstRect.width();
    const int dstH = dstRect.height();
    const int bpp = kisGpuBytesPerPixel(fmt);

    const size_t srcRawBytes = size_t(srcW) * size_t(srcH) * size_t(bpp);
    const size_t dstRawBytes = size_t(dstW) * size_t(dstH) * size_t(bpp);
    const size_t srcF4Bytes = size_t(srcW) * size_t(srcH) * sizeof(float4);
    const size_t dstF4Bytes = size_t(dstW) * size_t(dstH) * sizeof(float4);

    const bool prof = KisGpuProfiler::enabled();
    QElapsedTimer tOp;
    if (prof) tOp.start();

    QMutexLocker opsLock(&s_opsMutex);
    drainPendingFloodEvictsLocked();
    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    cudaStream_t st = GpuScratchPool::instance()->stream();
    GpuScratchPool *pool = GpuScratchPool::instance();

    uint8_t *staging = GpuScratchPool::instance()->ensureHost(std::max(srcRawBytes, dstRawBytes));
    if (!staging) return false;
    parallelReadBytes(src, staging, srcRect, bpp);

    const uint8_t chMask = (cudaFmt == KisCuda::FmtAlpha8Op) ? KisCuda::CHANNEL_MASK_ALL : channelMaskFor(channelFlags, cudaFmt);
    const bool needOrigDst = (chMask != KisCuda::CHANNEL_MASK_ALL);

    uint8_t *d_raw = reinterpret_cast<uint8_t *>(GpuScratchPool::instance()->ensureRaw(std::max(srcRawBytes, dstRawBytes)));
    float4 *d_srcF4 = reinterpret_cast<float4 *>(GpuScratchPool::ensure(pool->bufA, pool->capA, srcF4Bytes));
    float4 *d_dstF4 = reinterpret_cast<float4 *>(GpuScratchPool::ensure(pool->bufB, pool->capB, dstF4Bytes));
    float *d_k = GpuScratchPool::ensure(pool->wH, pool->capWH, hKernel.size() * sizeof(float));
    uint8_t *d_origDst = needOrigDst
        ? reinterpret_cast<uint8_t *>(GpuScratchPool::ensure(pool->bufOrig, pool->capOrig, dstRawBytes))
        : nullptr;
    if (!d_raw || !d_srcF4 || !d_dstF4 || !d_k || (needOrigDst && !d_origDst)) return false;

    cudaMemcpyAsync(d_raw, staging, srcRawBytes, cudaMemcpyHostToDevice, st);
    cudaMemcpyAsync(d_k, hKernel.data(), hKernel.size() * sizeof(float), cudaMemcpyHostToDevice, st);
    KisCuda::launchUnpackToPremulFloat4(d_raw, d_srcF4, srcW * srcH, cudaFmt, st);

    if (needOrigDst) {
        cudaStreamSynchronize(st);
        parallelReadBytes(dst, staging, dstRect, bpp);
        cudaMemcpyAsync(d_origDst, staging, dstRawBytes, cudaMemcpyHostToDevice, st);
    }

    KisCuda::launchConvolution2D(d_srcF4, d_dstF4, srcW, srcH, dstW, dstH, kW, kH, d_k, invFactor, offset, st);
    KisCuda::launchPackFromPremulFloat4(d_dstF4, d_origDst, d_raw, dstW * dstH, cudaFmt, chMask, st);
    cudaMemcpyAsync(staging, d_raw, dstRawBytes, cudaMemcpyDeviceToHost, st);
    cudaStreamSynchronize(st);

    parallelWriteBytes(dst, staging, dstRect, bpp);

    if (prof) {
        KisGpuProfiler::log("CONV2D_GPU k=%dx%d rect=%dx%d ms=%.2fms",
                            kW, kH, dstW, dstH, tOp.nsecsElapsed() * 1e-6);
    }
    return true;
}

bool KisGpuImageOps::isGpuAcceleratedFilter(const QString &filterId)
{
    if (!KisCudaContext::instance()->isAvailable()) return false;
    return filterId == QLatin1String("levels") ||
           filterId == QLatin1String("perchannel") ||
           filterId == QLatin1String("hsvadjustment") ||
           filterId == QLatin1String("colorbalance") ||
           filterId == QLatin1String("invert") ||
           filterId == QLatin1String("desaturate") ||
           filterId == QLatin1String("threshold") ||
           filterId == QLatin1String("posterize") ||
           filterId == QLatin1String("asc-cdl") ||
           filterId == QLatin1String("normalize") ||
           filterId == QLatin1String("colortoalpha") ||
           filterId == QLatin1String("gaussian blur") ||
           filterId == QLatin1String("motion blur") ||
           filterId == QLatin1String("blur") ||
           filterId == QLatin1String("sharpen") ||
           filterId == QLatin1String("mean removal") ||
           filterId == QLatin1String("emboss") ||
           filterId == QLatin1String("emboss all directions") ||
           filterId == QLatin1String("emboss horizontal and vertical") ||
           filterId == QLatin1String("emboss horizontal only") ||
           filterId == QLatin1String("emboss vertical only") ||
           filterId == QLatin1String("emboss laplascian") ||
           filterId == QLatin1String("edge detection") ||
           filterId == QLatin1String("pixelize") ||
           filterId == QLatin1String("unsharp") ||
           filterId == QLatin1String("gaussianhighpass") ||
           filterId == QLatin1String("lens blur") ||
           filterId == QLatin1String("gradientmap") ||
           filterId == QLatin1String("dodge") ||
           filterId == QLatin1String("burn") ||
           filterId == QLatin1String("noise") ||
           filterId == QLatin1String("wave") ||
           filterId == QLatin1String("oilpaint");
}

bool KisGpuImageOps::applyPixelize(KisPaintDeviceSP device,
                                   const QRect &applyRect,
                                   int cellW,
                                   int cellH)
{
    if (!device || applyRect.isEmpty() || cellW <= 0 || cellH <= 0 || !KisCudaContext::instance()->isAvailable()) return false;
    if (int64_t(applyRect.width()) * int64_t(applyRect.height()) < 4096) return false;
    if (cellW > 256 || cellH > 256) return false;

    const KisGpuPixelFormat fmt = kisGpuFormatFromColorSpace(device->colorSpace());
    const int cudaFmt = toCudaFmt(fmt);
    if (cudaFmt < 0 || cudaFmt == KisCuda::FmtAlpha8Op) return false;

    const QRect devBounds = device->defaultBounds()->bounds();
    auto floorDiv = [](int a, int b) { return a >= 0 ? (a / b) : ((a - b + 1) / b); };
    const int c0 = floorDiv(applyRect.left(), cellW) * cellW;
    const int r0 = floorDiv(applyRect.top(), cellH) * cellH;
    const int c1 = (floorDiv(applyRect.right(), cellW) + 1) * cellW;
    const int r1 = (floorDiv(applyRect.bottom(), cellH) + 1) * cellH;
    const QRect srcRect = QRect(c0, r0, c1 - c0, r1 - r0) & devBounds;
    if (srcRect.isEmpty()) return false;

    const int bpp = kisGpuBytesPerPixel(fmt);
    const size_t srcBytes = size_t(srcRect.width()) * size_t(srcRect.height()) * size_t(bpp);
    const size_t dstBytes = size_t(applyRect.width()) * size_t(applyRect.height()) * size_t(bpp);

    const bool prof = KisGpuProfiler::enabled();
    QElapsedTimer tOp;
    if (prof) tOp.start();

    QMutexLocker opsLock(&s_opsMutex);
    drainPendingFloodEvictsLocked();
    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    cudaStream_t st = GpuScratchPool::instance()->stream();
    GpuScratchPool *pool = GpuScratchPool::instance();

    uint8_t *staging = GpuScratchPool::instance()->ensureHost(std::max(srcBytes, dstBytes));
    uint8_t *d_src = reinterpret_cast<uint8_t *>(GpuScratchPool::instance()->ensureRaw(srcBytes));
    uint8_t *d_dst = reinterpret_cast<uint8_t *>(GpuScratchPool::ensure(pool->bufA, pool->capA, dstBytes));
    if (!staging || !d_src || !d_dst) return false;

    parallelReadBytes(device, staging, srcRect, bpp);
    cudaMemcpyAsync(d_src, staging, srcBytes, cudaMemcpyHostToDevice, st);
    KisCuda::launchPixelize(d_src, d_dst,
                            srcRect.x(), srcRect.y(), srcRect.width(), srcRect.height(),
                            applyRect.x(), applyRect.y(), applyRect.width(), applyRect.height(),
                            cellW, cellH, cudaFmt, st);
    cudaMemcpyAsync(staging, d_dst, dstBytes, cudaMemcpyDeviceToHost, st);
    cudaStreamSynchronize(st);
    parallelWriteBytes(device, staging, applyRect, bpp);

    if (prof) {
        KisGpuProfiler::log("PIXELIZE_GPU cell=%dx%d rect=%dx%d ms=%.2fms",
                            cellW, cellH, applyRect.width(), applyRect.height(), tOp.nsecsElapsed() * 1e-6);
    }
    return true;
}

bool KisGpuImageOps::applyGradientMap(KisPaintDeviceSP device,
                                      const QRect &applyRect,
                                      const float *rgbaLut256x4,
                                      bool nearest)
{
    if (!device || applyRect.isEmpty() || !rgbaLut256x4 || !KisCudaContext::instance()->isAvailable()) return false;
    const int64_t nPixels = int64_t(applyRect.width()) * int64_t(applyRect.height());
    if (nPixels < 4096 || nPixels > 256LL * 1024LL * 1024LL) return false;

    const KisGpuPixelFormat fmt = kisGpuFormatFromColorSpace(device->colorSpace());
    const int cudaFmt = toCudaFmt(fmt);
    if (cudaFmt < 0 || cudaFmt == KisCuda::FmtAlpha8Op) return false;

    const auto luma = device->colorSpace()->lumaCoefficients();
    const bool prof = KisGpuProfiler::enabled();
    QElapsedTimer tOp;
    if (prof) tOp.start();

    QMutexLocker opsLock(&s_opsMutex);
    drainPendingFloodEvictsLocked();
    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    cudaStream_t st = GpuScratchPool::instance()->stream();
    GpuScratchPool *pool = GpuScratchPool::instance();

    const int bpp = kisGpuBytesPerPixel(fmt);
    const size_t rawBytes = size_t(nPixels) * size_t(bpp);
    const size_t lutBytes = 256 * sizeof(float4);
    uint8_t *staging = GpuScratchPool::instance()->ensureHost(rawBytes);
    uint8_t *d_px = reinterpret_cast<uint8_t *>(GpuScratchPool::instance()->ensureRaw(rawBytes));
    float4 *d_lut = reinterpret_cast<float4 *>(GpuScratchPool::ensure(pool->wH, pool->capWH, lutBytes));
    if (!staging || !d_px || !d_lut) return false;

    parallelReadBytes(device, staging, applyRect, bpp);
    cudaMemcpyAsync(d_px, staging, rawBytes, cudaMemcpyHostToDevice, st);
    cudaMemcpyAsync(d_lut, rgbaLut256x4, lutBytes, cudaMemcpyHostToDevice, st);
    KisCuda::launchGradientMap(d_px, int(nPixels), cudaFmt, d_lut,
                               float(luma[0]), float(luma[1]), float(luma[2]),
                               nearest ? 1 : 0, st);
    cudaMemcpyAsync(staging, d_px, rawBytes, cudaMemcpyDeviceToHost, st);
    cudaStreamSynchronize(st);
    parallelWriteBytes(device, staging, applyRect, bpp);

    if (prof) {
        KisGpuProfiler::log("GRADIENT_MAP_GPU rect=%dx%d ms=%.2fms",
                            applyRect.width(), applyRect.height(), tOp.nsecsElapsed() * 1e-6);
    }
    return true;
}

bool KisGpuImageOps::applyGradientFill(KisPaintDeviceSP device,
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
    if (!device || applyRect.isEmpty() || !rgbaLut1024x4 || !KisCudaContext::instance()->isAvailable()) return false;
    if (shape < 0 || shape > 5) return false;
    const int64_t nPixels = int64_t(applyRect.width()) * int64_t(applyRect.height());
    if (nPixels < 4096 || nPixels > 256LL * 1024LL * 1024LL) return false;

    const KisGpuPixelFormat fmt = kisGpuFormatFromColorSpace(device->colorSpace());
    const int cudaFmt = toCudaFmt(fmt);
    if (cudaFmt < 0 || cudaFmt == KisCuda::FmtAlpha8Op) return false;

    const bool prof = KisGpuProfiler::enabled();
    QElapsedTimer tOp;
    if (prof) tOp.start();

    QMutexLocker opsLock(&s_opsMutex);
    drainPendingFloodEvictsLocked();
    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    cudaStream_t st = GpuScratchPool::instance()->stream();
    GpuScratchPool *pool = GpuScratchPool::instance();

    const int bpp = kisGpuBytesPerPixel(fmt);
    const size_t rawBytes = size_t(nPixels) * size_t(bpp);
    const size_t lutBytes = 1024 * sizeof(float4);
    uint8_t *staging = GpuScratchPool::instance()->ensureHost(rawBytes);
    uint8_t *d_dst = reinterpret_cast<uint8_t *>(GpuScratchPool::instance()->ensureRaw(rawBytes));
    float4 *d_lut = reinterpret_cast<float4 *>(GpuScratchPool::ensure(pool->wH, pool->capWH, lutBytes));
    if (!staging || !d_dst || !d_lut) return false;

    if (!copyMode) {
        parallelReadBytes(device, staging, applyRect, bpp);
        cudaMemcpyAsync(d_dst, staging, rawBytes, cudaMemcpyHostToDevice, st);
    }
    cudaMemcpyAsync(d_lut, rgbaLut1024x4, lutBytes, cudaMemcpyHostToDevice, st);

    KisCuda::GpuGradientFillParams p{};
    p.colorFmt = cudaFmt;
    p.originX = applyRect.x();
    p.originY = applyRect.y();
    p.width = applyRect.width();
    p.height = applyRect.height();
    p.shape = shape;
    p.repeat = repeat;
    p.reverse = reverse ? 1 : 0;
    p.copyMode = copyMode ? 1 : 0;
    p.opacity = opacity;
    p.startX = float(start.x());
    p.startY = float(start.y());
    p.endX = float(end.x());
    p.endY = float(end.y());

    KisCuda::launchGradientFill(d_dst, d_lut, p, st);
    cudaMemcpyAsync(staging, d_dst, rawBytes, cudaMemcpyDeviceToHost, st);
    cudaStreamSynchronize(st);
    parallelWriteBytes(device, staging, applyRect, bpp);

    if (prof) {
        KisGpuProfiler::log("GRADIENT_FILL_GPU shape=%d rect=%dx%d ms=%.2fms",
                            shape, applyRect.width(), applyRect.height(), tOp.nsecsElapsed() * 1e-6);
    }
    return true;
}

bool KisGpuImageOps::applyRandomNoise(KisPaintDeviceSP device,
                                      const QRect &applyRect,
                                      int level,
                                      int opacity,
                                      bool grayscale,
                                      uint64_t seedThreshold,
                                      uint64_t seedRed,
                                      uint64_t seedGreen,
                                      uint64_t seedBlue)
{
    if (!device || applyRect.isEmpty() || !KisCudaContext::instance()->isAvailable()) return false;
    const int64_t nPixels = int64_t(applyRect.width()) * int64_t(applyRect.height());
    if (nPixels < 4096 || nPixels > 256LL * 1024LL * 1024LL) return false;
    if (level < 0 || level > 100 || opacity < 0 || opacity > 100) return false;

    const KisGpuPixelFormat fmt = kisGpuFormatFromColorSpace(device->colorSpace());
    const int cudaFmt = toCudaFmt(fmt);
    if (cudaFmt < 0 || cudaFmt == KisCuda::FmtAlpha8Op) return false;

    if (level == 0 || opacity == 0) return true;

    const bool prof = KisGpuProfiler::enabled();
    QElapsedTimer tOp;
    if (prof) tOp.start();

    QMutexLocker opsLock(&s_opsMutex);
    drainPendingFloodEvictsLocked();
    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    cudaStream_t st = GpuScratchPool::instance()->stream();

    const int bpp = kisGpuBytesPerPixel(fmt);
    const size_t rawBytes = size_t(nPixels) * size_t(bpp);
    uint8_t *staging = GpuScratchPool::instance()->ensureHost(rawBytes);
    uint8_t *d_px = reinterpret_cast<uint8_t *>(GpuScratchPool::instance()->ensureRaw(rawBytes));
    if (!staging || !d_px) return false;

    if (level < 100 || opacity < 100) {
        parallelReadBytes(device, staging, applyRect, bpp);
        cudaMemcpyAsync(d_px, staging, rawBytes, cudaMemcpyHostToDevice, st);
    }

    KisCuda::GpuRandomNoiseParams p{};
    p.colorFmt = cudaFmt;
    p.originX = applyRect.x();
    p.originY = applyRect.y();
    p.width = applyRect.width();
    p.height = applyRect.height();
    p.grayscale = grayscale ? 1 : 0;
    p.threshold = float(100 - level) * 0.01f;
    p.opacity = float((255 * opacity) / 100) / 255.0f;
    p.seedThreshold = seedThreshold;
    p.seedRed = seedRed;
    p.seedGreen = seedGreen;
    p.seedBlue = seedBlue;

    KisCuda::launchRandomNoise(d_px, p, st);
    cudaMemcpyAsync(staging, d_px, rawBytes, cudaMemcpyDeviceToHost, st);
    cudaStreamSynchronize(st);
    parallelWriteBytes(device, staging, applyRect, bpp);

    if (prof) {
        KisGpuProfiler::log("RANDOM_NOISE_GPU rect=%dx%d ms=%.2fms",
                            applyRect.width(), applyRect.height(), tOp.nsecsElapsed() * 1e-6);
    }
    return true;
}

bool KisGpuImageOps::applyWave(KisPaintDeviceSP device,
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
    if (!device || applyRect.isEmpty() || !KisCudaContext::instance()->isAvailable()) return false;
    const int64_t dstPixels = int64_t(applyRect.width()) * int64_t(applyRect.height());
    if (dstPixels < 4096 || dstPixels > 256LL * 1024LL * 1024LL) return false;

    const int padX = std::abs(hAmplitude) + 2;
    const int padY = std::abs(vAmplitude) + 2;
    if (padX > 2048 || padY > 2048) return false;

    const KisGpuPixelFormat fmt = kisGpuFormatFromColorSpace(device->colorSpace());
    const int cudaFmt = toCudaFmt(fmt);
    if (cudaFmt < 0 || cudaFmt == KisCuda::FmtAlpha8Op) return false;

    const QRect srcRect = applyRect.adjusted(-padX, -padY, padX, padY);
    const int64_t srcPixels = int64_t(srcRect.width()) * int64_t(srcRect.height());
    if (srcPixels > 256LL * 1024LL * 1024LL) return false;

    const bool prof = KisGpuProfiler::enabled();
    QElapsedTimer tOp;
    if (prof) tOp.start();

    QMutexLocker opsLock(&s_opsMutex);
    drainPendingFloodEvictsLocked();
    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    cudaStream_t st = GpuScratchPool::instance()->stream();
    GpuScratchPool *pool = GpuScratchPool::instance();

    const int bpp = kisGpuBytesPerPixel(fmt);
    const size_t srcBytes = size_t(srcPixels) * size_t(bpp);
    const size_t dstBytes = size_t(dstPixels) * size_t(bpp);
    const size_t srcPremulBytes = size_t(srcPixels) * sizeof(float4);

    uint8_t *staging = GpuScratchPool::instance()->ensureHost(srcBytes);
    uint8_t *d_raw = reinterpret_cast<uint8_t *>(GpuScratchPool::instance()->ensureRaw(srcBytes));
    float4 *d_srcPremul = reinterpret_cast<float4 *>(GpuScratchPool::ensure(pool->bufA, pool->capA, srcPremulBytes));
    if (!staging || !d_raw || !d_srcPremul) return false;

    parallelReadBytes(device, staging, srcRect, bpp);
    cudaMemcpyAsync(d_raw, staging, srcBytes, cudaMemcpyHostToDevice, st);
    KisCuda::launchUnpackToPremulFloat4(d_raw, d_srcPremul, int(srcPixels), cudaFmt, st);

    KisCuda::GpuWaveParams p{};
    p.colorFmt = cudaFmt;
    p.srcOriginX = srcRect.x();
    p.srcOriginY = srcRect.y();
    p.srcW = srcRect.width();
    p.srcH = srcRect.height();
    p.dstOriginX = applyRect.x();
    p.dstOriginY = applyRect.y();
    p.dstW = applyRect.width();
    p.dstH = applyRect.height();
    p.hWavelength = hWavelength;
    p.hShift = hShift;
    p.hAmplitude = hAmplitude;
    p.hShape = hShape;
    p.vWavelength = vWavelength;
    p.vShift = vShift;
    p.vAmplitude = vAmplitude;
    p.vShape = vShape;

    KisCuda::launchWaveFilter(d_srcPremul, d_raw, p, st);
    cudaMemcpyAsync(staging, d_raw, dstBytes, cudaMemcpyDeviceToHost, st);
    cudaStreamSynchronize(st);
    parallelWriteBytes(device, staging, applyRect, bpp);

    if (prof) {
        KisGpuProfiler::log("WAVE_GPU rect=%dx%d amp=%d,%d ms=%.2fms",
                            applyRect.width(), applyRect.height(), hAmplitude, vAmplitude,
                            tOp.nsecsElapsed() * 1e-6);
    }
    return true;
}

bool KisGpuImageOps::applyOilPaint(KisPaintDeviceSP device,
                                   const QRect &applyRect,
                                   int brushSize,
                                   int smoothness)
{
    if (!device || applyRect.isEmpty() || !KisCudaContext::instance()->isAvailable()) return false;
    if (brushSize < 1 || brushSize > 7 || smoothness < 1 || smoothness > 255) return false;
    const int64_t dstPixels = int64_t(applyRect.width()) * int64_t(applyRect.height());
    if (dstPixels < 4096 || dstPixels > 256LL * 1024LL * 1024LL) return false;

    const KisGpuPixelFormat fmt = kisGpuFormatFromColorSpace(device->colorSpace());
    const int cudaFmt = toCudaFmt(fmt);
    if (cudaFmt < 0 || cudaFmt == KisCuda::FmtAlpha8Op) return false;

    const QRect srcRect = applyRect.adjusted(-brushSize, -brushSize, brushSize, brushSize);
    const int64_t srcPixels = int64_t(srcRect.width()) * int64_t(srcRect.height());
    if (srcPixels > 256LL * 1024LL * 1024LL) return false;

    const auto luma = device->colorSpace()->lumaCoefficients();
    const bool prof = KisGpuProfiler::enabled();
    QElapsedTimer tOp;
    if (prof) tOp.start();

    QMutexLocker opsLock(&s_opsMutex);
    drainPendingFloodEvictsLocked();
    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    cudaStream_t st = GpuScratchPool::instance()->stream();
    GpuScratchPool *pool = GpuScratchPool::instance();

    const int bpp = kisGpuBytesPerPixel(fmt);
    const size_t srcBytes = size_t(srcPixels) * size_t(bpp);
    const size_t dstBytes = size_t(dstPixels) * size_t(bpp);

    uint8_t *staging = GpuScratchPool::instance()->ensureHost(srcBytes);
    uint8_t *d_src = reinterpret_cast<uint8_t *>(GpuScratchPool::instance()->ensureRaw(srcBytes));
    uint8_t *d_dst = reinterpret_cast<uint8_t *>(GpuScratchPool::ensure(pool->bufA, pool->capA, dstBytes));
    if (!staging || !d_src || !d_dst) return false;

    parallelReadBytes(device, staging, srcRect, bpp);
    cudaMemcpyAsync(d_src, staging, srcBytes, cudaMemcpyHostToDevice, st);

    KisCuda::GpuOilPaintParams p{};
    p.colorFmt = cudaFmt;
    p.srcW = srcRect.width();
    p.srcH = srcRect.height();
    p.dstW = applyRect.width();
    p.dstH = applyRect.height();
    p.radius = brushSize;
    p.smoothness = smoothness;
    p.lumaR = float(luma[0]);
    p.lumaG = float(luma[1]);
    p.lumaB = float(luma[2]);

    KisCuda::launchOilPaint(d_src, d_dst, p, st);
    cudaMemcpyAsync(staging, d_dst, dstBytes, cudaMemcpyDeviceToHost, st);
    cudaStreamSynchronize(st);
    parallelWriteBytes(device, staging, applyRect, bpp);

    if (prof) {
        KisGpuProfiler::log("OILPAINT_GPU r=%d smooth=%d rect=%dx%d ms=%.2fms",
                            brushSize, smoothness, applyRect.width(), applyRect.height(),
                            tOp.nsecsElapsed() * 1e-6);
    }
    return true;
}

bool KisGpuImageOps::computeHistogram(KisPaintDeviceSP device,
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
    if (!device || bounds.isEmpty() || !outBins || !outLeft || !outRight || !outTotalCount) return false;
    if (mode < 0 || mode > 2 || !KisCudaContext::instance()->isAvailable()) return false;
    const int64_t nPixels = int64_t(bounds.width()) * int64_t(bounds.height());
    if (nPixels < 4096 || nPixels > 256LL * 1024LL * 1024LL) return false;

    const KisGpuPixelFormat fmt = kisGpuFormatFromColorSpace(device->colorSpace());
    const int cudaFmt = toCudaFmt(fmt);
    if (cudaFmt < 0 || cudaFmt == KisCuda::FmtAlpha8Op) return false;

    const bool prof = KisGpuProfiler::enabled();
    QElapsedTimer tOp;
    if (prof) tOp.start();

    QMutexLocker opsLock(&s_opsMutex);
    drainPendingFloodEvictsLocked();
    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    cudaStream_t st = GpuScratchPool::instance()->stream();
    GpuScratchPool *pool = GpuScratchPool::instance();

    const int bpp = kisGpuBytesPerPixel(fmt);
    const size_t rawBytes = size_t(nPixels) * size_t(bpp);
    const size_t histBytes = 1033 * sizeof(uint32_t);

    uint8_t *staging = GpuScratchPool::instance()->ensureHost(rawBytes);
    uint8_t *d_px = reinterpret_cast<uint8_t *>(GpuScratchPool::instance()->ensureRaw(rawBytes));
    uint32_t *d_hist = reinterpret_cast<uint32_t *>(GpuScratchPool::ensure(pool->wH, pool->capWH, histBytes));
    if (!staging || !d_px || !d_hist) return false;

    parallelReadBytes(device, staging, bounds, bpp);
    cudaMemcpyAsync(d_px, staging, rawBytes, cudaMemcpyHostToDevice, st);

    KisCuda::GpuHistogramParams p{};
    p.colorFmt = cudaFmt;
    p.mode = mode;
    p.skipTransparent = skipTransparent ? 1 : 0;
    p.viewFrom = viewFrom;
    p.viewWidth = viewWidth;

    KisCuda::launchHistogram(d_px, int(nPixels), d_hist, p, st);

    uint32_t hostBuf[1033];
    cudaMemcpyAsync(hostBuf, d_hist, histBytes, cudaMemcpyDeviceToHost, st);
    cudaStreamSynchronize(st);

    const int numCh = (mode == 0) ? 4 : 3;
    const bool bgraOrder = (mode == 0) && (cudaFmt == KisCuda::FmtBGRA8 || cudaFmt == KisCuda::FmtBGRA16);
    static const int kBgraMap[4] = { 2, 1, 0, 3 };
    for (int c = 0; c < numCh; ++c) {
        const int srcCh = bgraOrder ? kBgraMap[c] : c;
        std::memcpy(outBins + c * 256, hostBuf + srcCh * 256, 256 * sizeof(uint32_t));
        outLeft[c] = hostBuf[1024 + srcCh];
        outRight[c] = hostBuf[1028 + srcCh];
    }
    *outTotalCount = int32_t(hostBuf[1032]);

    if (prof) {
        KisGpuProfiler::log("HISTOGRAM_GPU mode=%d rect=%dx%d ms=%.2fms",
                            mode, bounds.width(), bounds.height(), tOp.nsecsElapsed() * 1e-6);
    }
    return true;
}

namespace
{
// The flood fill's source in stock's terms, kept on the GPU between clicks.
struct FloodSourceCache {
    KisPaintDeviceWSP device;
    const KisPaintDevice *devicePtr = nullptr;
    int seqNo = -1;
    int frameId = -1;
    QPoint offset;
    QRect rect;
    const KoColorSpace *cs = nullptr;
    int pixelSize = 0;
    size_t capPixels = 0;
    int capPixelSize = 0;
    size_t capLabPixels = 0;
    bool labValid = false;

    uint8_t *d_raw = nullptr;
    uint16_t *d_lab = nullptr;
    uint8_t *d_opacity = nullptr;

    // Reusable pageable raw buffer (avoids 229ms Linux IOMMU pinning of 325MB!).
    // Transfers stream through a small 2x8MB pinned ring buffer overlapping CPU work with DMA.
    std::vector<quint8> h_raw;
    std::vector<quint8> h_opacity;
    static constexpr size_t kRingChunkBytes = 8ull * 1024 * 1024;
    uint8_t *p_ring[2] = {nullptr, nullptr};
    cudaEvent_t ringDone[2] = {nullptr, nullptr};
    bool ringInited = false;

    bool matches(KisPaintDeviceSP dev, const QRect &rc) const
    {
        KisPaintDeviceSP cached = device.toStrongRef();
        return cached && cached.data() == dev.data() && seqNo == dev->sequenceNumber() &&
               frameId == deviceFrameId(dev.data()) && offset == QPoint(dev->x(), dev->y()) &&
               rect == rc && cs == dev->colorSpace();
    }

    bool ensureRing()
    {
        if (ringInited) return true;
        for (int i = 0; i < 2; ++i) {
            if (cudaMallocHost(&p_ring[i], kRingChunkBytes) != cudaSuccess ||
                cudaEventCreateWithFlags(&ringDone[i], cudaEventDisableTiming) != cudaSuccess) {
                cudaGetLastError();
                releaseRing();
                return false;
            }
        }
        ringInited = true;
        return true;
    }

    void releaseRing()
    {
        for (int i = 0; i < 2; ++i) {
            if (ringDone[i]) { cudaEventDestroy(ringDone[i]); ringDone[i] = nullptr; }
            if (p_ring[i]) { cudaFreeHost(p_ring[i]); p_ring[i] = nullptr; }
        }
        ringInited = false;
    }

    void streamUpload(const void *srcHost, void *dstDev, size_t totalBytes, cudaStream_t st)
    {
        const uint8_t *src = static_cast<const uint8_t *>(srcHost);
        uint8_t *dst = static_cast<uint8_t *>(dstDev);
        size_t off = 0;
        int slot = 0;
        bool pending[2] = {false, false};
        while (off < totalBytes) {
            const size_t chunk = std::min(kRingChunkBytes, totalBytes - off);
            if (pending[slot]) {
                cudaEventSynchronize(ringDone[slot]);
                pending[slot] = false;
            }
            std::memcpy(p_ring[slot], src + off, chunk);
            cudaMemcpyAsync(dst + off, p_ring[slot], chunk, cudaMemcpyHostToDevice, st);
            cudaEventRecord(ringDone[slot], st);
            pending[slot] = true;
            off += chunk;
            slot ^= 1;
        }
    }

    bool ensureBaseCapacity(size_t pixels, int ps)
    {
        seqNo = -1;
        labValid = false;
        if (!ensureRing()) return false;
        if (pixels <= capPixels && ps <= capPixelSize && d_raw && d_opacity) {
            h_raw.resize(pixels * size_t(ps));
            return true;
        }
        releaseDevice();
        auto tryAlloc = [&]() -> bool {
            if (cudaMalloc(&d_raw, pixels * size_t(ps)) != cudaSuccess ||
                cudaMalloc(&d_opacity, pixels) != cudaSuccess) {
                cudaGetLastError();
                releaseDevice();
                return false;
            }
            return true;
        };
        if (!tryAlloc()) {
            TransformSourceTexCache::instance()->clearAll();
            GpuScratchPool::instance()->releaseDeviceScratch();
            KisGpuSlabPool::instance()->trimUnusedSlabs();
            if (!tryAlloc()) return false;
        }
        capPixels = pixels;
        capPixelSize = ps;
        h_raw.resize(pixels * size_t(ps));
        return true;
    }

    bool ensureLabCapacity(size_t pixels)
    {
        if (pixels <= capLabPixels && d_lab) return true;
        if (d_lab) { cudaFree(d_lab); d_lab = nullptr; capLabPixels = 0; }
        auto tryAlloc = [&]() -> bool {
            if (cudaMalloc(&d_lab, pixels * 4 * sizeof(uint16_t)) != cudaSuccess) {
                cudaGetLastError();
                return false;
            }
            return true;
        };
        if (!tryAlloc()) {
            TransformSourceTexCache::instance()->clearAll();
            GpuScratchPool::instance()->releaseDeviceScratch();
            KisGpuSlabPool::instance()->trimUnusedSlabs();
            if (!tryAlloc()) return false;
        }
        capLabPixels = pixels;
        return true;
    }

    void remember(KisPaintDeviceSP dev, const QRect &rc, int ps)
    {
        dev->markGpuTracked();
        device = dev;
        devicePtr = dev.data();
        seqNo = dev->sequenceNumber();
        frameId = deviceFrameId(dev.data());
        offset = QPoint(dev->x(), dev->y());
        rect = rc;
        cs = dev->colorSpace();
        pixelSize = ps;
    }

    void releaseDevice()
    {
        cudaFree(d_raw);
        cudaFree(d_lab);
        cudaFree(d_opacity);
        d_raw = nullptr;
        d_lab = nullptr;
        d_opacity = nullptr;
        capPixels = 0;
        capPixelSize = 0;
        capLabPixels = 0;
        labValid = false;
    }

    void release()
    {
        releaseDevice();
        releaseRing();
        h_raw.clear();
        h_raw.shrink_to_fit();
        h_opacity.clear();
        h_opacity.shrink_to_fit();
        device = KisPaintDeviceWSP();
        devicePtr = nullptr;
        seqNo = -1;
        frameId = -1;
        offset = QPoint();
    }
};

FloodSourceCache &floodSourceCache()
{
    static FloodSourceCache cache;       // guarded by s_opsMutex
    return cache;
}

QMutex s_pendingFloodEvictMutex; // leaf lock only
QVector<const KisPaintDevice *> s_pendingFloodEvicts;
std::atomic<bool> s_hasPendingFloodEvicts{false};

void drainPendingFloodEvictsLocked()
{
    if (!s_hasPendingFloodEvicts.load(std::memory_order_acquire)) return;
    QVector<const KisPaintDevice *> pending;
    {
        QMutexLocker pl(&s_pendingFloodEvictMutex);
        pending.swap(s_pendingFloodEvicts);
        s_hasPendingFloodEvicts.store(false, std::memory_order_release);
    }
    FloodSourceCache &fc = floodSourceCache();
    for (const KisPaintDevice *dev : pending) {
        if (fc.devicePtr == dev) {
            fc.release();
            break;
        }
    }
}

void convertLabRange(const quint8 *raw, quint16 *labOut, int w, int y0, int y1, int ps, const KoColorSpace *srcCs)
{
    struct RowStrip { int y0; int y1; };
    const int chunkH = y1 - y0;
    const int stripH = std::max(8, (chunkH + 31) / 32);
    QVector<RowStrip> rowStrips;
    rowStrips.reserve((chunkH + stripH - 1) / stripH);
    for (int y = y0; y < y1; y += stripH) {
        rowStrips.append({y, std::min(y1, y + stripH)});
    }
    QtConcurrent::blockingMap(rowStrips, [&](const RowStrip &stRange) {
        if (ps == 4) {
            static constexpr uint32_t kCacheSize = 4096;
            static constexpr uint32_t kCacheMask = kCacheSize - 1;
            std::vector<uint32_t> cKey(kCacheSize, 0);
            std::vector<uint64_t> cVal(kCacheSize, 0);
            std::vector<uint8_t> cValid(kCacheSize, 0);
            std::vector<uint32_t> missPx;
            std::vector<int> missX;
            std::vector<uint64_t> missLab;
            missPx.reserve(256);
            missX.reserve(256);
            missLab.reserve(256);

            for (int y = stRange.y0; y < stRange.y1; ++y) {
                const uint32_t *r32 = reinterpret_cast<const uint32_t *>(raw + size_t(y) * size_t(w) * 4);
                uint64_t *lab64 = reinterpret_cast<uint64_t *>(labOut + size_t(y - y0) * size_t(w) * 4);

                missPx.clear();
                missX.clear();
                uint32_t prevPx = 0;
                uint64_t prevLab = 0;
                bool prevResolved = false;

                auto flushMisses = [&]() {
                    const size_t n = missPx.size();
                    if (n == 0) return;
                    missLab.resize(n);
                    srcCs->toLabA16(reinterpret_cast<const quint8 *>(missPx.data()),
                                    reinterpret_cast<quint8 *>(missLab.data()),
                                    quint32(n));
                    for (size_t i = 0; i < n; ++i) {
                        const uint32_t px = missPx[i];
                        const uint64_t lv = missLab[i];
                        const uint32_t slot = ((px * 2654435761u) >> 20) & kCacheMask;
                        cKey[slot] = px;
                        cVal[slot] = lv;
                        cValid[slot] = 1;
                        const int mx = missX[i];
                        int rx = mx;
                        while (rx < w && r32[rx] == px) {
                            lab64[rx] = lv;
                            ++rx;
                            if (i + 1 < n && rx == missX[i + 1]) break;
                        }
                    }
                    missPx.clear();
                    missX.clear();
                };

                for (int x = 0; x < w; ++x) {
                    const uint32_t px = r32[x];
                    if (x > 0 && px == prevPx) {
                        if (prevResolved) {
                            lab64[x] = prevLab;
                        }
                        continue;
                    }
                    prevPx = px;
                    const uint32_t slot = ((px * 2654435761u) >> 20) & kCacheMask;
                    if (cValid[slot] && cKey[slot] == px) {
                        prevLab = cVal[slot];
                        lab64[x] = prevLab;
                        prevResolved = true;
                    } else {
                        missPx.push_back(px);
                        missX.push_back(x);
                        prevResolved = false;
                        if (missPx.size() >= 1024) {
                            flushMisses();
                            const uint32_t s2 = ((px * 2654435761u) >> 20) & kCacheMask;
                            if (cValid[s2] && cKey[s2] == px) {
                                prevLab = cVal[s2];
                                prevResolved = true;
                            }
                        }
                    }
                }
                flushMisses();
            }
            return;
        }

        std::vector<int> heads;
        std::vector<quint8> headPx;
        std::vector<quint16> headLab;
        heads.reserve(256);
        for (int y = stRange.y0; y < stRange.y1; ++y) {
            const quint8 *r = raw + size_t(y) * size_t(w) * size_t(ps);
            quint16 *labRow = labOut + size_t(y - y0) * size_t(w) * 4;
            heads.clear();
            for (int x = 0; x < w; ++x) {
                if (x == 0 || std::memcmp(r + size_t(x) * size_t(ps), r + size_t(x - 1) * size_t(ps), size_t(ps)) != 0) {
                    heads.push_back(x);
                }
            }
            if (int(heads.size()) * 2 > w) {
                srcCs->toLabA16(r, reinterpret_cast<quint8 *>(labRow), quint32(w));
                continue;
            }
            headPx.resize(heads.size() * size_t(ps));
            headLab.resize(heads.size() * 4);
            for (size_t k = 0; k < heads.size(); ++k) {
                std::memcpy(headPx.data() + k * size_t(ps), r + size_t(heads[k]) * size_t(ps), size_t(ps));
            }
            srcCs->toLabA16(headPx.data(), reinterpret_cast<quint8 *>(headLab.data()), quint32(heads.size()));
            size_t k = 0;
            for (int x = 0; x < w; ++x) {
                if (k + 1 < heads.size() && heads[k + 1] == x) ++k;
                std::memcpy(labRow + size_t(x) * 4, headLab.data() + k * 4, 4 * sizeof(quint16));
            }
        }
    });
}

// Sparse parallel writeback: only touches 64x64 boundingRect-local tiles where activeTiles != 0.
void sparseParallelWriteBytes(KisPaintDeviceSP dev,
                              const uint8_t *src,
                              const QRect &fillExt,
                              const QRect &boundingRect,
                              const uint8_t *activeTiles,
                              int tileCols,
                              int bpp)
{
    const int ew = fillExt.width();
    const int eh = fillExt.height();
    if (ew <= 0 || eh <= 0) return;

    const size_t rowBytes = size_t(ew) * size_t(bpp);
    const int y0 = fillExt.y();
    const int yEnd = fillExt.y() + eh;
    const int devY = dev->y();
    const int targetStrip = std::max(64, ((eh + 15) / 16 + 63) & ~63);
    QVector<StripJob> strips;
    int curY = y0;
    while (curY < yEnd) {
        int nextY = curY + targetStrip;
        if (nextY < yEnd) {
            const int rem = (((nextY - devY) % 64) + 64) % 64;
            if (rem != 0) nextY += (64 - rem);
            if (nextY > yEnd) nextY = yEnd;
        } else {
            nextY = yEnd;
        }
        strips.push_back({curY, nextY - curY, size_t(curY - y0) * rowBytes});
        curY = nextY;
    }

    const int rx = fillExt.x();
    const int bx0 = boundingRect.x();
    const int by0 = boundingRect.y();
    KisPaintDevice *rawDev = dev.data();

    auto writeStrip = [rawDev, src, rx, ew, bx0, by0, devY, activeTiles, tileCols, bpp, rowBytes](const StripJob &s) {
        KisRandomAccessorSP acc = rawDev->createRandomAccessorNG();
        const uint8_t *stripSrc = src + s.byteOffset;
        int y = s.y;
        int rowsLeft = s.h;
        while (rowsLeft > 0) {
            const int tr = (y - by0) >> 6;
            const int rowsToTileRowEnd = 64 - ((y - by0) & 63);
            const int rowsToDevTileEnd = 64 - ((((y - devY) % 64) + 64) % 64);
            const int numRows = std::min({rowsLeft, rowsToDevTileEnd, rowsToTileRowEnd});
            int x = rx;
            int colsLeft = ew;
            while (colsLeft > 0) {
                const int tc = (x - bx0) >> 6;
                const int colsToTileColEnd = 64 - ((x - bx0) & 63);
                if (!activeTiles[tr * tileCols + tc]) {
                    const int skip = std::min(colsLeft, colsToTileColEnd);
                    x += skip;
                    colsLeft -= skip;
                    continue;
                }
                acc->moveTo(x, y);
                const int numCols = std::min({colsLeft, acc->numContiguousColumns(x), colsToTileColEnd});
                const int dstStride = acc->rowStride(x, y);
                uint8_t *dstPtr = acc->rawData();
                const uint8_t *srcPtr = stripSrc + size_t(y - s.y) * rowBytes + size_t(x - rx) * size_t(bpp);
                const size_t copyBytes = size_t(numCols) * size_t(bpp);
                for (int row = 0; row < numRows; ++row) {
                    std::memcpy(dstPtr + size_t(row) * size_t(dstStride),
                                srcPtr + size_t(row) * rowBytes,
                                copyBytes);
                }
                x += numCols;
                colsLeft -= numCols;
            }
            y += numRows;
            rowsLeft -= numRows;
        }
    };

    if (strips.size() <= 1) {
        for (const StripJob &s : strips) writeStrip(s);
    } else {
        QtConcurrent::blockingMap(strips, writeStrip);
    }
}

// Sparse parallel opaque hard-fill: writes fillPx directly wherever extMask != 0
// inside active 64x64 tiles only (ZERO dst readback, ZERO GPU dst alloc/DMA!).
void sparseParallelFillSolidMasked(KisPaintDeviceSP dev,
                                   const uint8_t *extMask,
                                   const QRect &fillExt,
                                   const QRect &boundingRect,
                                   const uint8_t *activeTiles,
                                   int tileCols,
                                   const uint8_t fillPx[16],
                                   int bpp)
{
    const int ew = fillExt.width();
    const int eh = fillExt.height();
    if (ew <= 0 || eh <= 0) return;

    const int y0 = fillExt.y();
    const int yEnd = fillExt.y() + eh;
    const int devY = dev->y();
    const int targetStrip = std::max(64, ((eh + 15) / 16 + 63) & ~63);
    QVector<StripJob> strips;
    int curY = y0;
    while (curY < yEnd) {
        int nextY = curY + targetStrip;
        if (nextY < yEnd) {
            const int rem = (((nextY - devY) % 64) + 64) % 64;
            if (rem != 0) nextY += (64 - rem);
            if (nextY > yEnd) nextY = yEnd;
        } else {
            nextY = yEnd;
        }
        strips.push_back({curY, nextY - curY, size_t(curY - y0) * size_t(ew)});
        curY = nextY;
    }

    const int rx = fillExt.x();
    const int bx0 = boundingRect.x();
    const int by0 = boundingRect.y();
    KisPaintDevice *rawDev = dev.data();
    uint32_t px32 = 0;
    uint64_t px64 = 0;
    if (bpp == 4) std::memcpy(&px32, fillPx, 4);
    if (bpp == 8) std::memcpy(&px64, fillPx, 8);

    auto fillStrip = [rawDev, extMask, rx, ew, bx0, by0, devY, activeTiles, tileCols, fillPx, bpp, px32, px64](const StripJob &s) {
        KisRandomAccessorSP acc = rawDev->createRandomAccessorNG();
        const uint8_t *stripMask = extMask + s.byteOffset;
        int y = s.y;
        int rowsLeft = s.h;
        while (rowsLeft > 0) {
            const int tr = (y - by0) >> 6;
            const int rowsToTileRowEnd = 64 - ((y - by0) & 63);
            const int rowsToDevTileEnd = 64 - ((((y - devY) % 64) + 64) % 64);
            const int numRows = std::min({rowsLeft, rowsToDevTileEnd, rowsToTileRowEnd});
            int x = rx;
            int colsLeft = ew;
            while (colsLeft > 0) {
                const int tc = (x - bx0) >> 6;
                const int colsToTileColEnd = 64 - ((x - bx0) & 63);
                if (!activeTiles[tr * tileCols + tc]) {
                    const int skip = std::min(colsLeft, colsToTileColEnd);
                    x += skip;
                    colsLeft -= skip;
                    continue;
                }
                acc->moveTo(x, y);
                const int numCols = std::min({colsLeft, acc->numContiguousColumns(x), colsToTileColEnd});
                const int dstStride = acc->rowStride(x, y);
                uint8_t *dstPtr = acc->rawData();
                const uint8_t *mBase = stripMask + size_t(y - s.y) * size_t(ew) + size_t(x - rx);
                for (int row = 0; row < numRows; ++row) {
                    const uint8_t *mRow = mBase + size_t(row) * size_t(ew);
                    uint8_t *dRow = dstPtr + size_t(row) * size_t(dstStride);
                    if (bpp == 4) {
                        uint32_t *d32 = reinterpret_cast<uint32_t *>(dRow);
                        for (int col = 0; col < numCols; ++col) {
                            if (mRow[col]) d32[col] = px32;
                        }
                    } else if (bpp == 8) {
                        uint64_t *d64 = reinterpret_cast<uint64_t *>(dRow);
                        for (int col = 0; col < numCols; ++col) {
                            if (mRow[col]) d64[col] = px64;
                        }
                    } else {
                        for (int col = 0; col < numCols; ++col) {
                            if (mRow[col]) std::memcpy(dRow + size_t(col) * size_t(bpp), fillPx, size_t(bpp));
                        }
                    }
                }
                x += numCols;
                colsLeft -= numCols;
            }
            y += numRows;
            rowsLeft -= numRows;
        }
    };

    if (strips.size() <= 1) {
        for (const StripJob &s : strips) fillStrip(s);
    } else {
        QtConcurrent::blockingMap(strips, fillStrip);
    }
}
}

bool KisGpuImageOps::isFloodSourceCached(KisPaintDeviceSP srcDevice, const QRect &boundingRect)
{
    if (!srcDevice || boundingRect.isEmpty() || !KisCudaContext::instance()->isAvailable()) return false;
    QMutexLocker opsLock(&s_opsMutex);
    drainPendingFloodEvictsLocked();
    return floodSourceCache().matches(srcDevice, boundingRect);
}

bool KisGpuImageOps::floodFill(KisPaintDeviceSP srcDevice,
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
                               int channelMask,
                               const quint8 *refPixel,
                               int growPx,
                               int featherPx)
{
    Q_UNUSED(refRgba4);
    if (!srcDevice || (!outSelection && !dstFillDevice) || boundingRect.isEmpty() || !refPixel) return false;
    if (!boundingRect.contains(startPoint) || !KisCudaContext::instance()->isAvailable()) return false;
    const int w = boundingRect.width();
    const int h = boundingRect.height();
    const int64_t nPixels = int64_t(w) * int64_t(h);
    if (nPixels < 4096 || nPixels > 256LL * 1024LL * 1024LL) return false;

    const KoColorSpace *srcCs = srcDevice->colorSpace();
    const int ps = int(srcCs->pixelSize());
    if (ps > 16) return false;

    int dstCudaFmt = -1;
    int dstBpp = 0;
    if (dstFillDevice) {
        const KisGpuPixelFormat dstFmt = kisGpuFormatFromColorSpace(dstFillDevice->colorSpace());
        dstCudaFmt = toCudaFmt(dstFmt);
        if (dstCudaFmt < 0 || dstCudaFmt == KisCuda::FmtAlpha8Op) return false;
        dstBpp = kisGpuBytesPerPixel(dstFmt);
    }

    const bool prof = KisGpuProfiler::enabled();
    QElapsedTimer tOp;
    if (prof) tOp.start();

    QMutexLocker opsLock(&s_opsMutex);
    drainPendingFloodEvictsLocked();
    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    cudaStream_t st = GpuScratchPool::instance()->stream();
    GpuScratchPool *pool = GpuScratchPool::instance();

    // Source in stock's terms (raw bytes, opacityU8, and LAZY LabA16 only when threshold > 1).
    // Uses a small 2x8MB pinned ring buffer instead of pinning 325MB (~229ms IOMMU stall).
    FloodSourceCache &cache = floodSourceCache();
    double convertMs = 0, propagateMs = 0;
    QElapsedTimer tStage;
    tStage.start();
    const bool needLab = (threshold != 1);
    const bool sourceHit = cache.matches(srcDevice, boundingRect);
    if (!sourceHit) {
        if (!cache.ensureBaseCapacity(size_t(nPixels), ps)) return false;
        const double tAlloc = tStage.nsecsElapsed() * 1e-6;
        parallelReadBytes(srcDevice, cache.h_raw.data(), boundingRect, ps);
        const double tRead = tStage.nsecsElapsed() * 1e-6;

        cache.streamUpload(cache.h_raw.data(), cache.d_raw, size_t(nPixels) * size_t(ps), st);

        const int srcCudaFmt = toCudaFmt(kisGpuFormatFromColorSpace(srcCs));
        if (srcCudaFmt == KisCuda::FmtBGRA8 && ps == 4) {
            KisCuda::launchExtractOpacityBGRA8(cache.d_raw, cache.d_opacity, int(nPixels), st);
        } else {
            cache.h_opacity.resize(size_t(nPixels));
            struct RowStrip { int y0; int y1; };
            const int stripH = std::max(16, (h + 31) / 32);
            QVector<RowStrip> strips;
            for (int y = 0; y < h; y += stripH) strips.append({y, std::min(h, y + stripH)});
            QtConcurrent::blockingMap(strips, [&](const RowStrip &sr) {
                for (int y = sr.y0; y < sr.y1; ++y) {
                    srcCs->copyOpacityU8(cache.h_raw.data() + size_t(y) * size_t(w) * size_t(ps),
                                         cache.h_opacity.data() + size_t(y) * size_t(w), w);
                }
            });
            cache.streamUpload(cache.h_opacity.data(), cache.d_opacity, size_t(nPixels), st);
        }
        cache.remember(srcDevice, boundingRect, ps);
        const double tBaseUpload = tStage.nsecsElapsed() * 1e-6;
        if (!needLab) {
            cudaStreamSynchronize(st);
            convertMs = tStage.nsecsElapsed() * 1e-6;
            if (prof) KisGpuProfiler::log("FLOOD_SOURCE(raw-only) alloc=%.1f read=%.1f upload=%.1f ms",
                                          tAlloc, tRead - tAlloc, convertMs - tRead);
        } else {
            if (prof) KisGpuProfiler::log("FLOOD_SOURCE(base) alloc=%.1f read=%.1f upload=%.1f ms",
                                          tAlloc, tRead - tAlloc, tBaseUpload - tRead);
        }
    }

    if (needLab && !cache.labValid) {
        if (!cache.ensureLabCapacity(size_t(nPixels))) return false;
        // Warm LCMS converter lazily on main thread before parallel workers
        {
            quint16 warm[4];
            srcCs->toLabA16(refPixel, reinterpret_cast<quint8 *>(warm), 1);
        }
        // Stream LabA16 conversion in chunks fitting the 8MB pinned ring buffer,
        // overlapping CPU LCMS conversion of chunk k+1 with async H2D DMA of chunk k!
        const size_t labRowBytes = size_t(w) * 4 * sizeof(quint16);
        const int rowsPerChunk = std::max(1, int(FloodSourceCache::kRingChunkBytes / std::max<size_t>(labRowBytes, 1)));
        int slot = 0;
        bool pending[2] = {false, false};
        for (int y0 = 0; y0 < h; y0 += rowsPerChunk) {
            const int y1 = std::min(h, y0 + rowsPerChunk);
            if (pending[slot]) {
                cudaEventSynchronize(cache.ringDone[slot]);
                pending[slot] = false;
            }
            quint16 *ringLab = reinterpret_cast<quint16 *>(cache.p_ring[slot]);
            convertLabRange(cache.h_raw.data(), ringLab, w, y0, y1, ps, srcCs);
            const size_t chunkBytes = size_t(y1 - y0) * labRowBytes;
            cudaMemcpyAsync(cache.d_lab + size_t(y0) * size_t(w) * 4, ringLab, chunkBytes, cudaMemcpyHostToDevice, st);
            cudaEventRecord(cache.ringDone[slot], st);
            pending[slot] = true;
            slot ^= 1;
        }
        cudaStreamSynchronize(st);
        cache.labValid = true;
        convertMs = tStage.nsecsElapsed() * 1e-6;
        if (prof) KisGpuProfiler::log("FLOOD_SOURCE(lab-stream) total=%.1f ms", convertMs);
    }
    tStage.restart();

    const int tileCols = (w + 63) / 64;
    const int tileRows = (h + 63) / 64;
    const size_t tileBitmapBytes = size_t(tileCols) * size_t(tileRows);
    const size_t maskBytes = size_t(nPixels);
    const size_t maskPoolBytes = (maskBytes * 3 + 63) & ~size_t(63);
    const size_t featherWeightBytes = (featherPx > 0) ? (size_t(featherPx * 2 + 1) * sizeof(float)) : 0;
    const size_t metaBytes = ((8 * sizeof(int) + 63) & ~size_t(63)) +
                             ((tileBitmapBytes + 63) & ~size_t(63)) +
                             featherWeightBytes;

    int *d_parent = reinterpret_cast<int *>(GpuScratchPool::ensure(pool->bufOrig, pool->capOrig, size_t(nPixels) * sizeof(int)));
    if (!d_parent) return false;
    uint8_t *d_masks = reinterpret_cast<uint8_t *>(GpuScratchPool::ensure(pool->bufA, pool->capA, maskPoolBytes));
    uint8_t *d_metaRaw = reinterpret_cast<uint8_t *>(GpuScratchPool::ensure(pool->wH, pool->capWH, metaBytes));
    if (!d_masks || !d_metaRaw) return false;

    uint8_t *d_match = d_masks;
    uint8_t *d_reach = d_masks + maskBytes;
    uint8_t *d_outMask = d_masks + maskBytes * 2;
    int *d_meta = reinterpret_cast<int *>(d_metaRaw);
    int *d_changed = d_meta;
    int *d_bbox = d_meta + 1;
    uint8_t *d_activeTiles = d_metaRaw + ((8 * sizeof(int) + 63) & ~size_t(63));
    float *d_featherWeights = reinterpret_cast<float *>(d_activeTiles + ((tileBitmapBytes + 63) & ~size_t(63)));

    KisCuda::GpuFloodFillLabParams p{};
    p.width = w;
    p.height = h;
    p.seedX = startPoint.x() - boundingRect.x();
    p.seedY = startPoint.y() - boundingRect.y();
    p.threshold = threshold;
    p.softness = softness;
    p.untilColor = untilColor ? 1 : 0;
    p.pixelSize = ps;
    std::memcpy(p.refRaw, refPixel, size_t(ps));
    if (needLab) {
        srcCs->toLabA16(refPixel, reinterpret_cast<quint8 *>(p.refLab), 1);
    }
    p.refOpacity = srcCs->opacityU8(refPixel);

    KisCuda::launchFloodFillMatchLab(cache.d_raw, cache.d_lab, cache.d_opacity, d_match, d_reach, p, st);

    int initBbox[4] = { w, h, -1, -1 };
    cudaMemcpyAsync(d_bbox, initBbox, 4 * sizeof(int), cudaMemcpyHostToDevice, st);
    KisCuda::launchFloodFillUnionFind(d_match, d_parent, d_outMask, w, h, p.seedY * w + p.seedX,
                                      d_changed, d_bbox, st, d_activeTiles);

    int hostBbox[4] = { w, h, -1, -1 };
    cudaMemcpyAsync(hostBbox, d_bbox, 4 * sizeof(int), cudaMemcpyDeviceToHost, st);
    cudaStreamSynchronize(st);
    propagateMs = tStage.nsecsElapsed() * 1e-6;

    QRect fillExt;
    int ex0 = hostBbox[0], ey0 = hostBbox[1], ex1 = hostBbox[2], ey1 = hostBbox[3];
    if (ex1 >= ex0 && ey1 >= ey0) {
        fillExt = QRect(boundingRect.x() + ex0,
                        boundingRect.y() + ey0,
                        ex1 - ex0 + 1,
                        ey1 - ey0 + 1);
    }
    if (fillExt.isEmpty()) {
        if (outFillExtent) *outFillExtent = fillExt;
        return true;
    }

    // Optional GPU Grow/Shrink and Feather directly on d_finalMask in VRAM
    uint8_t *d_finalMask = d_outMask;
    if (growPx != 0) {
        if (growPx > 0) {
            ex0 = std::max(0, ex0 - growPx);
            ey0 = std::max(0, ey0 - growPx);
            ex1 = std::min(w - 1, ex1 + growPx);
            ey1 = std::min(h - 1, ey1 + growPx);
        }
        cudaMemsetAsync(d_reach, 0, maskBytes, st);
        KisCuda::launchMaskMorphologyDisk(d_finalMask, d_reach, w, h,
                                          ex0, ey0, ex1 - ex0 + 1, ey1 - ey0 + 1,
                                          growPx, d_activeTiles, st);
        std::swap(d_finalMask, d_reach);
    }
    if (featherPx > 0) {
        ex0 = std::max(0, ex0 - featherPx);
        ey0 = std::max(0, ey0 - featherPx);
        ex1 = std::min(w - 1, ex1 + featherPx);
        ey1 = std::min(h - 1, ey1 + featherPx);
        const int kSize = featherPx * 2 + 1;
        std::vector<float> hWeights(static_cast<size_t>(kSize));
        double sum = 0.0;
        const double invR2 = 1.0 / (2.0 * double(featherPx) * double(featherPx));
        for (int i = 0; i < kSize; ++i) {
            const double d = double(i - featherPx);
            const double wv = std::exp(-(d * d) * invR2);
            hWeights[size_t(i)] = float(wv);
            sum += wv;
        }
        for (int i = 0; i < kSize; ++i) {
            hWeights[size_t(i)] = float(double(hWeights[size_t(i)]) / sum);
        }
        cudaMemcpyAsync(d_featherWeights, hWeights.data(), size_t(kSize) * sizeof(float), cudaMemcpyHostToDevice, st);
        // Use d_match (no longer needed) as tmp and the other mask buffer as dst
        uint8_t *d_featherOut = (d_finalMask == d_outMask) ? d_reach : d_outMask;
        cudaMemsetAsync(d_match, 0, maskBytes, st);
        cudaMemsetAsync(d_featherOut, 0, maskBytes, st);
        KisCuda::launchMaskFeatherSeparable(d_finalMask, d_match, d_featherOut, w, h,
                                            ex0, ey0, ex1 - ex0 + 1, ey1 - ey0 + 1,
                                            d_featherWeights, featherPx, d_activeTiles, st);
        d_finalMask = d_featherOut;
    }

    fillExt = QRect(boundingRect.x() + ex0,
                    boundingRect.y() + ey0,
                    ex1 - ex0 + 1,
                    ey1 - ey0 + 1);
    if (outFillExtent) {
        *outFillExtent = fillExt;
    }

    std::vector<uint8_t> h_activeTiles(tileBitmapBytes, 1);
    cudaMemcpyAsync(h_activeTiles.data(), d_activeTiles, tileBitmapBytes, cudaMemcpyDeviceToHost, st);
    cudaStreamSynchronize(st);

    const int ex = ex0;
    const int ey = ey0;
    const int ew = ex1 - ex0 + 1;
    const int eh = ey1 - ey0 + 1;
    const size_t extPixels = size_t(ew) * size_t(eh);

    bool extMaskDownloaded = false;
    std::vector<quint8> extMaskVec;

    auto ensureExtMask = [&]() {
        if (extMaskDownloaded) return;
        extMaskVec.resize(extPixels);
        cudaMemcpy2DAsync(extMaskVec.data(), size_t(ew),
                          d_finalMask + size_t(ey) * size_t(w) + size_t(ex), size_t(w),
                          size_t(ew), size_t(eh), cudaMemcpyDeviceToHost, st);
        cudaStreamSynchronize(st);
        extMaskDownloaded = true;
    };

    if (dstFillDevice && fillRgba4) {
        const bool opaqueHardFill =
            (softness == 0 && featherPx == 0 &&
             opacity >= 0.9999f && fillRgba4[3] >= 0.9999f &&
             channelMask == 0x0F &&
             (dstCudaFmt == KisCuda::FmtBGRA8 ||
              dstCudaFmt == KisCuda::FmtBGRA16 ||
              dstCudaFmt == KisCuda::FmtRGBA32F));

        if (opaqueHardFill) {
            // Fast path: destination is overwritten wherever mask == 255.
            // Zero dst CPU readback, zero GPU dst alloc/upload/download, sparse tile writes only!
            ensureExtMask();
            uint8_t fillPx[16] = {};
            auto clamp01 = [](float v) { return std::min(1.0f, std::max(0.0f, v)); };
            if (dstCudaFmt == KisCuda::FmtBGRA8) {
                fillPx[0] = uint8_t(clamp01(fillRgba4[2]) * 255.0f + 0.5f);
                fillPx[1] = uint8_t(clamp01(fillRgba4[1]) * 255.0f + 0.5f);
                fillPx[2] = uint8_t(clamp01(fillRgba4[0]) * 255.0f + 0.5f);
                fillPx[3] = 255;
            } else if (dstCudaFmt == KisCuda::FmtBGRA16) {
                uint16_t p16[4] = {
                    uint16_t(clamp01(fillRgba4[2]) * 65535.0f + 0.5f),
                    uint16_t(clamp01(fillRgba4[1]) * 65535.0f + 0.5f),
                    uint16_t(clamp01(fillRgba4[0]) * 65535.0f + 0.5f),
                    65535
                };
                std::memcpy(fillPx, p16, 8);
            } else {
                float pf[4] = { fillRgba4[0], fillRgba4[1], fillRgba4[2], 1.0f };
                std::memcpy(fillPx, pf, 16);
            }
            sparseParallelFillSolidMasked(dstFillDevice, extMaskVec.data(), fillExt, boundingRect,
                                          h_activeTiles.data(), tileCols, fillPx, dstBpp);
        } else {
            const size_t dstBytes = extPixels * size_t(dstBpp);
            uint8_t *d_dst = reinterpret_cast<uint8_t *>(GpuScratchPool::ensure(pool->bufB, pool->capB, dstBytes));
            uint8_t *dstHost = pool->ensureHost(dstBytes);
            if (!d_dst || !dstHost) return false;
            parallelReadBytes(dstFillDevice, dstHost, fillExt, dstBpp);
            cudaMemcpyAsync(d_dst, dstHost, dstBytes, cudaMemcpyHostToDevice, st);
            KisCuda::launchFloodFillCompositeColor2D(d_dst, d_finalMask, w, ex, ey, ew, eh, dstCudaFmt,
                                                     fillRgba4, opacity, copyMode ? 1 : 0, st, channelMask);
            cudaMemcpyAsync(dstHost, d_dst, dstBytes, cudaMemcpyDeviceToHost, st);
            cudaStreamSynchronize(st);
            sparseParallelWriteBytes(dstFillDevice, dstHost, fillExt, boundingRect,
                                     h_activeTiles.data(), tileCols, dstBpp);
        }
    }

    if (outSelection) {
        // Like the CPU scanline: only reached pixels are written, the rest of
        // the selection is left as it was — and untouched 64x64 tiles are skipped.
        ensureExtMask();
        const int y0 = fillExt.y();
        const int yEnd = fillExt.y() + eh;
        const int devY = outSelection->y();
        const int targetStrip = std::max(64, ((eh + 15) / 16 + 63) & ~63);
        QVector<StripJob> strips;
        int curY = y0;
        while (curY < yEnd) {
            int nextY = curY + targetStrip;
            if (nextY < yEnd) {
                const int rem = (((nextY - devY) % 64) + 64) % 64;
                if (rem != 0) nextY += (64 - rem);
                if (nextY > yEnd) nextY = yEnd;
            } else {
                nextY = yEnd;
            }
            strips.push_back({curY, nextY - curY, size_t(curY - y0) * size_t(ew)});
            curY = nextY;
        }
        const int rx = fillExt.x();
        const int bx0 = boundingRect.x();
        const int by0 = boundingRect.y();
        const uint8_t *extMaskPtr = extMaskVec.data();
        const uint8_t *actPtr = h_activeTiles.data();
        KisPaintDevice *rawSel = outSelection.data();
        auto writeSelStrip = [rawSel, extMaskPtr, rx, ew, bx0, by0, devY, actPtr, tileCols](const StripJob &s) {
            KisRandomAccessorSP acc = rawSel->createRandomAccessorNG();
            const uint8_t *stripMask = extMaskPtr + s.byteOffset;
            int y = s.y;
            int rowsLeft = s.h;
            while (rowsLeft > 0) {
                const int tr = (y - by0) >> 6;
                const int rowsToTileRowEnd = 64 - ((y - by0) & 63);
                const int rowsToDevTileEnd = 64 - ((((y - devY) % 64) + 64) % 64);
                const int numRows = std::min({rowsLeft, rowsToDevTileEnd, rowsToTileRowEnd});
                int x = rx;
                int colsLeft = ew;
                while (colsLeft > 0) {
                    const int tc = (x - bx0) >> 6;
                    const int colsToTileColEnd = 64 - ((x - bx0) & 63);
                    if (!actPtr[tr * tileCols + tc]) {
                        const int skip = std::min(colsLeft, colsToTileColEnd);
                        x += skip;
                        colsLeft -= skip;
                        continue;
                    }
                    acc->moveTo(x, y);
                    const int numCols = std::min({colsLeft, acc->numContiguousColumns(x), colsToTileColEnd});
                    const int dstStride = acc->rowStride(x, y);
                    uint8_t *dstPtr = acc->rawData();
                    const uint8_t *mBase = stripMask + size_t(y - s.y) * size_t(ew) + size_t(x - rx);
                    for (int row = 0; row < numRows; ++row) {
                        const uint8_t *mRow = mBase + size_t(row) * size_t(ew);
                        uint8_t *dRow = dstPtr + size_t(row) * size_t(dstStride);
                        for (int col = 0; col < numCols; ++col) {
                            if (mRow[col]) dRow[col] = mRow[col];
                        }
                    }
                    x += numCols;
                    colsLeft -= numCols;
                }
                y += numRows;
                rowsLeft -= numRows;
            }
        };
        if (strips.size() <= 1) {
            for (const StripJob &s : strips) writeSelStrip(s);
        } else {
            QtConcurrent::blockingMap(strips, writeSelStrip);
        }
    }

    if (prof) {
        KisGpuProfiler::log("FLOOD_FILL_GPU rect=%dx%d ext=%dx%d direct=%d grow=%d feather=%d source=%.1fms ccl=%.1fms ms=%.2fms",
                            w, h, fillExt.width(), fillExt.height(),
                            dstFillDevice ? 1 : 0, growPx, featherPx, convertMs, propagateMs, tOp.nsecsElapsed() * 1e-6);
    }
    return true;
}

bool KisGpuImageOps::applyDilateOrErodeU8(KisPaintDeviceSP device,
                                          const QRect &rect,
                                          qreal radius,
                                          bool erode)
{
    if (!device || rect.isEmpty() || !device->colorSpace() || device->colorSpace()->pixelSize() != 1) {
        return false;
    }
    if (!KisCudaContext::instance()->isAvailable()) return false;
    if (radius <= 0.0) return true;
    const int64_t pxCount = int64_t(rect.width()) * int64_t(rect.height());
    if (pxCount < 1024 && radius < 2.0) return false;

    const int w = rect.width();
    const int h = rect.height();
    const size_t bytes = size_t(w) * size_t(h);

    QMutexLocker locker(&s_opsMutex);
    GpuScratchPool *pool = GpuScratchPool::instance();
    cudaStream_t st = pool->stream();

    uint8_t *d_src = reinterpret_cast<uint8_t *>(pool->ensureRaw(bytes));
    uint8_t *d_dst = reinterpret_cast<uint8_t *>(GpuScratchPool::ensure(pool->bufB, pool->capB, bytes));
    uint8_t *staging = pool->ensureHost(bytes);
    if (!d_src || !d_dst || !staging) return false;

    parallelReadBytes(device, staging, rect, 1);

    cudaMemcpyAsync(d_src, staging, bytes, cudaMemcpyHostToDevice, st);
    KisCuda::launchDilateOrErodeDiscU8(d_src, d_dst, w, h, float(radius), erode ? 1 : 0, st);
    cudaMemcpyAsync(staging, d_dst, bytes, cudaMemcpyDeviceToHost, st);
    const cudaError_t err = cudaStreamSynchronize(st);
    if (err != cudaSuccess) return false;

    parallelWriteBytes(device, staging, rect, 1);
    return true;
}

void KisGpuImageOps::notifyDeviceDestroyed(const KisPaintDevice *device)
{
    if (!device) return;
    TransformSourceTexCache::instance()->evictDevice(device);
    // Called from ~KisPaintDevice() on arbitrary threads: never block on s_opsMutex
    // (which may already be held by this thread or a thread waiting on a worker).
    if (s_opsMutex.tryLock()) {
        drainPendingFloodEvictsLocked();
        FloodSourceCache &fc = floodSourceCache();
        if (fc.devicePtr == device) {
            fc.release();
        }
        s_opsMutex.unlock();
    } else {
        QMutexLocker pl(&s_pendingFloodEvictMutex);
        s_pendingFloodEvicts.append(device);
        s_hasPendingFloodEvicts.store(true, std::memory_order_release);
    }
}
