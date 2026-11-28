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
#include <QMutex>
#include <QMutexLocker>
#include <QtConcurrent>

#include <KoColorSpace.h>
#include <filter/kis_filter_configuration.h>
#include <kis_paint_device.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace
{

QMutex s_opsMutex;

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
    QtConcurrent::blockingMap(strips, [dev, dst, rx, w](const StripJob &s) {
        dev->readBytes(dst + s.byteOffset, rx, s.y, w, s.h);
    });
}

void parallelWriteBytes(KisPaintDeviceSP dev, const uint8_t *src, const QRect &rect, int bpp)
{
    const int w = rect.width();
    const int h = rect.height();
    if (w <= 0 || h <= 0) return;
    if (h < 256 || int64_t(w) * int64_t(h) < 262144) {
        dev->writeBytes(src, rect.x(), rect.y(), w, h);
        return;
    }
    // Align strips to 64px tile rows so concurrent threads touch strictly disjoint tiles
    const size_t rowBytes = size_t(w) * size_t(bpp);
    const int y0 = rect.y();
    const int yEnd = rect.y() + h;
    const int targetStrip = std::max(64, ((h + 15) / 16 + 63) & ~63);
    QVector<StripJob> strips;
    int curY = y0;
    while (curY < yEnd) {
        int nextY = curY + targetStrip;
        // Snap nextY up to a 64px tile boundary
        if (nextY < yEnd) {
            const int rem = ((nextY % 64) + 64) % 64;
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
    QtConcurrent::blockingMap(strips, [rawDev, src, rx, w](const StripJob &s) {
        rawDev->writeBytes(src + s.byteOffset, rx, s.y, w, s.h);
    });
}

struct GpuScratchPool {
    void *bufA = nullptr;
    size_t capA = 0;
    void *bufB = nullptr;
    size_t capB = 0;
    void *bufOrig = nullptr;
    size_t capOrig = 0;
    float *wH = nullptr;
    size_t capWH = 0;
    float *wV = nullptr;
    size_t capWV = 0;

    static GpuScratchPool *instance()
    {
        static GpuScratchPool s_pool;
        return &s_pool;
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
        }
        return ptr;
    }

    ~GpuScratchPool()
    {
        if (KisCudaContext::instance()->isAvailable()) {
            if (bufA) cudaFree(bufA);
            if (bufB) cudaFree(bufB);
            if (bufOrig) cudaFree(bufOrig);
            if (wH) cudaFree(wH);
            if (wV) cudaFree(wV);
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

struct CachedTransformTex {
    cudaArray_t array = nullptr;
    cudaTextureObject_t texObj = 0;
    QRect bounds;
    int seqNo = -1;
    const KoColorSpace *cs = nullptr;
};

class TransformSourceTexCache
{
public:
    static TransformSourceTexCache *instance()
    {
        static TransformSourceTexCache s_cache;
        return &s_cache;
    }

    cudaTextureObject_t getOrUpload(KisPaintDeviceSP srcDevice, const QRect &srcBounds, int cudaFmt)
    {
        QMutexLocker lock(&m_mutex);
        const quintptr key = reinterpret_cast<quintptr>(srcDevice.data());
        const int seq = srcDevice->sequenceNumber();
        auto it = m_entries.find(key);
        if (it != m_entries.end() && it->seqNo == seq && it->bounds == srcBounds && it->cs == srcDevice->colorSpace()) {
            return it->texObj;
        }
        if (it != m_entries.end()) {
            if (it->texObj) cudaDestroyTextureObject(it->texObj);
            if (it->array) cudaFreeArray(it->array);
            m_entries.erase(it);
        }
        if (m_entries.size() >= 8) {
            for (auto &e : m_entries) {
                if (e.texObj) cudaDestroyTextureObject(e.texObj);
                if (e.array) cudaFreeArray(e.array);
            }
            m_entries.clear();
        }

        const int w = srcBounds.width();
        const int h = srcBounds.height();
        const int bpp = int(srcDevice->colorSpace()->pixelSize());
        const size_t rawBytes = size_t(w) * size_t(h) * size_t(bpp);
        const size_t f4Bytes = size_t(w) * size_t(h) * sizeof(float4);

        KisCudaContext *ctx = KisCudaContext::instance();
        cudaSetDevice(ctx->primaryDevice());
        cudaStream_t st = ctx->computeStream();

        uint8_t *staging = ctx->acquireStagingBuffer(rawBytes);
        if (!staging) return 0;
        parallelReadBytes(srcDevice, staging, srcBounds, bpp);

        uint8_t *d_raw = reinterpret_cast<uint8_t *>(ctx->acquireDeviceScratch(rawBytes));
        float4 *d_f4 = reinterpret_cast<float4 *>(GpuScratchPool::ensure(
            GpuScratchPool::instance()->bufA, GpuScratchPool::instance()->capA, f4Bytes));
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

        CachedTransformTex e;
        e.array = arr;
        e.texObj = texObj;
        e.bounds = srcBounds;
        e.seqNo = seq;
        e.cs = srcDevice->colorSpace();
        m_entries.insert(key, e);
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
    QHash<quintptr, CachedTransformTex> m_entries;
};

} // namespace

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

    const QRect srcBounds = srcDevice->exactBounds();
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

    QMutexLocker opsLock(&s_opsMutex);

    cudaTextureObject_t srcTex = TransformSourceTexCache::instance()->getOrUpload(srcDevice, srcBounds, cudaFmt);
    if (!srcTex) return false;

    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    cudaStream_t st = ctx->computeStream();

    const int bpp = kisGpuBytesPerPixel(fmt);
    const size_t dstBytes = size_t(dstBounds.width()) * size_t(dstBounds.height()) * size_t(bpp);
    void *d_dst = ctx->acquireDeviceScratch(dstBytes);
    uint8_t *h_dst = ctx->acquireStagingBuffer(dstBytes);
    if (!d_dst || !h_dst) return false;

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

    KisCuda::launchProjectiveTransform(srcTex, reinterpret_cast<uint8_t *>(d_dst), p, st);
    cudaMemcpyAsync(h_dst, d_dst, dstBytes, cudaMemcpyDeviceToHost, st);
    cudaStreamSynchronize(st);

    dstDevice->clear();
    parallelWriteBytes(dstDevice, h_dst, dstBounds, bpp);

    if (prof) {
        KisGpuProfiler::log("TRANSFORM_GPU src=%dx%d dst=%dx%d ms=%.2fms",
                            srcBounds.width(), srcBounds.height(),
                            dstBounds.width(), dstBounds.height(),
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
    // Only offload when rect is large enough to beat CPU overhead (>= 128x128 or large radius)
    if (int64_t(rect.width()) * int64_t(rect.height()) < 16384 && xRadius < 5.0 && yRadius < 5.0) {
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
    cudaStream_t st = ctx->computeStream();
    GpuScratchPool *pool = GpuScratchPool::instance();

    uint8_t *staging = ctx->acquireStagingBuffer(std::max(srcRawBytes, dstRawBytes));
    if (!staging) return false;

    parallelReadBytes(device, staging, srcRect, bpp);

    const uint8_t chMask = (cudaFmt == KisCuda::FmtAlpha8Op) ? KisCuda::CHANNEL_MASK_ALL : channelMaskFor(channelFlags, cudaFmt);
    const bool needOrigDst = (chMask != KisCuda::CHANNEL_MASK_ALL);

    uint8_t *d_raw = reinterpret_cast<uint8_t *>(ctx->acquireDeviceScratch(std::max(srcRawBytes, dstRawBytes)));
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
    // Offload when chunk is large enough to beat H2D+D2H overhead (>= 256x256)
    if (nPixels < 65536 || nPixels > 256LL * 1024LL * 1024LL) return false;

    const KisGpuPixelFormat fmt = kisGpuFormatFromColorSpace(device->colorSpace());
    const int cudaFmt = toCudaFmt(fmt);
    if (cudaFmt < 0 || cudaFmt == KisCuda::FmtAlpha8Op) return false;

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
    } else {
        return false;
    }

    const bool prof = KisGpuProfiler::enabled();
    QElapsedTimer tOp;
    if (prof) tOp.start();

    QMutexLocker opsLock(&s_opsMutex);
    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    cudaStream_t st = ctx->computeStream();

    const int bpp = kisGpuBytesPerPixel(fmt);
    const size_t rawBytes = size_t(nPixels) * size_t(bpp);
    uint8_t *staging = ctx->acquireStagingBuffer(rawBytes);
    uint8_t *d_px = reinterpret_cast<uint8_t *>(ctx->acquireDeviceScratch(rawBytes));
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
    if (int64_t(rect.width()) * int64_t(rect.height()) < 16384 && lengthPx < 8.0) return false;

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
    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    cudaStream_t st = ctx->computeStream();
    GpuScratchPool *pool = GpuScratchPool::instance();

    uint8_t *staging = ctx->acquireStagingBuffer(std::max(srcRawBytes, dstRawBytes));
    if (!staging) return false;
    parallelReadBytes(device, staging, srcRect, bpp);

    const uint8_t chMask = (cudaFmt == KisCuda::FmtAlpha8Op) ? KisCuda::CHANNEL_MASK_ALL : channelMaskFor(channelFlags, cudaFmt);
    const bool needOrigDst = (chMask != KisCuda::CHANNEL_MASK_ALL);

    uint8_t *d_raw = reinterpret_cast<uint8_t *>(ctx->acquireDeviceScratch(std::max(srcRawBytes, dstRawBytes)));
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
