/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisGpuImageOpsKernels.h"
#include "KisGpuBlendKernels.h"

#include <cuda_fp16.h>
#include <math.h>

namespace KisCuda
{
namespace
{

__device__ __forceinline__ float clamp01f(float v)
{
    return fminf(1.0f, fmaxf(0.0f, v));
}

template<int FMT>
__device__ __forceinline__ float4 loadRawPx(const uint8_t *buf, int idx);

template<>
__device__ __forceinline__ float4 loadRawPx<FmtBGRA8>(const uint8_t *buf, int idx)
{
    const uchar4 p = reinterpret_cast<const uchar4 *>(buf)[idx];
    constexpr float inv = 1.0f / 255.0f;
    return make_float4(p.z * inv, p.y * inv, p.x * inv, p.w * inv);
}

template<>
__device__ __forceinline__ float4 loadRawPx<FmtBGRA16>(const uint8_t *buf, int idx)
{
    const ushort4 p = reinterpret_cast<const ushort4 *>(buf)[idx];
    constexpr float inv = 1.0f / 65535.0f;
    return make_float4(p.z * inv, p.y * inv, p.x * inv, p.w * inv);
}

template<>
__device__ __forceinline__ float4 loadRawPx<FmtRGBA16F>(const uint8_t *buf, int idx)
{
    const ushort4 p = reinterpret_cast<const ushort4 *>(buf)[idx];
    return make_float4(__half2float(__ushort_as_half(p.x)),
                       __half2float(__ushort_as_half(p.y)),
                       __half2float(__ushort_as_half(p.z)),
                       __half2float(__ushort_as_half(p.w)));
}

template<>
__device__ __forceinline__ float4 loadRawPx<FmtRGBA32F>(const uint8_t *buf, int idx)
{
    return reinterpret_cast<const float4 *>(buf)[idx];
}

template<int FMT>
__device__ __forceinline__ void storeRawPx(uint8_t *buf, int idx, float4 c);

template<>
__device__ __forceinline__ void storeRawPx<FmtBGRA8>(uint8_t *buf, int idx, float4 c)
{
    uchar4 p;
    p.x = static_cast<uint8_t>(__float2uint_rn(clamp01f(c.z) * 255.0f));
    p.y = static_cast<uint8_t>(__float2uint_rn(clamp01f(c.y) * 255.0f));
    p.z = static_cast<uint8_t>(__float2uint_rn(clamp01f(c.x) * 255.0f));
    p.w = static_cast<uint8_t>(__float2uint_rn(clamp01f(c.w) * 255.0f));
    reinterpret_cast<uchar4 *>(buf)[idx] = p;
}

template<>
__device__ __forceinline__ void storeRawPx<FmtBGRA16>(uint8_t *buf, int idx, float4 c)
{
    ushort4 p;
    p.x = static_cast<uint16_t>(__float2uint_rn(clamp01f(c.z) * 65535.0f));
    p.y = static_cast<uint16_t>(__float2uint_rn(clamp01f(c.y) * 65535.0f));
    p.z = static_cast<uint16_t>(__float2uint_rn(clamp01f(c.x) * 65535.0f));
    p.w = static_cast<uint16_t>(__float2uint_rn(clamp01f(c.w) * 65535.0f));
    reinterpret_cast<ushort4 *>(buf)[idx] = p;
}

template<>
__device__ __forceinline__ void storeRawPx<FmtRGBA16F>(uint8_t *buf, int idx, float4 c)
{
    ushort4 p;
    p.x = __half_as_ushort(__float2half(c.x));
    p.y = __half_as_ushort(__float2half(c.y));
    p.z = __half_as_ushort(__float2half(c.z));
    p.w = __half_as_ushort(__float2half(c.w));
    reinterpret_cast<ushort4 *>(buf)[idx] = p;
}

template<>
__device__ __forceinline__ void storeRawPx<FmtRGBA32F>(uint8_t *buf, int idx, float4 c)
{
    reinterpret_cast<float4 *>(buf)[idx] = c;
}

template<int FMT>
__global__ void projectiveTransformKernel(cudaTextureObject_t srcPremulTex,
                                          uint8_t *dst,
                                          ProjectiveTransformParams p)
{
    const int lx = blockIdx.x * blockDim.x + threadIdx.x;
    const int ly = blockIdx.y * blockDim.y + threadIdx.y;
    if (lx >= p.dstW || ly >= p.dstH) return;

    const float dx = float(p.dstOriginX + lx) + 0.5f;
    const float dy = float(p.dstOriginY + ly) + 0.5f;

    const float w = p.invM[6] * dx + p.invM[7] * dy + p.invM[8];
    float4 out = make_float4(0.0f, 0.0f, 0.0f, 0.0f);

    if (fabsf(w) > 1e-7f) {
        const float invW = 1.0f / w;
        const float sx = (p.invM[0] * dx + p.invM[1] * dy + p.invM[2]) * invW - float(p.srcOriginX);
        const float sy = (p.invM[3] * dx + p.invM[4] * dy + p.invM[5]) * invW - float(p.srcOriginY);
        if (sx >= 0.0f && sy >= 0.0f && sx < float(p.srcW) && sy < float(p.srcH)) {
            const float u = p.nearestNeighbor ? (floorf(sx) + 0.5f) : sx;
            const float v = p.nearestNeighbor ? (floorf(sy) + 0.5f) : sy;
            const float4 pm = tex2D<float4>(srcPremulTex, u, v);
            if (pm.w > 1e-6f) {
                const float invA = 1.0f / pm.w;
                out = make_float4(pm.x * invA, pm.y * invA, pm.z * invA, pm.w);
            }
        }
    }
    storeRawPx<FMT>(dst, ly * p.dstW + lx, out);
}

template<int FMT>
__global__ void unpackToPremulKernel(const uint8_t *src, float4 *dstPremul, int count)
{
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= count) return;
    const float4 c = loadRawPx<FMT>(src, i);
    const float a = clamp01f(c.w);
    dstPremul[i] = make_float4(c.x * a, c.y * a, c.z * a, a);
}

template<int FMT>
__global__ void packFromPremulKernel(const float4 *srcPremul,
                                     const uint8_t *origDst,
                                     uint8_t *dst,
                                     int count,
                                     uint8_t channelMask)
{
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= count) return;
    const float4 pm = srcPremul[i];
    float4 c = make_float4(0.0f, 0.0f, 0.0f, clamp01f(pm.w));
    if (c.w > 1e-6f) {
        const float invA = 1.0f / c.w;
        c.x = pm.x * invA;
        c.y = pm.y * invA;
        c.z = pm.z * invA;
    }
    if (channelMask != CHANNEL_MASK_ALL && origDst != nullptr) {
        const float4 orig = loadRawPx<FMT>(origDst, i);
        if (!(channelMask & 1u)) c.x = orig.x;
        if (!(channelMask & 2u)) c.y = orig.y;
        if (!(channelMask & 4u)) c.z = orig.z;
        if (!(channelMask & 8u)) c.w = orig.w;
    }
    storeRawPx<FMT>(dst, i, c);
}

__global__ void gaussianBlurPassKernel(const float4 *src,
                                       float4 *dst,
                                       int srcW,
                                       int srcH,
                                       int dstW,
                                       int dstH,
                                       int offX,
                                       int offY,
                                       const float *weights,
                                       int halfK,
                                       int horizontal)
{
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= dstW || y >= dstH) return;

    const int sx = x + offX;
    const int sy = y + offY;
    float4 acc = make_float4(0.0f, 0.0f, 0.0f, 0.0f);

    if (horizontal) {
        const float4 *row = src + size_t(sy) * size_t(srcW);
        for (int k = -halfK; k <= halfK; ++k) {
            const int cx = max(0, min(srcW - 1, sx + k));
            const float w = weights[k + halfK];
            const float4 p = row[cx];
            acc.x += p.x * w;
            acc.y += p.y * w;
            acc.z += p.z * w;
            acc.w += p.w * w;
        }
    } else {
        for (int k = -halfK; k <= halfK; ++k) {
            const int cy = max(0, min(srcH - 1, sy + k));
            const float w = weights[k + halfK];
            const float4 p = src[size_t(cy) * size_t(srcW) + size_t(sx)];
            acc.x += p.x * w;
            acc.y += p.y * w;
            acc.z += p.z * w;
            acc.w += p.w * w;
        }
    }
    dst[size_t(y) * size_t(dstW) + size_t(x)] = acc;
}

} // namespace

void launchProjectiveTransform(cudaTextureObject_t srcPremulTex,
                               uint8_t *d_dst,
                               const ProjectiveTransformParams &params,
                               cudaStream_t stream)
{
    if (params.dstW <= 0 || params.dstH <= 0) return;
    const dim3 block(16, 16, 1);
    const dim3 grid((params.dstW + 15) / 16, (params.dstH + 15) / 16, 1);
    switch (params.colorFmt) {
    case FmtBGRA8:   projectiveTransformKernel<FmtBGRA8><<<grid, block, 0, stream>>>(srcPremulTex, d_dst, params); break;
    case FmtBGRA16:  projectiveTransformKernel<FmtBGRA16><<<grid, block, 0, stream>>>(srcPremulTex, d_dst, params); break;
    case FmtRGBA16F: projectiveTransformKernel<FmtRGBA16F><<<grid, block, 0, stream>>>(srcPremulTex, d_dst, params); break;
    case FmtRGBA32F: projectiveTransformKernel<FmtRGBA32F><<<grid, block, 0, stream>>>(srcPremulTex, d_dst, params); break;
    default: break;
    }
}

void launchGaussianBlurPass(const float4 *d_srcPremul,
                            float4 *d_dstPremul,
                            int srcW,
                            int srcH,
                            int dstW,
                            int dstH,
                            int offX,
                            int offY,
                            const float *d_weights,
                            int halfK,
                            int horizontal,
                            cudaStream_t stream)
{
    if (dstW <= 0 || dstH <= 0) return;
    const dim3 block(16, 16, 1);
    const dim3 grid((dstW + 15) / 16, (dstH + 15) / 16, 1);
    gaussianBlurPassKernel<<<grid, block, 0, stream>>>(
        d_srcPremul, d_dstPremul, srcW, srcH, dstW, dstH, offX, offY, d_weights, halfK, horizontal);
}

void launchUnpackToPremulFloat4(const uint8_t *d_src,
                                 float4 *d_dstPremul,
                                 int count,
                                 int colorFmt,
                                 cudaStream_t stream)
{
    if (count <= 0) return;
    const int threads = 256;
    const int blocks = (count + threads - 1) / threads;
    switch (colorFmt) {
    case FmtBGRA8:   unpackToPremulKernel<FmtBGRA8><<<blocks, threads, 0, stream>>>(d_src, d_dstPremul, count); break;
    case FmtBGRA16:  unpackToPremulKernel<FmtBGRA16><<<blocks, threads, 0, stream>>>(d_src, d_dstPremul, count); break;
    case FmtRGBA16F: unpackToPremulKernel<FmtRGBA16F><<<blocks, threads, 0, stream>>>(d_src, d_dstPremul, count); break;
    case FmtRGBA32F: unpackToPremulKernel<FmtRGBA32F><<<blocks, threads, 0, stream>>>(d_src, d_dstPremul, count); break;
    default: break;
    }
}

void launchPackFromPremulFloat4(const float4 *d_srcPremul,
                                const uint8_t *d_origDst,
                                uint8_t *d_dst,
                                int count,
                                int colorFmt,
                                uint8_t channelMask,
                                cudaStream_t stream)
{
    if (count <= 0) return;
    const int threads = 256;
    const int blocks = (count + threads - 1) / threads;
    switch (colorFmt) {
    case FmtBGRA8:   packFromPremulKernel<FmtBGRA8><<<blocks, threads, 0, stream>>>(d_srcPremul, d_origDst, d_dst, count, channelMask); break;
    case FmtBGRA16:  packFromPremulKernel<FmtBGRA16><<<blocks, threads, 0, stream>>>(d_srcPremul, d_origDst, d_dst, count, channelMask); break;
    case FmtRGBA16F: packFromPremulKernel<FmtRGBA16F><<<blocks, threads, 0, stream>>>(d_srcPremul, d_origDst, d_dst, count, channelMask); break;
    case FmtRGBA32F: packFromPremulKernel<FmtRGBA32F><<<blocks, threads, 0, stream>>>(d_srcPremul, d_origDst, d_dst, count, channelMask); break;
    default: break;
    }
}

} // namespace KisCuda
