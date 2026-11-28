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

#include <KoColorSpace.h>
#include <kis_paint_device.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace
{

int toCudaFmt(KisGpuPixelFormat f)
{
    switch (f) {
    case KisGpuPixelFormat::RGBA8:   return KisCuda::FmtBGRA8;
    case KisGpuPixelFormat::RGBA16:  return KisCuda::FmtBGRA16;
    case KisGpuPixelFormat::RGBA16F: return KisCuda::FmtRGBA16F;
    case KisGpuPixelFormat::RGBA32F: return KisCuda::FmtRGBA32F;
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
        srcDevice->readBytes(staging, srcBounds.x(), srcBounds.y(), w, h);

        uint8_t *d_raw = nullptr;
        float4 *d_f4 = nullptr;
        if (cudaMalloc(&d_raw, rawBytes) != cudaSuccess || cudaMalloc(&d_f4, f4Bytes) != cudaSuccess) {
            if (d_raw) cudaFree(d_raw);
            if (d_f4) cudaFree(d_f4);
            return 0;
        }
        cudaMemcpyAsync(d_raw, staging, rawBytes, cudaMemcpyHostToDevice, st);
        KisCuda::launchUnpackToPremulFloat4(d_raw, d_f4, w * h, cudaFmt, st);

        const cudaChannelFormatDesc desc = cudaCreateChannelDesc<float4>();
        cudaArray_t arr = nullptr;
        if (cudaMallocArray(&arr, &desc, size_t(w), size_t(h)) != cudaSuccess) {
            cudaFree(d_raw);
            cudaFree(d_f4);
            return 0;
        }
        cudaMemcpy2DToArrayAsync(arr, 0, 0, d_f4, size_t(w) * sizeof(float4),
                                 size_t(w) * sizeof(float4), size_t(h), cudaMemcpyDeviceToDevice, st);
        cudaStreamSynchronize(st);
        cudaFree(d_raw);
        cudaFree(d_f4);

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
    dstDevice->writeBytes(h_dst, dstBounds.x(), dstBounds.y(), dstBounds.width(), dstBounds.height());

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

    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    cudaStream_t st = ctx->computeStream();

    uint8_t *staging = ctx->acquireStagingBuffer(std::max(srcRawBytes, dstRawBytes));
    if (!staging) return false;

    device->readBytes(staging, srcRect.x(), srcRect.y(), srcW, srcH);

    uint8_t *d_raw = nullptr;
    uint8_t *d_origDst = nullptr;
    float4 *d_bufA = nullptr;
    float4 *d_bufB = nullptr;
    float *d_wH = nullptr;
    float *d_wV = nullptr;

    const uint8_t chMask = channelMaskFor(channelFlags, cudaFmt);
    const bool needOrigDst = (chMask != KisCuda::CHANNEL_MASK_ALL);

    bool ok = (cudaMalloc(&d_raw, std::max(srcRawBytes, dstRawBytes)) == cudaSuccess &&
               cudaMalloc(&d_bufA, std::max(srcF4Bytes, dstF4Bytes)) == cudaSuccess &&
               cudaMalloc(&d_bufB, midF4Bytes) == cudaSuccess &&
               cudaMalloc(&d_wH, wH.size() * sizeof(float)) == cudaSuccess &&
               cudaMalloc(&d_wV, wV.size() * sizeof(float)) == cudaSuccess &&
               (!needOrigDst || cudaMalloc(&d_origDst, dstRawBytes) == cudaSuccess));
    if (!ok) {
        if (d_raw) cudaFree(d_raw);
        if (d_origDst) cudaFree(d_origDst);
        if (d_bufA) cudaFree(d_bufA);
        if (d_bufB) cudaFree(d_bufB);
        if (d_wH) cudaFree(d_wH);
        if (d_wV) cudaFree(d_wV);
        return false;
    }

    cudaMemcpyAsync(d_raw, staging, srcRawBytes, cudaMemcpyHostToDevice, st);
    cudaMemcpyAsync(d_wH, wH.data(), wH.size() * sizeof(float), cudaMemcpyHostToDevice, st);
    cudaMemcpyAsync(d_wV, wV.data(), wV.size() * sizeof(float), cudaMemcpyHostToDevice, st);
    KisCuda::launchUnpackToPremulFloat4(d_raw, d_bufA, srcW * srcH, cudaFmt, st);

    if (needOrigDst) {
        cudaStreamSynchronize(st);
        device->readBytes(staging, rect.x(), rect.y(), dstW, dstH);
        cudaMemcpyAsync(d_origDst, staging, dstRawBytes, cudaMemcpyHostToDevice, st);
    }

    // Pass 1: Horizontal blur (srcW x srcH -> dstW x srcH, offset X = halfH)
    KisCuda::launchGaussianBlurPass(d_bufA, d_bufB, srcW, srcH, dstW, srcH, halfH, 0, d_wH, halfH, 1, st);
    // Pass 2: Vertical blur (dstW x srcH -> dstW x dstH, offset Y = halfV)
    KisCuda::launchGaussianBlurPass(d_bufB, d_bufA, dstW, srcH, dstW, dstH, 0, halfV, d_wV, halfV, 0, st);

    KisCuda::launchPackFromPremulFloat4(d_bufA, d_origDst, d_raw, dstW * dstH, cudaFmt, chMask, st);
    cudaMemcpyAsync(staging, d_raw, dstRawBytes, cudaMemcpyDeviceToHost, st);
    cudaStreamSynchronize(st);

    device->writeBytes(staging, rect.x(), rect.y(), dstW, dstH);

    cudaFree(d_raw);
    if (d_origDst) cudaFree(d_origDst);
    cudaFree(d_bufA);
    cudaFree(d_bufB);
    cudaFree(d_wH);
    cudaFree(d_wV);

    if (prof) {
        KisGpuProfiler::log("GAUSS_BLUR_GPU rect=%dx%d r=%.1fx%.1f ms=%.2fms",
                            dstW, dstH, xRadius, yRadius, tBlur.nsecsElapsed() * 1e-6);
    }
    return true;
}
