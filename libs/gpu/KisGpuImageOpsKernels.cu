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

template<>
__device__ __forceinline__ float4 loadRawPx<FmtAlpha8Op>(const uint8_t *buf, int idx)
{
    const float a = float(buf[idx]) * (1.0f / 255.0f);
    return make_float4(1.0f, 1.0f, 1.0f, a);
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

template<>
__device__ __forceinline__ void storeRawPx<FmtAlpha8Op>(uint8_t *buf, int idx, float4 c)
{
    buf[idx] = static_cast<uint8_t>(__float2uint_rn(clamp01f(c.w) * 255.0f));
}

template<int FMT>
__global__ void projectiveTransformKernel(cudaTextureObject_t srcPremulTex,
                                          uint8_t *dst,
                                          ProjectiveTransformParams p,
                                          uint8_t *activeTiles,
                                          int tileCols)
{
    const int lx = blockIdx.x * blockDim.x + threadIdx.x;
    const int ly = blockIdx.y * blockDim.y + threadIdx.y;
    const bool inBounds = (lx < p.dstW && ly < p.dstH);

    float4 out = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
    if (inBounds) {
        const float dx = float(p.dstOriginX + lx) + 0.5f;
        const float dy = float(p.dstOriginY + ly) + 0.5f;

        const float w = p.invM[6] * dx + p.invM[7] * dy + p.invM[8];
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

    if (activeTiles) {
        const bool nonZero = inBounds && (out.w > 0.0f);
        if (__syncthreads_or(nonZero)) {
            if (threadIdx.x == 0 && threadIdx.y == 0) {
                const int tc = (blockIdx.x * 16) >> 6;
                const int tr = (blockIdx.y * 16) >> 6;
                activeTiles[tr * tileCols + tc] = 1;
            }
        }
    }
}

template<int FMT>
__global__ void projectiveTransformMacroTilesKernel(cudaTextureObject_t srcPremulTex,
                                                    const GpuMacroTileTransformJob *jobs,
                                                    ProjectiveTransformParams p)
{
    const GpuMacroTileTransformJob &job = jobs[blockIdx.z];
    const int tx = blockIdx.x * 16 + threadIdx.x;
    const int ty = blockIdx.y * 16 + threadIdx.y;

    const float dx = float(job.originX + tx) + 0.5f;
    const float dy = float(job.originY + ty) + 0.5f;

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
    storeRawPx<FMT>(job.dstTile, ty * 256 + tx, out);
}

template<int FMT>
__device__ __forceinline__ float4 loadPremulBorder(const uint8_t *src, int x, int y, int w, int h)
{
    if (x < 0 || y < 0 || x >= w || y >= h) {
        return make_float4(0.0f, 0.0f, 0.0f, 0.0f);
    }
    const float4 c = loadRawPx<FMT>(src, y * w + x);
    const float a = clamp01f(c.w);
    return make_float4(c.x * a, c.y * a, c.z * a, a);
}

template<int FMT>
__global__ void projectiveTransformRawKernel(const uint8_t *srcRaw,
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
            if (p.nearestNeighbor) {
                const int ix = int(floorf(sx));
                const int iy = int(floorf(sy));
                out = loadRawPx<FMT>(srcRaw, iy * p.srcW + ix);
            } else {
                const float fx = sx - 0.5f;
                const float fy = sy - 0.5f;
                const int x0 = int(floorf(fx));
                const int y0 = int(floorf(fy));
                const float tx = fx - float(x0);
                const float ty = fy - float(y0);
                const float4 c00 = loadPremulBorder<FMT>(srcRaw, x0,     y0,     p.srcW, p.srcH);
                const float4 c10 = loadPremulBorder<FMT>(srcRaw, x0 + 1, y0,     p.srcW, p.srcH);
                const float4 c01 = loadPremulBorder<FMT>(srcRaw, x0,     y0 + 1, p.srcW, p.srcH);
                const float4 c11 = loadPremulBorder<FMT>(srcRaw, x0 + 1, y0 + 1, p.srcW, p.srcH);
                const float w00 = (1.0f - tx) * (1.0f - ty);
                const float w10 = tx * (1.0f - ty);
                const float w01 = (1.0f - tx) * ty;
                const float w11 = tx * ty;
                const float4 pm = make_float4(
                    c00.x * w00 + c10.x * w10 + c01.x * w01 + c11.x * w11,
                    c00.y * w00 + c10.y * w10 + c01.y * w01 + c11.y * w11,
                    c00.z * w00 + c10.z * w10 + c01.z * w01 + c11.z * w11,
                    c00.w * w00 + c10.w * w10 + c01.w * w01 + c11.w * w11);
                if (pm.w > 1e-6f) {
                    const float invA = 1.0f / pm.w;
                    out = make_float4(pm.x * invA, pm.y * invA, pm.z * invA, pm.w);
                }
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

__device__ __forceinline__ void writeRGBSimpleDev(float &r, float &g, float &b, int sextant, float x, float m, float M)
{
    switch (sextant) {
    case 0: r = M;     g = x + m; b = m;     break;
    case 1: r = x + m; g = M;     b = m;     break;
    case 2: r = m;     g = M;     b = x + m; break;
    case 3: r = m;     g = x + m; b = M;     break;
    case 4: r = x + m; g = m;     b = M;     break;
    default: r = M;    g = m;     b = x + m; break;
    }
}

__device__ __forceinline__ void applyHsvTransformDev(float &r, float &g, float &b, const GpuColorFilterParams &p)
{
    constexpr float EPSILON = 1e-9f;
    const float M = fmaxf(r, fmaxf(g, b));
    const float m = fminf(r, fminf(g, b));
    float chroma = M - m;
    float v = M;
    if (p.subType == 1) {
        v = 0.5f * (M + m);
    } else if (p.subType == 2) {
        v = (r + g + b) * (1.0f / 3.0f);
    } else if (p.subType == 3) {
        v = p.lumaR * r + p.lumaG * g + p.lumaB * b;
    }

    const bool hasChroma = (p.subType == 0) ? (v > EPSILON) : (v > EPSILON && v < 1.0f - EPSILON);
    float h = 0.0f;
    if (!hasChroma) {
        chroma = 0.0f;
        if (p.p2 < 0.0f) {
            v *= p.p2 + 1.0f;
        } else {
            v += p.p2 * (1.0f - v);
        }
    } else {
        if (chroma > EPSILON) {
            if (r == M) h = (g - b) / chroma;
            else if (g == M) h = 2.0f + (b - r) / chroma;
            else h = 4.0f + (r - g) / chroma;

            h = h * 60.0f + p.p0 * 180.0f;
            h = fmodf(h, 360.0f);
            if (h < 0.0f) h += 360.0f;

            if (p.p1 > 0.0f) {
                chroma = fminf(1.0f, chroma * (1.0f + p.p1 + 2.0f * p.p1 * p.p1));
            } else {
                chroma *= p.p1 + 1.0f;
            }
        }
        const float dstV = p.p2 > 0.0f ? 1.0f : 0.0f;
        const float movement = fabsf(p.p2);
        v += movement * (dstV - v);
        chroma += movement * (-chroma);
        v = clamp01f(v);

        if (p.subType == 0) {
            chroma = fminf(v, chroma);
        } else if (p.subType == 1) {
            chroma = fminf(chroma, v >= 0.5f ? (2.0f - 2.0f * v) : (2.0f * v));
        } else if (p.subType == 2) {
            constexpr float oneThird = 1.0f / 3.0f;
            chroma = fminf(chroma, v >= oneThird ? (1.5f * (1.0f - v)) : (3.0f * v));
        }
    }

    if (v <= EPSILON) {
        r = g = b = 0.0f;
        return;
    }

    const float h60 = h * (1.0f / 60.0f);
    const int sextant = min(5, max(0, static_cast<int>(h60)));
    const float fract = h60 - float(sextant);
    const float x = (sextant & 1) ? (chroma - chroma * fract) : (chroma * fract);

    if (p.subType == 0) {
        writeRGBSimpleDev(r, g, b, sextant, x, v - chroma, v);
    } else if (p.subType == 1) {
        writeRGBSimpleDev(r, g, b, sextant, x, v - 0.5f * chroma, v + 0.5f * chroma);
    } else if (p.subType == 2) {
        const float mv = v - (1.0f / 3.0f) * (chroma + x);
        writeRGBSimpleDev(r, g, b, sextant, x, mv, chroma + mv);
    } else {
        switch (sextant) {
        case 0: r = chroma; g = x;      b = 0.0f;   break;
        case 1: r = x;      g = chroma; b = 0.0f;   break;
        case 2: r = 0.0f;   g = chroma; b = x;      break;
        case 3: r = 0.0f;   g = x;      b = chroma; break;
        case 4: r = x;      g = 0.0f;   b = chroma; break;
        default: r = chroma; g = 0.0f;  b = x;      break;
        }
        const float mv = v - r * p.lumaR - g * p.lumaG - b * p.lumaB;
        r += mv; g += mv; b += mv;
    }
}

__device__ __forceinline__ void rgbToHslDev(float r, float g, float b, float &h, float &s, float &l)
{
    const float M = fmaxf(r, fmaxf(g, b));
    const float m = fminf(r, fminf(g, b));
    l = 0.5f * (M + m);
    const float d = M - m;
    if (d <= 1e-7f) {
        h = 0.0f;
        s = 0.0f;
        return;
    }
    s = (l <= 0.5f) ? (d / (M + m)) : (d / fmaxf(1e-7f, 2.0f - M - m));
    if (r == M) h = (g - b) / d + (g < b ? 6.0f : 0.0f);
    else if (g == M) h = (b - r) / d + 2.0f;
    else h = (r - g) / d + 4.0f;
    h *= (1.0f / 6.0f);
}

__device__ __forceinline__ float hue2rgbDev(float p, float q, float t)
{
    if (t < 0.0f) t += 1.0f;
    if (t > 1.0f) t -= 1.0f;
    if (t < 1.0f / 6.0f) return p + (q - p) * 6.0f * t;
    if (t < 0.5f) return q;
    if (t < 2.0f / 3.0f) return p + (q - p) * (2.0f / 3.0f - t) * 6.0f;
    return p;
}

__device__ __forceinline__ void hslToRgbDev(float h, float s, float l, float &r, float &g, float &b)
{
    if (s <= 1e-7f) {
        r = g = b = l;
        return;
    }
    const float q = (l < 0.5f) ? (l * (1.0f + s)) : (l + s - l * s);
    const float p = 2.0f * l - q;
    r = hue2rgbDev(p, q, h + 1.0f / 3.0f);
    g = hue2rgbDev(p, q, h);
    b = hue2rgbDev(p, q, h - 1.0f / 3.0f);
}

__device__ __forceinline__ float cbChannelDev(float value, float lightness, float shadows, float midtones, float highlights)
{
    constexpr float a = 0.25f;
    constexpr float b = 0.333f;
    constexpr float scale = 0.7f;
    const float s = shadows * clamp01f((lightness - b) / -a + 0.5f) * scale;
    const float m = midtones * clamp01f((lightness - b) / a + 0.5f) * clamp01f((lightness + b - 1.0f) / -a + 0.5f) * scale;
    const float h = highlights * clamp01f((lightness + b - 1.0f) / a + 0.5f) * scale;
    return clamp01f(value + s + m + h);
}

template<int FMT>
__global__ void colorFilterKernel(uint8_t *pixels, int count, GpuColorFilterParams p)
{
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= count) return;

    float4 c = loadRawPx<FMT>(pixels, i);
    if (p.op == ColorFilterInvert) {
        c.x = 1.0f - c.x;
        c.y = 1.0f - c.y;
        c.z = 1.0f - c.z;
    } else if (p.op == ColorFilterDesaturate) {
        float g = 0.0f;
        switch (p.subType) {
        case 0: g = 0.5f * (fmaxf(c.x, fmaxf(c.y, c.z)) + fminf(c.x, fminf(c.y, c.z))); break;
        case 1: g = 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z; break;
        case 2: g = 0.299f * c.x + 0.587f * c.y + 0.114f * c.z; break;
        case 3: g = (c.x + c.y + c.z) * (1.0f / 3.0f); break;
        case 4: g = fminf(c.x, fminf(c.y, c.z)); break;
        default: g = fmaxf(c.x, fmaxf(c.y, c.z)); break;
        }
        c.x = c.y = c.z = g;
    } else if (p.op == ColorFilterHsv) {
        applyHsvTransformDev(c.x, c.y, c.z, p);
    } else if (p.op == ColorFilterColorBalance) {
        float h, s, l;
        rgbToHslDev(c.x, c.y, c.z, h, s, l);
        float vr = cbChannelDev(c.x, l, p.cbShadows[0], p.cbMidtones[0], p.cbHighlights[0]);
        float vg = cbChannelDev(c.y, l, p.cbShadows[1], p.cbMidtones[1], p.cbHighlights[1]);
        float vb = cbChannelDev(c.z, l, p.cbShadows[2], p.cbMidtones[2], p.cbHighlights[2]);
        if (p.subType != 0) {
            float h2, s2, l2;
            rgbToHslDev(vr, vg, vb, h2, s2, l2);
            hslToRgbDev(h2, s2, l, vr, vg, vb);
        }
        c.x = vr;
        c.y = vg;
        c.z = vb;
    } else if (p.op == ColorFilterThreshold) {
        const float luma = p.lumaR * c.x + p.lumaG * c.y + p.lumaB * c.z;
        const float v = (luma >= p.p0) ? 1.0f : 0.0f;
        c.x = c.y = c.z = v;
    } else if (p.op == ColorFilterPosterize) {
        const float steps = fmaxf(1.0f, p.p0);
        const float step = 1.0f / steps;
        c.x = clamp01f(floorf(c.x * steps + 0.5f) * step);
        c.y = clamp01f(floorf(c.y * steps + 0.5f) * step);
        c.z = clamp01f(floorf(c.z * steps + 0.5f) * step);
    } else if (p.op == ColorFilterAscCdl) {
        c.x = powf(fmaxf(0.0f, c.x * p.cbShadows[0] + p.cbMidtones[0]), p.cbHighlights[0]);
        c.y = powf(fmaxf(0.0f, c.y * p.cbShadows[1] + p.cbMidtones[1]), p.cbHighlights[1]);
        c.z = powf(fmaxf(0.0f, c.z * p.cbShadows[2] + p.cbMidtones[2]), p.cbHighlights[2]);
    } else if (p.op == ColorFilterNormalize) {
        float nx = c.x * 2.0f - 1.0f;
        float ny = c.y * 2.0f - 1.0f;
        float nz = c.z * 2.0f - 1.0f;
        const float len = sqrtf(nx * nx + ny * ny + nz * nz);
        if (len > 1e-7f) {
            const float inv = 1.0f / len;
            c.x = nx * inv * 0.5f + 0.5f;
            c.y = ny * inv * 0.5f + 0.5f;
            c.z = nz * inv * 0.5f + 0.5f;
        }
    } else if (p.op == ColorFilterColorToAlpha) {
        // Base color in cbShadows[0..2], threshold in p0 (0..1)
        const float br = p.cbShadows[0];
        const float bg = p.cbShadows[1];
        const float bb = p.cbShadows[2];
        const float dr = fabsf(c.x - br);
        const float dg = fabsf(c.y - bg);
        const float db = fabsf(c.z - bb);
        const float diff = fmaxf(dr, fmaxf(dg, db));
        const float thr = fmaxf(1e-5f, p.p0);
        const float newA = (diff >= thr) ? 1.0f : (diff / thr);
        if (newA < c.w) c.w = newA;
        if (newA > 1e-6f) {
            const float invA = 1.0f / newA;
            c.x = clamp01f((c.x - br) * invA + br);
            c.y = clamp01f((c.y - bg) * invA + bg);
            c.z = clamp01f((c.z - bb) * invA + bb);
        }
    } else if (p.op == ColorFilterDodgeBurn) {
        const float e = clamp01f(p.p0);
        auto adj = [e](float v, int mode) -> float {
            v = clamp01f(v);
            switch (mode) {
            case 0: return powf(v, 1.0f / (1.0f + e));             // Dodge Midtones
            case 1: return clamp01f(v * (1.0f + e));               // Dodge Highlights
            case 2: return clamp01f(v + e * (1.0f - v) * 0.5f);    // Dodge Shadows
            case 3: return powf(v, 1.0f + e);                      // Burn Midtones
            case 4: return clamp01f(1.0f - (1.0f - v) * (1.0f + e)); // Burn Highlights
            default: return clamp01f(v * (1.0f - e * 0.5f));       // Burn Shadows
            }
        };
        c.x = adj(c.x, p.subType);
        c.y = adj(c.y, p.subType);
        c.z = adj(c.z, p.subType);
    }
    storeRawPx<FMT>(pixels, i, c);
}

__global__ void motionBlurKernel(const float4 *src,
                                 float4 *dst,
                                 int srcW,
                                 int srcH,
                                 int dstW,
                                 int dstH,
                                 int offX,
                                 int offY,
                                 float dxStep,
                                 float dyStep,
                                 int numSamples)
{
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= dstW || y >= dstH) return;

    const float cx = float(x + offX);
    const float cy = float(y + offY);
    const float halfN = 0.5f * float(numSamples - 1);
    float4 acc = make_float4(0.0f, 0.0f, 0.0f, 0.0f);

    for (int i = 0; i < numSamples; ++i) {
        const float t = float(i) - halfN;
        const float fx = cx + t * dxStep;
        const float fy = cy + t * dyStep;
        const int x0 = max(0, min(srcW - 1, int(floorf(fx))));
        const int y0 = max(0, min(srcH - 1, int(floorf(fy))));
        const int x1 = min(srcW - 1, x0 + 1);
        const int y1 = min(srcH - 1, y0 + 1);
        const float wx = fx - floorf(fx);
        const float wy = fy - floorf(fy);

        const float4 p00 = src[size_t(y0) * size_t(srcW) + size_t(x0)];
        const float4 p10 = src[size_t(y0) * size_t(srcW) + size_t(x1)];
        const float4 p01 = src[size_t(y1) * size_t(srcW) + size_t(x0)];
        const float4 p11 = src[size_t(y1) * size_t(srcW) + size_t(x1)];

        const float w00 = (1.0f - wx) * (1.0f - wy);
        const float w10 = wx * (1.0f - wy);
        const float w01 = (1.0f - wx) * wy;
        const float w11 = wx * wy;

        acc.x += p00.x * w00 + p10.x * w10 + p01.x * w01 + p11.x * w11;
        acc.y += p00.y * w00 + p10.y * w10 + p01.y * w01 + p11.y * w11;
        acc.z += p00.z * w00 + p10.z * w10 + p01.z * w01 + p11.z * w11;
        acc.w += p00.w * w00 + p10.w * w10 + p01.w * w01 + p11.w * w11;
    }

    const float invN = 1.0f / float(numSamples);
    dst[size_t(y) * size_t(dstW) + size_t(x)] = make_float4(acc.x * invN, acc.y * invN, acc.z * invN, acc.w * invN);
}

__device__ __forceinline__ float sampleLut256(const float *lut, float v)
{
    const float f = clamp01f(v) * 255.0f;
    const int i0 = min(255, max(0, int(floorf(f))));
    const int i1 = min(255, i0 + 1);
    const float t = f - float(i0);
    return lut[i0] * (1.0f - t) + lut[i1] * t;
}

template<int FMT>
__global__ void channelLutFilterKernel(uint8_t *pixels, int count, const float *lutRGBA)
{
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= count) return;

    float4 c = loadRawPx<FMT>(pixels, i);
    c.x = sampleLut256(lutRGBA + 0, c.x);
    c.y = sampleLut256(lutRGBA + 256, c.y);
    c.z = sampleLut256(lutRGBA + 512, c.z);
    c.w = sampleLut256(lutRGBA + 768, c.w);
    storeRawPx<FMT>(pixels, i, c);
}

__device__ __forceinline__ void evalMlsWarpDev(float vx, float vy, const GpuWarpParams &p, float &outX, float &outY)
{
    const int n = p.numPoints;
    float w[MAX_WARP_POINTS];
    float sumW = 0.0f;
    float pStarX = 0.0f, pStarY = 0.0f;
    float qStarX = 0.0f, qStarY = 0.0f;

    for (int i = 0; i < n; ++i) {
        const float dx = p.dstPtsX[i] - vx;
        const float dy = p.dstPtsY[i] - vy;
        const float d2 = dx * dx + dy * dy;
        if (d2 < 1e-6f) {
            outX = p.srcPtsX[i];
            outY = p.srcPtsY[i];
            return;
        }
        const float wi = (p.alpha == 1.0f) ? (1.0f / d2) : (1.0f / powf(d2, p.alpha));
        w[i] = wi;
        sumW += wi;
        pStarX += wi * p.dstPtsX[i];
        pStarY += wi * p.dstPtsY[i];
        qStarX += wi * p.srcPtsX[i];
        qStarY += wi * p.srcPtsY[i];
    }
    const float invSumW = 1.0f / fmaxf(1e-12f, sumW);
    pStarX *= invSumW; pStarY *= invSumW;
    qStarX *= invSumW; qStarY *= invSumW;

    const float tx = vx - pStarX;
    const float ty = vy - pStarY;

    if (p.warpType == 0) {
        // Affine MLS
        float a00 = 0.0f, a01 = 0.0f, a11 = 0.0f;
        for (int i = 0; i < n; ++i) {
            const float px = p.dstPtsX[i] - pStarX;
            const float py = p.dstPtsY[i] - pStarY;
            a00 += w[i] * px * px;
            a01 += w[i] * px * py;
            a11 += w[i] * py * py;
        }
        const float det = a00 * a11 - a01 * a01;
        if (fabsf(det) < 1e-10f) {
            outX = vx; outY = vy;
            return;
        }
        const float invDet = 1.0f / det;
        const float preX = (tx * a11 - ty * a01) * invDet;
        const float preY = (-tx * a01 + ty * a00) * invDet;
        float rx = qStarX, ry = qStarY;
        for (int i = 0; i < n; ++i) {
            const float px = p.dstPtsX[i] - pStarX;
            const float py = p.dstPtsY[i] - pStarY;
            const float qx = p.srcPtsX[i] - qStarX;
            const float qy = p.srcPtsY[i] - qStarY;
            const float aj = w[i] * (preX * px + preY * py);
            rx += aj * qx;
            ry += aj * qy;
        }
        outX = rx; outY = ry;
    } else {
        // Similitude (warpType==2) or Rigid (warpType==1) MLS
        float muS = 0.0f;
        float r0 = 0.0f, r1 = 0.0f;
        for (int i = 0; i < n; ++i) {
            const float px = p.dstPtsX[i] - pStarX;
            const float py = p.dstPtsY[i] - pStarY;
            const float qx = p.srcPtsX[i] - qStarX;
            const float qy = p.srcPtsY[i] - qStarY;
            const float wi = w[i];
            muS += wi * (px * px + py * py);
            const float a = wi * (px * tx + py * ty);
            const float b = wi * (py * tx - px * ty);
            r0 += a * qx + b * qy;
            r1 += a * qy - b * qx;
        }
        if (p.warpType == 1) {
            // Rigid: normalize length to |v - p*|
            const float rLen = sqrtf(r0 * r0 + r1 * r1);
            const float tLen = sqrtf(tx * tx + ty * ty);
            const float s = (rLen > 1e-10f) ? (tLen / rLen) : 0.0f;
            outX = qStarX + r0 * s;
            outY = qStarY + r1 * s;
        } else {
            // Similitude: divide by muS
            const float invMu = (muS > 1e-10f) ? (1.0f / muS) : 0.0f;
            outX = qStarX + r0 * invMu;
            outY = qStarY + r1 * invMu;
        }
    }
}

template<int FMT>
__global__ void warpTransformKernel(cudaTextureObject_t srcPremulTex,
                                    uint8_t *dst,
                                    GpuWarpParams p,
                                    uint8_t *activeTiles,
                                    int tileCols)
{
    const int lx = blockIdx.x * blockDim.x + threadIdx.x;
    const int ly = blockIdx.y * blockDim.y + threadIdx.y;
    const bool inBounds = (lx < p.dstW && ly < p.dstH);

    float4 out = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
    if (inBounds) {
        const float dx = float(p.dstOriginX + lx) + 0.5f;
        const float dy = float(p.dstOriginY + ly) + 0.5f;
        float sxWorld, syWorld;
        evalMlsWarpDev(dx, dy, p, sxWorld, syWorld);

        const float sx = sxWorld - float(p.srcOriginX);
        const float sy = syWorld - float(p.srcOriginY);
        if (sx >= 0.0f && sy >= 0.0f && sx < float(p.srcW) && sy < float(p.srcH)) {
            const float4 pm = tex2D<float4>(srcPremulTex, sx, sy);
            if (pm.w > 1e-6f) {
                const float invA = 1.0f / pm.w;
                out = make_float4(pm.x * invA, pm.y * invA, pm.z * invA, pm.w);
            }
        }
        storeRawPx<FMT>(dst, ly * p.dstW + lx, out);
    }

    if (activeTiles) {
        const bool nonZero = inBounds && (out.w > 0.0f);
        if (__syncthreads_or(nonZero)) {
            if (threadIdx.x == 0 && threadIdx.y == 0) {
                const int tc = (blockIdx.x * 16) >> 6;
                const int tr = (blockIdx.y * 16) >> 6;
                activeTiles[tr * tileCols + tc] = 1;
            }
        }
    }
}

template<int FMT>
__global__ void warpTransformMacroTilesKernel(cudaTextureObject_t srcPremulTex,
                                              const GpuMacroTileTransformJob *jobs,
                                              GpuWarpParams p)
{
    const GpuMacroTileTransformJob &job = jobs[blockIdx.z];
    const int tx = blockIdx.x * 16 + threadIdx.x;
    const int ty = blockIdx.y * 16 + threadIdx.y;

    const float dx = float(job.originX + tx) + 0.5f;
    const float dy = float(job.originY + ty) + 0.5f;
    float sxWorld, syWorld;
    evalMlsWarpDev(dx, dy, p, sxWorld, syWorld);

    const float sx = sxWorld - float(p.srcOriginX);
    const float sy = syWorld - float(p.srcOriginY);
    float4 out = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
    if (sx >= 0.0f && sy >= 0.0f && sx < float(p.srcW) && sy < float(p.srcH)) {
        const float4 pm = tex2D<float4>(srcPremulTex, sx, sy);
        if (pm.w > 1e-6f) {
            const float invA = 1.0f / pm.w;
            out = make_float4(pm.x * invA, pm.y * invA, pm.z * invA, pm.w);
        }
    }
    storeRawPx<FMT>(job.dstTile, ty * 256 + tx, out);
}

__global__ void convolution2DKernel(const float4 *src,
                                    float4 *dst,
                                    int srcW,
                                    int srcH,
                                    int dstW,
                                    int dstH,
                                    int kW,
                                    int kH,
                                    const float *kernel,
                                    float invFactor,
                                    float offset)
{
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= dstW || y >= dstH) return;

    const int halfW = kW / 2;
    const int halfH = kH / 2;
    const int sx = x + halfW;
    const int sy = y + halfH;

    float4 acc = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
    for (int ky = 0; ky < kH; ++ky) {
        const int cy = max(0, min(srcH - 1, sy + ky - halfH));
        const float4 *sRow = src + size_t(cy) * size_t(srcW);
        const float *kRow = kernel + ky * kW;
        for (int kx = 0; kx < kW; ++kx) {
            const int cx = max(0, min(srcW - 1, sx + kx - halfW));
            const float w = kRow[kx];
            if (w != 0.0f) {
                const float4 p = sRow[cx];
                acc.x += p.x * w;
                acc.y += p.y * w;
                acc.z += p.z * w;
                acc.w += p.w * w;
            }
        }
    }
    const float4 center = src[size_t(sy) * size_t(srcW) + size_t(sx)];
    const float a = clamp01f(acc.w * invFactor);
    dst[size_t(y) * size_t(dstW) + size_t(x)] = make_float4(
        acc.x * invFactor + offset * center.w,
        acc.y * invFactor + offset * center.w,
        acc.z * invFactor + offset * center.w,
        a);
}

template<int FMT>
__global__ void pixelizeKernel(const uint8_t *src,
                               uint8_t *dst,
                               int srcOriginX,
                               int srcOriginY,
                               int srcW,
                               int srcH,
                               int dstOriginX,
                               int dstOriginY,
                               int dstW,
                               int dstH,
                               int cellW,
                               int cellH)
{
    const int lx = blockIdx.x * blockDim.x + threadIdx.x;
    const int ly = blockIdx.y * blockDim.y + threadIdx.y;
    if (lx >= dstW || ly >= dstH) return;

    const int wx = dstOriginX + lx;
    const int wy = dstOriginY + ly;
    // Floor-divide to cell origin
    const int cx = (wx >= 0 ? (wx / cellW) : ((wx - cellW + 1) / cellW)) * cellW;
    const int cy = (wy >= 0 ? (wy / cellH) : ((wy - cellH + 1) / cellH)) * cellH;

    const int x0 = max(0, cx - srcOriginX);
    const int y0 = max(0, cy - srcOriginY);
    const int x1 = min(srcW, cx + cellW - srcOriginX);
    const int y1 = min(srcH, cy + cellH - srcOriginY);

    float4 acc = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
    int count = 0;
    for (int py = y0; py < y1; ++py) {
        for (int px = x0; px < x1; ++px) {
            const float4 c = loadRawPx<FMT>(src, py * srcW + px);
            acc.x += c.x * c.w;
            acc.y += c.y * c.w;
            acc.z += c.z * c.w;
            acc.w += c.w;
            ++count;
        }
    }
    float4 out = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
    if (count > 0 && acc.w > 1e-6f) {
        const float invW = 1.0f / acc.w;
        out = make_float4(acc.x * invW, acc.y * invW, acc.z * invW, acc.w / float(count));
    }
    storeRawPx<FMT>(dst, ly * dstW + lx, out);
}

template<int FMT>
__global__ void lightnessLutFilterKernel(uint8_t *pixels, int count, const float *lut256)
{
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= count) return;

    float4 c = loadRawPx<FMT>(pixels, i);
    // Apply lightness transfer in HSL lightness space preserving Hue & Saturation
    float h, s, l;
    rgbToHslDev(c.x, c.y, c.z, h, s, l);
    const float newL = sampleLut256(lut256, l);
    hslToRgbDev(h, s, newL, c.x, c.y, c.z);
    storeRawPx<FMT>(pixels, i, c);
}

template<int FMT>
__global__ void gradientMapKernel(uint8_t *pixels,
                                  int count,
                                  const float4 *gradLut256,
                                  float lumaR,
                                  float lumaG,
                                  float lumaB,
                                  int nearest)
{
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= count) return;

    float4 c = loadRawPx<FMT>(pixels, i);
    const float t = clamp01f(lumaR * c.x + lumaG * c.y + lumaB * c.z);
    float4 g;
    if (nearest) {
        const int idx = min(255, max(0, int(__float2uint_rn(t * 255.0f))));
        g = gradLut256[idx];
    } else {
        const float f = t * 255.0f;
        const int i0 = min(255, max(0, int(floorf(f))));
        const int i1 = min(255, i0 + 1);
        const float frac = f - float(i0);
        const float4 g0 = gradLut256[i0];
        const float4 g1 = gradLut256[i1];
        g = make_float4(g0.x + (g1.x - g0.x) * frac,
                        g0.y + (g1.y - g0.y) * frac,
                        g0.z + (g1.z - g0.z) * frac,
                        g0.w + (g1.w - g0.w) * frac);
    }
    g.w = fminf(c.w, g.w);
    storeRawPx<FMT>(pixels, i, g);
}

template<int FMT>
__global__ void gradientFillKernel(uint8_t *dst, const float4 *gradLut1024, GpuGradientFillParams p)
{
    const int lx = blockIdx.x * blockDim.x + threadIdx.x;
    const int ly = blockIdx.y * blockDim.y + threadIdx.y;
    if (lx >= p.width || ly >= p.height) return;

    const float x = float(p.originX + lx);
    const float y = float(p.originY + ly);
    const float vx = x - p.startX;
    const float vy = y - p.startY;
    const float dx = p.endX - p.startX;
    const float dy = p.endY - p.startY;
    const float len2 = dx * dx + dy * dy;
    const float len = sqrtf(len2);

    float t = 0.0f;
    if (len > 1e-6f) {
        const float invLen = 1.0f / len;
        if (p.shape == 0) { // Linear
            t = (vx * dx + vy * dy) / len2;
        } else if (p.shape == 1) { // BiLinear
            t = fabsf((vx * dx + vy * dy) / len2);
        } else if (p.shape == 2) { // Radial
            t = sqrtf(vx * vx + vy * vy) * invLen;
        } else if (p.shape == 3) { // Square
            const float nx = dx * invLen;
            const float ny = dy * invLen;
            const float u = fabsf(vx * nx + vy * ny) * invLen;
            const float v = fabsf(-vx * ny + vy * nx) * invLen;
            t = fmaxf(u, v);
        } else if (p.shape == 4 || p.shape == 5) { // Conical / ConicalSymmetric
            const float baseAng = atan2f(dy, dx);
            float ang = atan2f(vy, vx) - baseAng;
            constexpr float TWO_PI = 6.28318530718f;
            ang = fmodf(ang, TWO_PI);
            if (ang < 0.0f) ang += TWO_PI;
            t = ang / TWO_PI;
            if (p.shape == 5) {
                t = (t <= 0.5f) ? (t * 2.0f) : ((1.0f - t) * 2.0f);
            }
        }
    }

    // Repeat handling
    if (p.repeat == 0) {
        t = clamp01f(t);
    } else if (p.repeat == 1) {
        t = t - floorf(t);
    } else {
        const float f = floorf(t);
        t = t - f;
        if ((int(f) & 1) != 0) t = 1.0f - t;
    }
    if (p.reverse) t = 1.0f - t;

    const float fi = clamp01f(t) * 1023.0f;
    const int i0 = min(1023, max(0, int(floorf(fi))));
    const int i1 = min(1023, i0 + 1);
    const float frac = fi - float(i0);
    const float4 g0 = gradLut1024[i0];
    const float4 g1 = gradLut1024[i1];
    float4 src = make_float4(g0.x + (g1.x - g0.x) * frac,
                             g0.y + (g1.y - g0.y) * frac,
                             g0.z + (g1.z - g0.z) * frac,
                             (g0.w + (g1.w - g0.w) * frac) * p.opacity);

    const int idx = ly * p.width + lx;
    if (p.copyMode) {
        storeRawPx<FMT>(dst, idx, src);
    } else {
        const float4 d = loadRawPx<FMT>(dst, idx);
        const float sa = clamp01f(src.w);
        const float da = clamp01f(d.w);
        const float outA = sa + da * (1.0f - sa);
        float4 out = make_float4(0.0f, 0.0f, 0.0f, outA);
        if (outA > 1e-6f) {
            const float invOutA = 1.0f / outA;
            const float dKeep = da * (1.0f - sa);
            out.x = (src.x * sa + d.x * dKeep) * invOutA;
            out.y = (src.y * sa + d.y * dKeep) * invOutA;
            out.z = (src.z * sa + d.z * dKeep) * invOutA;
        }
        storeRawPx<FMT>(dst, idx, out);
    }
}

__device__ __forceinline__ float noiseHash2D(int x, int y, uint64_t seed)
{
    uint64_t h = (uint64_t(uint32_t(x)) * 0xBF58476D1CE4E5B9ULL) ^
                 (uint64_t(uint32_t(y)) * 0x94D049BB133111EBULL) ^
                 (seed * 0x9E3779B97F4A7C15ULL + 0x2545F4914F6CDD1DULL);
    h = (h ^ (h >> 30)) * 0xBF58476D1CE4E5B9ULL;
    h = (h ^ (h >> 27)) * 0x94D049BB133111EBULL;
    h = h ^ (h >> 31);
    return float(h >> 40) * (1.0f / 16777216.0f);
}

template <int FMT>
__global__ void randomNoiseKernel(uint8_t *pixels, GpuRandomNoiseParams p)
{
    const int lx = blockIdx.x * blockDim.x + threadIdx.x;
    const int ly = blockIdx.y * blockDim.y + threadIdx.y;
    if (lx >= p.width || ly >= p.height) return;

    const int gx = p.originX + lx;
    const int gy = p.originY + ly;
    if (noiseHash2D(gx, gy, p.seedThreshold) <= p.threshold) return;

    const float nr = noiseHash2D(gx, gy, p.seedRed);
    const float ng = p.grayscale ? nr : noiseHash2D(gx, gy, p.seedGreen);
    const float nb = p.grayscale ? nr : noiseHash2D(gx, gy, p.seedBlue);

    const int idx = ly * p.width + lx;
    if (p.opacity >= 0.9999f) {
        storeRawPx<FMT>(pixels, idx, make_float4(nr, ng, nb, 1.0f));
    } else {
        const float4 orig = loadRawPx<FMT>(pixels, idx);
        const float w0 = p.opacity;
        const float w1 = 1.0f - w0;
        const float da = clamp01f(orig.w);
        const float outA = w0 + w1 * da;
        float4 out = make_float4(0.0f, 0.0f, 0.0f, outA);
        if (outA > 1e-6f) {
            const float invOutA = 1.0f / outA;
            const float dKeep = w1 * da;
            out.x = (nr * w0 + orig.x * dKeep) * invOutA;
            out.y = (ng * w0 + orig.y * dKeep) * invOutA;
            out.z = (nb * w0 + orig.z * dKeep) * invOutA;
        }
        storeRawPx<FMT>(pixels, idx, out);
    }
}

__device__ __forceinline__ float evalWaveCurve(int coord, int base, int amp, int wl, int shape, int shift)
{
    if (amp == 0) return float(base);
    const int safeWl = (wl == 0) ? 1 : wl;
    const int s = shift + coord;
    if (shape == 1) {
        const int q = s / safeWl;
        const int r = s % safeWl;
        const float sign = (q & 1) ? -1.0f : 1.0f;
        return float(base) + float(amp) * sign * (0.5f - float(r) / float(safeWl));
    }
    return float(base) + float(amp) * cosf(float(s) / float(safeWl));
}

template <int FMT>
__global__ void waveFilterKernel(const float4 *srcPremul, uint8_t *dst, GpuWaveParams p)
{
    const int lx = blockIdx.x * blockDim.x + threadIdx.x;
    const int ly = blockIdx.y * blockDim.y + threadIdx.y;
    if (lx >= p.dstW || ly >= p.dstH) return;

    const int gx = p.dstOriginX + lx;
    const int gy = p.dstOriginY + ly;

    const float xv = evalWaveCurve(gy, gx, p.hAmplitude, p.hWavelength, p.hShape, p.hShift);
    const float yv = evalWaveCurve(gx, gy, p.vAmplitude, p.vWavelength, p.vShape, p.vShift);

    const float sx = xv - float(p.srcOriginX);
    const float sy = yv - float(p.srcOriginY);

    const int x0 = int(floorf(sx));
    const int y0 = int(floorf(sy));
    const float fx = sx - float(x0);
    const float fy = sy - float(y0);

    const int cx0 = min(p.srcW - 1, max(0, x0));
    const int cx1 = min(p.srcW - 1, max(0, x0 + 1));
    const int cy0 = min(p.srcH - 1, max(0, y0));
    const int cy1 = min(p.srcH - 1, max(0, y0 + 1));

    const float4 p00 = srcPremul[cy0 * p.srcW + cx0];
    const float4 p10 = srcPremul[cy0 * p.srcW + cx1];
    const float4 p01 = srcPremul[cy1 * p.srcW + cx0];
    const float4 p11 = srcPremul[cy1 * p.srcW + cx1];

    const float w00 = (1.0f - fx) * (1.0f - fy);
    const float w10 = fx * (1.0f - fy);
    const float w01 = (1.0f - fx) * fy;
    const float w11 = fx * fy;

    const float pr = p00.x * w00 + p10.x * w10 + p01.x * w01 + p11.x * w11;
    const float pg = p00.y * w00 + p10.y * w10 + p01.y * w01 + p11.y * w11;
    const float pb = p00.z * w00 + p10.z * w10 + p01.z * w01 + p11.z * w11;
    const float pa = p00.w * w00 + p10.w * w10 + p01.w * w01 + p11.w * w11;

    float4 out = make_float4(0.0f, 0.0f, 0.0f, pa);
    if (pa > 1e-6f) {
        const float invA = 1.0f / pa;
        out.x = pr * invA;
        out.y = pg * invA;
        out.z = pb * invA;
    }
    storeRawPx<FMT>(dst, ly * p.dstW + lx, out);
}

template <int FMT>
__global__ void oilPaintKernel(const uint8_t *src, uint8_t *dst, GpuOilPaintParams p)
{
    constexpr int MAX_R = 7;
    constexpr int MAX_TILE = 16 + 2 * MAX_R; // 30
    __shared__ float4 s_px[MAX_TILE * MAX_TILE];
    __shared__ int16_t s_bin[MAX_TILE * MAX_TILE];

    const int R = p.radius;
    const int tileW = 16 + 2 * R;
    const int tileH = 16 + 2 * R;
    const int blockOriginX = blockIdx.x * 16;
    const int blockOriginY = blockIdx.y * 16;
    const int tid = threadIdx.y * 16 + threadIdx.x;
    const int totalTile = tileW * tileH;

    for (int i = tid; i < totalTile; i += 256) {
        const int ty = i / tileW;
        const int tx = i - ty * tileW;
        const int sx = min(p.srcW - 1, max(0, blockOriginX + tx));
        const int sy = min(p.srcH - 1, max(0, blockOriginY + ty));
        const float4 px = loadRawPx<FMT>(src, sy * p.srcW + sx);
        s_px[i] = px;
        if (px.w < (0.5f / 255.0f)) {
            s_bin[i] = -1;
        } else {
            const float lum = clamp01f(px.x * p.lumaR + px.y * p.lumaG + px.z * p.lumaB);
            const int b = min(p.smoothness, max(0, int(lum * float(p.smoothness))));
            s_bin[i] = int16_t(b);
        }
    }
    __syncthreads();

    const int lx = blockOriginX + threadIdx.x;
    const int ly = blockOriginY + threadIdx.y;
    if (lx >= p.dstW || ly >= p.dstH) return;

    const int cx = threadIdx.x + R;
    const int cy = threadIdx.y + R;
    const float centerA = s_px[cy * tileW + cx].w;
    if (centerA <= 0.0f) {
        storeRawPx<FMT>(dst, ly * p.dstW + lx, make_float4(0.0f, 0.0f, 0.0f, 0.0f));
        return;
    }

    uint8_t counts[256];
    for (int i = 0; i <= p.smoothness; ++i) {
        counts[i] = 0;
    }

    for (int dy = -R; dy <= R; ++dy) {
        const int rowOff = (cy + dy) * tileW + (cx - R);
        for (int dx = 0; dx <= 2 * R; ++dx) {
            const int b = s_bin[rowOff + dx];
            if (b >= 0) {
                counts[b]++;
            }
        }
    }

    int bestBin = 0;
    int maxCount = 0;
    for (int i = 0; i <= p.smoothness; ++i) {
        if (counts[i] > maxCount) {
            maxCount = counts[i];
            bestBin = i;
        }
    }

    float4 out = make_float4(0.0f, 0.0f, 0.0f, centerA);
    if (maxCount > 0) {
        float sumR = 0.0f, sumG = 0.0f, sumB = 0.0f;
        for (int dy = -R; dy <= R; ++dy) {
            const int rowOff = (cy + dy) * tileW + (cx - R);
            for (int dx = 0; dx <= 2 * R; ++dx) {
                if (s_bin[rowOff + dx] == bestBin) {
                    const float4 q = s_px[rowOff + dx];
                    sumR += q.x;
                    sumG += q.y;
                    sumB += q.z;
                }
            }
        }
        const float invN = 1.0f / float(maxCount);
        out.x = sumR * invN;
        out.y = sumG * invN;
        out.z = sumB * invN;
    }
    storeRawPx<FMT>(dst, ly * p.dstW + lx, out);
}

__device__ __forceinline__ float srgbToLinear(float c)
{
    c = clamp01f(c);
    return (c <= 0.04045f) ? (c / 12.92f) : powf((c + 0.055f) / 1.055f, 2.4f);
}

__device__ __forceinline__ float labF(float t)
{
    return (t > 0.008856451679f) ? cbrtf(t) : (7.787037037f * t + 16.0f / 116.0f);
}

template <int FMT>
__global__ void histogramKernel(const uint8_t *pixels, int count, uint32_t *outBuf, GpuHistogramParams p)
{
    __shared__ uint32_t s_bins[4 * 256];
    __shared__ uint32_t s_outL[4];
    __shared__ uint32_t s_outR[4];
    __shared__ uint32_t s_count;

    const int tid = threadIdx.x;
    for (int i = tid; i < 4 * 256; i += blockDim.x) {
        s_bins[i] = 0;
    }
    if (tid < 4) {
        s_outL[tid] = 0;
        s_outR[tid] = 0;
    }
    if (tid == 0) {
        s_count = 0;
    }
    __syncthreads();

    const float from = p.viewFrom;
    const float to = p.viewFrom + p.viewWidth;
    const float invW = (p.viewWidth > 1e-9f) ? (255.0f / p.viewWidth) : 0.0f;
    const int numCh = (p.mode == 0) ? 4 : 3;

    const int stride = blockDim.x * gridDim.x;
    uint32_t localCount = 0;

    for (int idx = blockIdx.x * blockDim.x + tid; idx < count; idx += stride) {
        const float4 px = loadRawPx<FMT>(pixels, idx);
        if (p.skipTransparent && px.w < (0.5f / 255.0f)) {
            continue;
        }
        localCount++;

        if (p.mode == 2) {
            // Generic CIE L*a*b* (ICC D50)
            const float lr = srgbToLinear(px.x);
            const float lg = srgbToLinear(px.y);
            const float lb = srgbToLinear(px.z);
            const float X = (0.4360747f * lr + 0.3850649f * lg + 0.1430804f * lb) / 0.96422f;
            const float Y = (0.2225045f * lr + 0.7168786f * lg + 0.0606169f * lb);
            const float Z = (0.0139322f * lr + 0.0971045f * lg + 0.7141733f * lb) / 0.82521f;
            const float fx = labF(X);
            const float fy = labF(Y);
            const float fz = labF(Z);
            const float L = 116.0f * fy - 16.0f;
            const float a = 500.0f * (fx - fy);
            const float b = 200.0f * (fy - fz);
            const int bL = min(255, max(0, int(L * 2.55f + 0.5f)));
            const int bA = min(255, max(0, int(a + 128.0f + 0.5f)));
            const int bB = min(255, max(0, int(b + 128.0f + 0.5f)));
            atomicAdd(&s_bins[0 * 256 + bL], 1u);
            atomicAdd(&s_bins[1 * 256 + bA], 1u);
            atomicAdd(&s_bins[2 * 256 + bB], 1u);
        } else {
            float vals[4] = { px.x, px.y, px.z, px.w };
            for (int c = 0; c < numCh; ++c) {
                const float v = vals[c];
                if (v > to) {
                    atomicAdd(&s_outR[c], 1u);
                } else if (v < from) {
                    atomicAdd(&s_outL[c], 1u);
                } else {
                    const int bin = min(255, max(0, int((v - from) * invW + ((FMT == FmtBGRA8 || p.mode == 1) ? 0.5f : 0.0f))));
                    atomicAdd(&s_bins[c * 256 + bin], 1u);
                }
            }
        }
    }

    if (localCount > 0) {
        atomicAdd(&s_count, localCount);
    }
    __syncthreads();

    for (int i = tid; i < numCh * 256; i += blockDim.x) {
        const uint32_t v = s_bins[i];
        if (v > 0) atomicAdd(&outBuf[i], v);
    }
    if (tid < numCh) {
        if (s_outL[tid] > 0) atomicAdd(&outBuf[1024 + tid], s_outL[tid]);
        if (s_outR[tid] > 0) atomicAdd(&outBuf[1028 + tid], s_outR[tid]);
    }
    if (tid == 0 && s_count > 0) {
        atomicAdd(&outBuf[1032], s_count);
    }
}

__device__ __forceinline__ int colorDiffA(float4 a, float4 b)
{
    // Matches KoColorSpaceMaths differenceA: max channel difference including alpha,
    // treating two fully transparent pixels as identical.
    const int aa = min(255, max(0, int(a.w * 255.0f + 0.5f)));
    const int ba = min(255, max(0, int(b.w * 255.0f + 0.5f)));
    if (aa == 0 && ba == 0) return 0;
    const int da = abs(aa - ba);
    if (aa == 0 || ba == 0) return da;
    const int dr = abs(int(a.x * 255.0f + 0.5f) - int(b.x * 255.0f + 0.5f));
    const int dg = abs(int(a.y * 255.0f + 0.5f) - int(b.y * 255.0f + 0.5f));
    const int db = abs(int(a.z * 255.0f + 0.5f) - int(b.z * 255.0f + 0.5f));
    return max(max(dr, dg), max(db, da));
}

__global__ void floodFillMatchLabKernel(const uint8_t *raw,
                                        const uint16_t *lab,
                                        const uint8_t *opac,
                                        uint8_t *match,
                                        uint8_t *reach,
                                        GpuFloodFillLabParams p)
{
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= p.width || y >= p.height) return;
    const int idx = y * p.width + x;
    const int op = opac[idx];

    int diff;
    if (p.threshold == 1) {
        // SlowDifferencePolicy: exact bytes, or both fully transparent
        bool same = (p.refOpacity == 0 && op == 0);
        if (!same) {
            if (p.pixelSize == 4) {
                uint32_t px32, ref32;
                memcpy(&px32, raw + size_t(idx) * 4, 4);
                memcpy(&ref32, p.refRaw, 4);
                same = (px32 == ref32);
            } else {
                same = true;
                const uint8_t *px = raw + size_t(idx) * size_t(p.pixelSize);
                for (int i = 0; i < p.pixelSize; ++i) same = same && px[i] == p.refRaw[i];
            }
        }
        diff = same ? 0 : 255;
    } else if (op == 0 || p.refOpacity == 0) {
        // LcmsColorSpace::differenceA, transparent branch
        diff = int((100.0f / 255.0f) * float(abs(op - p.refOpacity)) + 0.5f);
    } else {
        // Fast FP32 Lab Euclidean distance (64x faster than FP64 on Ampere/Ada)
        // with exact FP64 fallback only within 2e-4 of an integer truncation boundary.
        const uint16_t *l = lab + size_t(idx) * 4;
        const float dLf = float(int(l[0]) - int(p.refLab[0])) * (1.0f / 655.35f);
        const float daf = float(int(l[1]) - int(p.refLab[1])) * (1.0f / 257.0f);
        const float dbf = float(int(l[2]) - int(p.refLab[2])) * (1.0f / 257.0f);
        const float dAl = float(int(l[3]) - int(p.refLab[3])) * (100.0f / 65535.0f);
        const float df = sqrtf(dLf * dLf + daf * daf + dbf * dbf + dAl * dAl);
        if (df > 255.001f) {
            diff = 255;
        } else if (fabsf(df - rintf(df)) >= 2e-4f) {
            diff = df > 255.0f ? 255 : int(df);
        } else {
            const double L1 = double(l[0]) / 655.35, L2 = double(p.refLab[0]) / 655.35;
            const double a1 = double(l[1]) / 257.0 - 128.0, a2 = double(p.refLab[1]) / 257.0 - 128.0;
            const double b1 = double(l[2]) / 257.0 - 128.0, b2 = double(p.refLab[2]) / 257.0 - 128.0;
            const double dL = fabs(L1 - L2), da = fabs(a1 - a2), db = fabs(b1 - b2);
            const double dAlpha = fabs(double(int(l[3]) - int(p.refLab[3]))) * (100.0 / 65535.0);
            const double d = pow(dL * dL + da * da + db * db + dAlpha * dAlpha, 0.5);
            diff = d > 255.0 ? 255 : int(d);
        }
    }

    // KisColorSelectionPolicies (Hard / Soft / SelectAllUntilColor*)
    int v;
    if (!p.untilColor) {
        if (p.softness == 0) {
            v = diff <= p.threshold ? 255 : 0;
        } else if (p.threshold == 0) {
            v = 0;
        } else if (diff < p.threshold) {
            v = min(255, (p.threshold - diff) * 255 * 100 / (p.threshold * p.softness));
        } else {
            v = 0;
        }
    } else {
        if (p.softness == 0) {
            v = diff > p.threshold ? 255 : 0;
        } else if (p.threshold == 0) {
            v = 255;
        } else if (diff < p.threshold) {
            v = max(0, 255 - (p.threshold - diff) * 255 * 100 / (p.threshold * p.softness));
        } else {
            v = 255;
        }
    }
    match[idx] = uint8_t(v);
    (void)reach;
}

template <int FMT>
__global__ void floodFillMatchMaskKernel(const uint8_t *src,
                                         uint8_t *match,
                                         uint8_t *reach,
                                         GpuFloodFillParams p)
{
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= p.width || y >= p.height) return;

    const int idx = y * p.width + x;
    const float4 px = loadRawPx<FMT>(src, idx);
    const float4 ref = make_float4(p.refRgba[0], p.refRgba[1], p.refRgba[2], p.refRgba[3]);
    const int diff = colorDiffA(px, ref);

    uint8_t op = 0;
    if (!p.untilColor) {
        if (p.softness == 0) {
            op = (diff <= p.threshold) ? 255 : 0;
        } else if (p.threshold > 0 && diff < p.threshold) {
            const int v = (p.threshold - diff) * 255 * 100 / (p.threshold * p.softness);
            op = uint8_t(min(255, max(0, v)));
        }
    } else {
        if (p.softness == 0) {
            op = (diff > p.threshold) ? 255 : 0;
        } else if (p.threshold == 0) {
            op = 255;
        } else if (diff > p.threshold) {
            op = 255;
        } else {
            const int v = diff * 255 * 100 / (p.threshold * p.softness);
            op = uint8_t(min(255, max(0, v)));
        }
    }

    match[idx] = op;
    reach[idx] = (x == p.seedX && y == p.seedY && op > 0) ? 1 : 0;
}

__global__ void floodFillBlockStepKernel(const uint8_t *match,
                                         uint8_t *reach,
                                         int width,
                                         int height,
                                         int *d_changed)
{
    __shared__ uint8_t s_match[34 * 34];
    __shared__ uint8_t s_reach[34 * 34];
    __shared__ int s_blockChanged;

    const int bx = blockIdx.x * 32;
    const int by = blockIdx.y * 32;
    const int tx = threadIdx.x;
    const int ty = threadIdx.y;
    const int tid = ty * 32 + tx;

    if (tid == 0) s_blockChanged = 0;

    // Cooperatively load 34x34 tile (32x32 + 1px halo)
    for (int i = tid; i < 34 * 34; i += 1024) {
        const int ly = i / 34;
        const int lx = i - ly * 34;
        const int gx = bx + lx - 1;
        const int gy = by + ly - 1;
        if (gx >= 0 && gx < width && gy >= 0 && gy < height) {
            const int gi = gy * width + gx;
            s_match[i] = match[gi];
            s_reach[i] = reach[gi];
        } else {
            s_match[i] = 0;
            s_reach[i] = 0;
        }
    }
    __syncthreads();

    const int gx = bx + tx;
    const int gy = by + ty;
    const int si = (ty + 1) * 34 + (tx + 1);
    const bool valid = (gx < width && gy < height);
    const bool canFill = valid && (s_match[si] > 0);
    bool wasReach = valid && (s_reach[si] != 0);
    bool nowReach = wasReach;

    // Local shared-memory convergence loop (propagates across entire 32x32 block in one pass!)
    for (int iter = 0; iter < 64; ++iter) {
        int localNew = 0;
        if (canFill && !nowReach) {
            if (s_reach[si - 1] | s_reach[si + 1] | s_reach[si - 34] | s_reach[si + 34]) {
                nowReach = true;
                s_reach[si] = 1;
                localNew = 1;
            }
        }
        if (!__syncthreads_or(localNew)) break;
    }

    if (valid && nowReach && !wasReach) {
        reach[gy * width + gx] = 1;
        s_blockChanged = 1;
    }
    __syncthreads();
    if (tid == 0 && s_blockChanged) {
        *d_changed = 1;
    }
}

__global__ void extractOpacityBGRA8Kernel(const uint8_t *raw, uint8_t *opacity, int count)
{
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < count) {
        opacity[i] = raw[size_t(i) * 4 + 3];
    }
}

__device__ __forceinline__ int ufFindConst(const int *parent, int i)
{
    int p = parent[i];
    while (p != i) {
        i = p;
        p = parent[i];
    }
    return i;
}

__device__ __forceinline__ int ufFindHalving(int *parent, int i)
{
    int p = parent[i];
    while (p != i) {
        const int gp = parent[p];
        if (gp != p) {
            atomicMin(&parent[i], gp);
        }
        i = gp;
        p = parent[i];
    }
    return i;
}

__device__ __forceinline__ void ufUniteGlobal(int *parent, int a, int b)
{
    // Lock-free Komura union with path halving: link larger root under smaller.
    while (true) {
        a = ufFindHalving(parent, a);
        b = ufFindHalving(parent, b);
        if (a == b) return;
        if (a < b) { const int t = a; a = b; b = t; }
        const int old = atomicMin(&parent[a], b);
        if (old == a) return;
        a = old;
    }
}

__device__ __forceinline__ int ufFindShared(const int *s_parent, int i)
{
    int p = s_parent[i];
    while (p != i) {
        i = p;
        p = s_parent[i];
    }
    return i;
}

__device__ __forceinline__ void ufUniteShared(int *s_parent, int a, int b)
{
    while (true) {
        a = ufFindShared(s_parent, a);
        b = ufFindShared(s_parent, b);
        if (a == b) return;
        if (a < b) { const int t = a; a = b; b = t; }
        const int old = atomicMin(&s_parent[a], b);
        if (old == a) return;
        a = old;
    }
}

// Pass 1: Solve exact 4-connected CCL locally in 16x16 L1 shared-memory tiles,
// with zero-cost fast paths for all-unmatched and all-matched tiles, and horizontal
// run-collapsing for boundary tiles to eliminate shared-memory atomic contention.
__global__ void ufTileLocalKernel(const uint8_t *match, int *parent, int width, int height)
{
    __shared__ uint8_t s_m[256];
    __shared__ int s_run[256];
    __shared__ int s_p[256];

    const int bx = blockIdx.x * 16;
    const int by = blockIdx.y * 16;
    const int tx = threadIdx.x;
    const int ty = threadIdx.y;
    const int tid = ty * 16 + tx;
    const int gx = bx + tx;
    const int gy = by + ty;
    const bool inBounds = (gx < width && gy < height);
    const int gi = gy * width + gx;

    const uint8_t m = inBounds ? match[gi] : 0;
    // Fast skip: no matched pixels in this 16x16 tile (no downstream kernel reads parent[] where match[] == 0)
    if (!__syncthreads_or(m != 0)) {
        return;
    }
    // Fast path: full interior 16x16 tile -> every pixel belongs to local root (0, 0)
    if (__syncthreads_and(inBounds && m != 0)) {
        parent[gi] = by * width + bx;
        return;
    }

    s_m[tid] = m;
    __syncthreads();

    int runStart = -1;
    if (m) {
        int lx = tx;
        const int rowBase = ty * 16;
        while (lx > 0 && s_m[rowBase + lx - 1]) {
            --lx;
        }
        runStart = rowBase + lx;
    }
    s_run[tid] = runStart;
    s_p[tid] = runStart;
    __syncthreads();

    // Only unite vertically at the leftmost pixel of each contiguous vertical overlap
    if (m && ty > 0 && s_m[tid - 16]) {
        if (tx == 0 || !s_m[tid - 1] || !s_m[tid - 17]) {
            ufUniteShared(s_p, runStart, s_run[tid - 16]);
        }
    }
    __syncthreads();

    if (m) {
        const int lr = ufFindShared(s_p, runStart);
        const int rx = lr & 15;
        const int ry = lr >> 4;
        parent[gi] = (by + ry) * width + (bx + rx);
    }
}

// Pass 2a: Merge across horizontal tile seams (y = 16, 32, ...), pruning
// redundant adjacent seam pairs within the same tile (run-start only).
__global__ void ufMergeHSeamsKernel(const uint8_t *match, int *parent, int width, int height)
{
    const int x = blockIdx.x * 256 + threadIdx.x;
    const int y = (blockIdx.y + 1) * 16;
    if (x >= width || y >= height) return;
    const int i = y * width + x;
    if (!match[i] || !match[i - width]) return;
    const int tx = x & 15;
    if (tx > 0 && match[i - 1] && match[i - width - 1]) return;
    ufUniteGlobal(parent, i, i - width);
}

// Pass 2b: Merge across vertical tile seams (x = 16, 32, ...), run-start only.
__global__ void ufMergeVSeamsKernel(const uint8_t *match, int *parent, int width, int height)
{
    const int x = (blockIdx.x + 1) * 16;
    const int y = blockIdx.y * 256 + threadIdx.y;
    if (x >= width || y >= height) return;
    const int i = y * width + x;
    if (!match[i] || !match[i - 1]) return;
    const int ty = y & 15;
    if (ty > 0 && match[i - width] && match[i - width - 1]) return;
    ufUniteGlobal(parent, i, i - 1);
}

__global__ void ufSeedRootKernel(const uint8_t *match, const int *parent, int seed, int *seedRoot)
{
    *seedRoot = match[seed] ? ufFindConst(parent, seed) : -2;
}

// Pass 3: Extract seed component, warp-reduce bbox (zero shared atomics, 256x
// fewer global atomics on d_bbox4), and mark active 64x64 tiles.
__global__ void ufExtractKernel(const uint8_t *match, const int *parent, const int *seedRoot,
                                uint8_t *outMask, int width, int height, int *d_bbox4,
                                uint8_t *d_activeTiles, int tileCols)
{
    const int x = blockIdx.x * 16 + threadIdx.x;
    const int y = blockIdx.y * 16 + threadIdx.y;
    const bool inBounds = (x < width && y < height);
    const int i = y * width + x;
    const uint8_t m = inBounds ? match[i] : 0;

    if (!__syncthreads_or(m != 0)) {
        if (inBounds) outMask[i] = 0;
        return;
    }

    const int sr = *seedRoot;
    uint8_t v = 0;
    if (m && sr >= 0) {
        const int p0 = parent[i];
        const int root = (p0 == sr) ? sr : ufFindConst(parent, p0);
        if (root == sr) {
            v = m;
        }
    }
    if (inBounds) {
        outMask[i] = v;
    }

    int wMinX = (v > 0) ? x : width;
    int wMinY = (v > 0) ? y : height;
    int wMaxX = (v > 0) ? x : -1;
    int wMaxY = (v > 0) ? y : -1;
    for (int offset = 16; offset > 0; offset >>= 1) {
        wMinX = min(wMinX, __shfl_down_sync(0xffffffffu, wMinX, offset));
        wMinY = min(wMinY, __shfl_down_sync(0xffffffffu, wMinY, offset));
        wMaxX = max(wMaxX, __shfl_down_sync(0xffffffffu, wMaxX, offset));
        wMaxY = max(wMaxY, __shfl_down_sync(0xffffffffu, wMaxY, offset));
    }

    __shared__ int s_minX[8], s_minY[8], s_maxX[8], s_maxY[8];
    const int tid = threadIdx.y * 16 + threadIdx.x;
    const int lane = tid & 31;
    const int warpId = tid >> 5;
    if (lane == 0) {
        s_minX[warpId] = wMinX;
        s_minY[warpId] = wMinY;
        s_maxX[warpId] = wMaxX;
        s_maxY[warpId] = wMaxY;
    }
    __syncthreads();

    if (tid == 0) {
        int bMinX = width, bMinY = height, bMaxX = -1, bMaxY = -1;
        for (int w = 0; w < 8; ++w) {
            if (s_maxX[w] >= 0) {
                if (s_minX[w] < bMinX) bMinX = s_minX[w];
                if (s_minY[w] < bMinY) bMinY = s_minY[w];
                if (s_maxX[w] > bMaxX) bMaxX = s_maxX[w];
                if (s_maxY[w] > bMaxY) bMaxY = s_maxY[w];
            }
        }
        if (bMaxX >= 0) {
            atomicMin(&d_bbox4[0], bMinX);
            atomicMin(&d_bbox4[1], bMinY);
            atomicMax(&d_bbox4[2], bMaxX);
            atomicMax(&d_bbox4[3], bMaxY);
            if (d_activeTiles) {
                const int tc = (blockIdx.x * 16) >> 6;
                const int tr = (blockIdx.y * 16) >> 6;
                d_activeTiles[tr * tileCols + tc] = 1;
            }
        }
    }
}

__global__ void maskMorphologyDiskKernel(const uint8_t *inMask,
                                         uint8_t *outMask,
                                         int fullW,
                                         int fullH,
                                         int rx,
                                         int ry,
                                         int rw,
                                         int rh,
                                         int radius,
                                         uint8_t *d_activeTiles,
                                         int tileCols)
{
    __shared__ int s_any;
    const int tid = threadIdx.y * 16 + threadIdx.x;
    if (tid == 0) s_any = 0;
    __syncthreads();

    const int lx = blockIdx.x * 16 + threadIdx.x;
    const int ly = blockIdx.y * 16 + threadIdx.y;
    if (lx < rw && ly < rh) {
        const int gx = rx + lx;
        const int gy = ry + ly;
        const int gi = gy * fullW + gx;
        const uint8_t center = inMask[gi];
        const bool isGrow = (radius > 0);
        const int R = isGrow ? radius : -radius;
        uint8_t out = center;

        // Fast interior/exterior early-out: skips the entire disk scan on ~98% of pixels
        if ((isGrow && center < 255) || (!isGrow && center > 0)) {
            const float Rf = float(R);
            const float R2 = Rf * Rf;
            for (int dx = -R; dx <= R; ++dx) {
                const int sx = gx + dx;
                const float tmp = (dx == 0) ? 0.0f : (float(abs(dx)) - 0.5f);
                const int maxDy = int(floorf(sqrtf(fmaxf(0.0f, R2 - tmp * tmp)) + 0.5f));
                if (sx < 0 || sx >= fullW) {
                    if (!isGrow) {
                        out = 0;
                        break;
                    }
                    continue;
                }
                for (int dy = -maxDy; dy <= maxDy; ++dy) {
                    const int sy = gy + dy;
                    const uint8_t sv = (sy >= 0 && sy < fullH) ? inMask[sy * fullW + sx] : 0;
                    if (isGrow) {
                        if (sv > out) out = sv;
                    } else {
                        if (sv < out) out = sv;
                    }
                }
                if ((isGrow && out == 255) || (!isGrow && out == 0)) break;
            }
        }
        outMask[gi] = out;
        if (out > 0) s_any = 1;
    }
    __syncthreads();

    if (tid == 0 && s_any && d_activeTiles) {
        const int bx0 = rx + blockIdx.x * 16;
        const int by0 = ry + blockIdx.y * 16;
        const int bx1 = min(rx + rw - 1, bx0 + 15);
        const int by1 = min(ry + rh - 1, by0 + 15);
        for (int tr = (by0 >> 6); tr <= (by1 >> 6); ++tr) {
            for (int tc = (bx0 >> 6); tc <= (bx1 >> 6); ++tc) {
                d_activeTiles[tr * tileCols + tc] = 1;
            }
        }
    }
}

__global__ void maskFeather1DKernel(const uint8_t *inMask,
                                    uint8_t *outMask,
                                    int fullW,
                                    int fullH,
                                    int rx,
                                    int ry,
                                    int rw,
                                    int rh,
                                    const float *weights,
                                    int radius,
                                    int horizontal,
                                    uint8_t *d_activeTiles,
                                    int tileCols)
{
    __shared__ int s_any;
    const int tid = threadIdx.y * 16 + threadIdx.x;
    if (tid == 0) s_any = 0;
    __syncthreads();

    const int lx = blockIdx.x * 16 + threadIdx.x;
    const int ly = blockIdx.y * 16 + threadIdx.y;
    if (lx < rw && ly < rh) {
        const int gx = rx + lx;
        const int gy = ry + ly;
        float acc = 0.0f;
        if (horizontal) {
            const uint8_t *rowPtr = inMask + gy * fullW;
            for (int d = -radius; d <= radius; ++d) {
                const int sx = min(fullW - 1, max(0, gx + d));
                acc += float(rowPtr[sx]) * weights[d + radius];
            }
        } else {
            for (int d = -radius; d <= radius; ++d) {
                const int sy = min(fullH - 1, max(0, gy + d));
                acc += float(inMask[sy * fullW + gx]) * weights[d + radius];
            }
        }
        const uint8_t out = uint8_t(min(255, max(0, int(acc + 0.5f))));
        outMask[gy * fullW + gx] = out;
        if (out > 0) s_any = 1;
    }
    __syncthreads();

    if (tid == 0 && s_any && d_activeTiles && !horizontal) {
        const int bx0 = rx + blockIdx.x * 16;
        const int by0 = ry + blockIdx.y * 16;
        const int bx1 = min(rx + rw - 1, bx0 + 15);
        const int by1 = min(ry + rh - 1, by0 + 15);
        for (int tr = (by0 >> 6); tr <= (by1 >> 6); ++tr) {
            for (int tc = (bx0 >> 6); tc <= (bx1 >> 6); ++tc) {
                d_activeTiles[tr * tileCols + tc] = 1;
            }
        }
    }
}

__global__ void floodFillFinalizeMaskKernel(const uint8_t *match,
                                            const uint8_t *reach,
                                            uint8_t *outMask,
                                            int width,
                                            int height,
                                            int *d_bbox4)
{
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height) return;

    const int idx = y * width + x;
    const uint8_t v = reach[idx] ? match[idx] : 0;
    outMask[idx] = v;
    if (v > 0) {
        atomicMin(&d_bbox4[0], x);
        atomicMin(&d_bbox4[1], y);
        atomicMax(&d_bbox4[2], x);
        atomicMax(&d_bbox4[3], y);
    }
}

template <int FMT>
__device__ __forceinline__ void floodFillCompositePixel(uint8_t *dst,
                                                        int idx,
                                                        uint8_t m,
                                                        float4 fillC,
                                                        float opacity,
                                                        int copyMode,
                                                        int channelMask)
{
    if (m == 0) return;

    const float w = (float(m) * (1.0f / 255.0f)) * opacity;
    float4 d = loadRawPx<FMT>(dst, idx);
    const bool allChannels = channelMask == 0x0F;
    const bool locked = (channelMask & 8) == 0;
    // KoCompositeOpBase: with some channels disabled, a transparent
    // destination is cleared first
    if (!allChannels && d.w <= 0.0f) d = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
    float4 out = d;

    if (copyMode) {                                   // KoCompositeOpCopy2 (src alpha = fill alpha)
        const float sa = clamp01f(fillC.w);
        const float da = clamp01f(d.w);
        const float op = clamp01f(w);
        float newA = da;
        if (op >= 0.9999f) {
            if (!locked || sa > 0.0f) {
                out.x = fillC.x; out.y = fillC.y; out.z = fillC.z;
            }
            newA = sa;
        } else if (!locked || sa > 0.0f) {
            newA = da + (sa - da) * op;
            if (newA > 0.0f) {
                const float inv = 1.0f / newA;
                out.x = (d.x * da + (fillC.x * sa - d.x * da) * op) * inv;
                out.y = (d.y * da + (fillC.y * sa - d.y * da) * op) * inv;
                out.z = (d.z * da + (fillC.z * sa - d.z * da) * op) * inv;
            }
        }
        if (!locked) out.w = newA;
    } else {                                          // Over
        const float sa = clamp01f(fillC.w * w);
        if (sa <= 0.0f) return;
        const float da = clamp01f(d.w);
        if (locked) {
            if (da > 0.0f) {                          // colour only, alpha kept
                out.x = d.x + (fillC.x - d.x) * sa;
                out.y = d.y + (fillC.y - d.y) * sa;
                out.z = d.z + (fillC.z - d.z) * sa;
            }
        } else {
            const float outA = sa + da * (1.0f - sa);
            if (outA > 1e-6f) {
                const float invOutA = 1.0f / outA;
                const float dKeep = da * (1.0f - sa);
                out.x = (fillC.x * sa + d.x * dKeep) * invOutA;
                out.y = (fillC.y * sa + d.y * dKeep) * invOutA;
                out.z = (fillC.z * sa + d.z * dKeep) * invOutA;
            }
            out.w = outA;
        }
    }
    // disabled colour channels keep the destination's value
    if (!(channelMask & 1)) out.x = d.x;
    if (!(channelMask & 2)) out.y = d.y;
    if (!(channelMask & 4)) out.z = d.z;
    storeRawPx<FMT>(dst, idx, out);
}

template <int FMT>
__global__ void floodFillCompositeColorKernel(uint8_t *dst,
                                              const uint8_t *mask,
                                              int count,
                                              float4 fillC,
                                              float opacity,
                                              int copyMode,
                                              int channelMask)
{
    const int idx = blockIdx.x * blockDim.x + threadIdx.x;
    if (idx >= count) return;
    floodFillCompositePixel<FMT>(dst, idx, mask[idx], fillC, opacity, copyMode, channelMask);
}

template <int FMT>
__global__ void floodFillCompositeColor2DKernel(uint8_t *dst,
                                                const uint8_t *fullMask,
                                                int fullW,
                                                int ex,
                                                int ey,
                                                int ew,
                                                int eh,
                                                float4 fillC,
                                                float opacity,
                                                int copyMode,
                                                int channelMask)
{
    const int lx = blockIdx.x * blockDim.x + threadIdx.x;
    const int ly = blockIdx.y * blockDim.y + threadIdx.y;
    if (lx >= ew || ly >= eh) return;
    const uint8_t m = fullMask[(ey + ly) * fullW + (ex + lx)];
    floodFillCompositePixel<FMT>(dst, ly * ew + lx, m, fillC, opacity, copyMode, channelMask);
}

} // namespace

void launchProjectiveTransform(cudaTextureObject_t srcPremulTex,
                               uint8_t *d_dst,
                               const ProjectiveTransformParams &params,
                               cudaStream_t stream,
                               uint8_t *d_activeTiles,
                               int tileCols)
{
    if (params.dstW <= 0 || params.dstH <= 0) return;
    if (d_activeTiles && tileCols > 0) {
        const int tileRows = (params.dstH + 63) / 64;
        cudaMemsetAsync(d_activeTiles, 0, size_t(tileCols) * size_t(tileRows), stream);
    }
    const dim3 block(16, 16, 1);
    const dim3 grid((params.dstW + 15) / 16, (params.dstH + 15) / 16, 1);
    switch (params.colorFmt) {
    case FmtBGRA8:    projectiveTransformKernel<FmtBGRA8><<<grid, block, 0, stream>>>(srcPremulTex, d_dst, params, d_activeTiles, tileCols); break;
    case FmtBGRA16:   projectiveTransformKernel<FmtBGRA16><<<grid, block, 0, stream>>>(srcPremulTex, d_dst, params, d_activeTiles, tileCols); break;
    case FmtRGBA16F:  projectiveTransformKernel<FmtRGBA16F><<<grid, block, 0, stream>>>(srcPremulTex, d_dst, params, d_activeTiles, tileCols); break;
    case FmtRGBA32F:  projectiveTransformKernel<FmtRGBA32F><<<grid, block, 0, stream>>>(srcPremulTex, d_dst, params, d_activeTiles, tileCols); break;
    case FmtAlpha8Op: projectiveTransformKernel<FmtAlpha8Op><<<grid, block, 0, stream>>>(srcPremulTex, d_dst, params, d_activeTiles, tileCols); break;
    default: break;
    }
}

void launchProjectiveTransformMacroTiles(cudaTextureObject_t srcPremulTex,
                                         const GpuMacroTileTransformJob *d_jobs,
                                         int numJobs,
                                         const ProjectiveTransformParams &params,
                                         cudaStream_t stream)
{
    if (numJobs <= 0 || !d_jobs) return;
    const dim3 block(16, 16, 1);
    const dim3 grid(16, 16, numJobs); // 16x16 blocks of 16x16 = 256x256 macro-tile
    switch (params.colorFmt) {
    case FmtBGRA8:    projectiveTransformMacroTilesKernel<FmtBGRA8><<<grid, block, 0, stream>>>(srcPremulTex, d_jobs, params); break;
    case FmtBGRA16:   projectiveTransformMacroTilesKernel<FmtBGRA16><<<grid, block, 0, stream>>>(srcPremulTex, d_jobs, params); break;
    case FmtRGBA16F:  projectiveTransformMacroTilesKernel<FmtRGBA16F><<<grid, block, 0, stream>>>(srcPremulTex, d_jobs, params); break;
    case FmtRGBA32F:  projectiveTransformMacroTilesKernel<FmtRGBA32F><<<grid, block, 0, stream>>>(srcPremulTex, d_jobs, params); break;
    case FmtAlpha8Op: projectiveTransformMacroTilesKernel<FmtAlpha8Op><<<grid, block, 0, stream>>>(srcPremulTex, d_jobs, params); break;
    default: break;
    }
}

void launchProjectiveTransformRaw(const uint8_t *d_srcRaw,
                                  uint8_t *d_dst,
                                  const ProjectiveTransformParams &params,
                                  cudaStream_t stream)
{
    if (params.dstW <= 0 || params.dstH <= 0) return;
    const dim3 block(16, 16, 1);
    const dim3 grid((params.dstW + 15) / 16, (params.dstH + 15) / 16, 1);
    switch (params.colorFmt) {
    case FmtBGRA8:    projectiveTransformRawKernel<FmtBGRA8><<<grid, block, 0, stream>>>(d_srcRaw, d_dst, params); break;
    case FmtBGRA16:   projectiveTransformRawKernel<FmtBGRA16><<<grid, block, 0, stream>>>(d_srcRaw, d_dst, params); break;
    case FmtRGBA16F:  projectiveTransformRawKernel<FmtRGBA16F><<<grid, block, 0, stream>>>(d_srcRaw, d_dst, params); break;
    case FmtRGBA32F:  projectiveTransformRawKernel<FmtRGBA32F><<<grid, block, 0, stream>>>(d_srcRaw, d_dst, params); break;
    case FmtAlpha8Op: projectiveTransformRawKernel<FmtAlpha8Op><<<grid, block, 0, stream>>>(d_srcRaw, d_dst, params); break;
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
    case FmtBGRA8:    unpackToPremulKernel<FmtBGRA8><<<blocks, threads, 0, stream>>>(d_src, d_dstPremul, count); break;
    case FmtBGRA16:   unpackToPremulKernel<FmtBGRA16><<<blocks, threads, 0, stream>>>(d_src, d_dstPremul, count); break;
    case FmtRGBA16F:  unpackToPremulKernel<FmtRGBA16F><<<blocks, threads, 0, stream>>>(d_src, d_dstPremul, count); break;
    case FmtRGBA32F:  unpackToPremulKernel<FmtRGBA32F><<<blocks, threads, 0, stream>>>(d_src, d_dstPremul, count); break;
    case FmtAlpha8Op: unpackToPremulKernel<FmtAlpha8Op><<<blocks, threads, 0, stream>>>(d_src, d_dstPremul, count); break;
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
    case FmtBGRA8:    packFromPremulKernel<FmtBGRA8><<<blocks, threads, 0, stream>>>(d_srcPremul, d_origDst, d_dst, count, channelMask); break;
    case FmtBGRA16:   packFromPremulKernel<FmtBGRA16><<<blocks, threads, 0, stream>>>(d_srcPremul, d_origDst, d_dst, count, channelMask); break;
    case FmtRGBA16F:  packFromPremulKernel<FmtRGBA16F><<<blocks, threads, 0, stream>>>(d_srcPremul, d_origDst, d_dst, count, channelMask); break;
    case FmtRGBA32F:  packFromPremulKernel<FmtRGBA32F><<<blocks, threads, 0, stream>>>(d_srcPremul, d_origDst, d_dst, count, channelMask); break;
    case FmtAlpha8Op: packFromPremulKernel<FmtAlpha8Op><<<blocks, threads, 0, stream>>>(d_srcPremul, d_origDst, d_dst, count, channelMask); break;
    default: break;
    }
}

__global__ void alpha8ColorFilterKernel(uint8_t *__restrict__ pixels,
                                        int count,
                                        GpuColorFilterParams p)
{
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= count) return;
    float v = float(pixels[i]) * (1.0f / 255.0f);
    if (p.op == ColorFilterInvert) {
        v = 1.0f - v;
    } else if (p.op == ColorFilterThreshold) {
        v = (v >= p.p0) ? 1.0f : 0.0f;
    } else if (p.op == ColorFilterPosterize) {
        const float steps = fmaxf(2.0f, p.p0);
        v = floorf(v * (steps - 1.0f) + 0.5f) / (steps - 1.0f);
    }
    pixels[i] = static_cast<uint8_t>(__float2uint_rn(clamp01f(v) * 255.0f));
}

void launchColorFilter(uint8_t *d_pixels,
                       int count,
                       const GpuColorFilterParams &params,
                       cudaStream_t stream)
{
    if (count <= 0) return;
    const int threads = 256;
    const int blocks = (count + threads - 1) / threads;
    switch (params.colorFmt) {
    case FmtBGRA8:    colorFilterKernel<FmtBGRA8><<<blocks, threads, 0, stream>>>(d_pixels, count, params); break;
    case FmtBGRA16:   colorFilterKernel<FmtBGRA16><<<blocks, threads, 0, stream>>>(d_pixels, count, params); break;
    case FmtRGBA16F:  colorFilterKernel<FmtRGBA16F><<<blocks, threads, 0, stream>>>(d_pixels, count, params); break;
    case FmtRGBA32F:  colorFilterKernel<FmtRGBA32F><<<blocks, threads, 0, stream>>>(d_pixels, count, params); break;
    case FmtAlpha8Op: alpha8ColorFilterKernel<<<blocks, threads, 0, stream>>>(d_pixels, count, params); break;
    default: break;
    }
}

void launchMotionBlur(const float4 *d_srcPremul,
                      float4 *d_dstPremul,
                      int srcW,
                      int srcH,
                      int dstW,
                      int dstH,
                      int offX,
                      int offY,
                      float dxStep,
                      float dyStep,
                      int numSamples,
                      cudaStream_t stream)
{
    if (dstW <= 0 || dstH <= 0 || numSamples <= 0) return;
    const dim3 block(16, 16, 1);
    const dim3 grid((dstW + 15) / 16, (dstH + 15) / 16, 1);
    motionBlurKernel<<<grid, block, 0, stream>>>(
        d_srcPremul, d_dstPremul, srcW, srcH, dstW, dstH, offX, offY, dxStep, dyStep, numSamples);
}

void launchChannelLutFilter(uint8_t *d_pixels,
                            int count,
                            int colorFmt,
                            const float *d_lutRGBA4x256,
                            cudaStream_t stream)
{
    if (count <= 0) return;
    const int threads = 256;
    const int blocks = (count + threads - 1) / threads;
    switch (colorFmt) {
    case FmtBGRA8:   channelLutFilterKernel<FmtBGRA8><<<blocks, threads, 0, stream>>>(d_pixels, count, d_lutRGBA4x256); break;
    case FmtBGRA16:  channelLutFilterKernel<FmtBGRA16><<<blocks, threads, 0, stream>>>(d_pixels, count, d_lutRGBA4x256); break;
    case FmtRGBA16F: channelLutFilterKernel<FmtRGBA16F><<<blocks, threads, 0, stream>>>(d_pixels, count, d_lutRGBA4x256); break;
    case FmtRGBA32F: channelLutFilterKernel<FmtRGBA32F><<<blocks, threads, 0, stream>>>(d_pixels, count, d_lutRGBA4x256); break;
    default: break;
    }
}

void launchWarpTransform(cudaTextureObject_t srcPremulTex,
                         uint8_t *d_dst,
                         const GpuWarpParams &params,
                         cudaStream_t stream,
                         uint8_t *d_activeTiles,
                         int tileCols)
{
    if (params.dstW <= 0 || params.dstH <= 0 || params.numPoints <= 0) return;
    if (d_activeTiles && tileCols > 0) {
        const int tileRows = (params.dstH + 63) / 64;
        cudaMemsetAsync(d_activeTiles, 0, size_t(tileCols) * size_t(tileRows), stream);
    }
    const dim3 block(16, 16, 1);
    const dim3 grid((params.dstW + 15) / 16, (params.dstH + 15) / 16, 1);
    switch (params.colorFmt) {
    case FmtBGRA8:    warpTransformKernel<FmtBGRA8><<<grid, block, 0, stream>>>(srcPremulTex, d_dst, params, d_activeTiles, tileCols); break;
    case FmtBGRA16:   warpTransformKernel<FmtBGRA16><<<grid, block, 0, stream>>>(srcPremulTex, d_dst, params, d_activeTiles, tileCols); break;
    case FmtRGBA16F:  warpTransformKernel<FmtRGBA16F><<<grid, block, 0, stream>>>(srcPremulTex, d_dst, params, d_activeTiles, tileCols); break;
    case FmtRGBA32F:  warpTransformKernel<FmtRGBA32F><<<grid, block, 0, stream>>>(srcPremulTex, d_dst, params, d_activeTiles, tileCols); break;
    case FmtAlpha8Op: warpTransformKernel<FmtAlpha8Op><<<grid, block, 0, stream>>>(srcPremulTex, d_dst, params, d_activeTiles, tileCols); break;
    default: break;
    }
}

void launchWarpTransformMacroTiles(cudaTextureObject_t srcPremulTex,
                                   const GpuMacroTileTransformJob *d_jobs,
                                   int numJobs,
                                   const GpuWarpParams &params,
                                   cudaStream_t stream)
{
    if (numJobs <= 0 || !d_jobs || params.numPoints <= 0) return;
    const dim3 block(16, 16, 1);
    const dim3 grid(16, 16, numJobs);
    switch (params.colorFmt) {
    case FmtBGRA8:    warpTransformMacroTilesKernel<FmtBGRA8><<<grid, block, 0, stream>>>(srcPremulTex, d_jobs, params); break;
    case FmtBGRA16:   warpTransformMacroTilesKernel<FmtBGRA16><<<grid, block, 0, stream>>>(srcPremulTex, d_jobs, params); break;
    case FmtRGBA16F:  warpTransformMacroTilesKernel<FmtRGBA16F><<<grid, block, 0, stream>>>(srcPremulTex, d_jobs, params); break;
    case FmtRGBA32F:  warpTransformMacroTilesKernel<FmtRGBA32F><<<grid, block, 0, stream>>>(srcPremulTex, d_jobs, params); break;
    case FmtAlpha8Op: warpTransformMacroTilesKernel<FmtAlpha8Op><<<grid, block, 0, stream>>>(srcPremulTex, d_jobs, params); break;
    default: break;
    }
}

void launchConvolution2D(const float4 *d_srcPremul,
                         float4 *d_dstPremul,
                         int srcW,
                         int srcH,
                         int dstW,
                         int dstH,
                         int kW,
                         int kH,
                         const float *d_kernel,
                         float invFactor,
                         float offset,
                         cudaStream_t stream)
{
    if (dstW <= 0 || dstH <= 0 || kW <= 0 || kH <= 0) return;
    const dim3 block(16, 16, 1);
    const dim3 grid((dstW + 15) / 16, (dstH + 15) / 16, 1);
    convolution2DKernel<<<grid, block, 0, stream>>>(
        d_srcPremul, d_dstPremul, srcW, srcH, dstW, dstH, kW, kH, d_kernel, invFactor, offset);
}

void launchPixelize(const uint8_t *d_src,
                    uint8_t *d_dst,
                    int srcOriginX,
                    int srcOriginY,
                    int srcW,
                    int srcH,
                    int dstOriginX,
                    int dstOriginY,
                    int dstW,
                    int dstH,
                    int cellW,
                    int cellH,
                    int colorFmt,
                    cudaStream_t stream)
{
    if (dstW <= 0 || dstH <= 0 || cellW <= 0 || cellH <= 0) return;
    const dim3 block(16, 16, 1);
    const dim3 grid((dstW + 15) / 16, (dstH + 15) / 16, 1);
    switch (colorFmt) {
    case FmtBGRA8:   pixelizeKernel<FmtBGRA8><<<grid, block, 0, stream>>>(d_src, d_dst, srcOriginX, srcOriginY, srcW, srcH, dstOriginX, dstOriginY, dstW, dstH, cellW, cellH); break;
    case FmtBGRA16:  pixelizeKernel<FmtBGRA16><<<grid, block, 0, stream>>>(d_src, d_dst, srcOriginX, srcOriginY, srcW, srcH, dstOriginX, dstOriginY, dstW, dstH, cellW, cellH); break;
    case FmtRGBA16F: pixelizeKernel<FmtRGBA16F><<<grid, block, 0, stream>>>(d_src, d_dst, srcOriginX, srcOriginY, srcW, srcH, dstOriginX, dstOriginY, dstW, dstH, cellW, cellH); break;
    case FmtRGBA32F: pixelizeKernel<FmtRGBA32F><<<grid, block, 0, stream>>>(d_src, d_dst, srcOriginX, srcOriginY, srcW, srcH, dstOriginX, dstOriginY, dstW, dstH, cellW, cellH); break;
    default: break;
    }
}

void launchLightnessLutFilter(uint8_t *d_pixels,
                              int count,
                              int colorFmt,
                              const float *d_lut256,
                              cudaStream_t stream)
{
    if (count <= 0) return;
    const int threads = 256;
    const int blocks = (count + threads - 1) / threads;
    switch (colorFmt) {
    case FmtBGRA8:   lightnessLutFilterKernel<FmtBGRA8><<<blocks, threads, 0, stream>>>(d_pixels, count, d_lut256); break;
    case FmtBGRA16:  lightnessLutFilterKernel<FmtBGRA16><<<blocks, threads, 0, stream>>>(d_pixels, count, d_lut256); break;
    case FmtRGBA16F: lightnessLutFilterKernel<FmtRGBA16F><<<blocks, threads, 0, stream>>>(d_pixels, count, d_lut256); break;
    case FmtRGBA32F: lightnessLutFilterKernel<FmtRGBA32F><<<blocks, threads, 0, stream>>>(d_pixels, count, d_lut256); break;
    default: break;
    }
}

void launchGradientMap(uint8_t *d_pixels,
                       int count,
                       int colorFmt,
                       const float4 *d_gradLut256,
                       float lumaR,
                       float lumaG,
                       float lumaB,
                       int nearest,
                       cudaStream_t stream)
{
    if (count <= 0) return;
    const int threads = 256;
    const int blocks = (count + threads - 1) / threads;
    switch (colorFmt) {
    case FmtBGRA8:   gradientMapKernel<FmtBGRA8><<<blocks, threads, 0, stream>>>(d_pixels, count, d_gradLut256, lumaR, lumaG, lumaB, nearest); break;
    case FmtBGRA16:  gradientMapKernel<FmtBGRA16><<<blocks, threads, 0, stream>>>(d_pixels, count, d_gradLut256, lumaR, lumaG, lumaB, nearest); break;
    case FmtRGBA16F: gradientMapKernel<FmtRGBA16F><<<blocks, threads, 0, stream>>>(d_pixels, count, d_gradLut256, lumaR, lumaG, lumaB, nearest); break;
    case FmtRGBA32F: gradientMapKernel<FmtRGBA32F><<<blocks, threads, 0, stream>>>(d_pixels, count, d_gradLut256, lumaR, lumaG, lumaB, nearest); break;
    default: break;
    }
}

void launchGradientFill(uint8_t *d_dst,
                        const float4 *d_gradLut1024,
                        const GpuGradientFillParams &params,
                        cudaStream_t stream)
{
    if (params.width <= 0 || params.height <= 0) return;
    const dim3 block(16, 16, 1);
    const dim3 grid((params.width + 15) / 16, (params.height + 15) / 16, 1);
    switch (params.colorFmt) {
    case FmtBGRA8:   gradientFillKernel<FmtBGRA8><<<grid, block, 0, stream>>>(d_dst, d_gradLut1024, params); break;
    case FmtBGRA16:  gradientFillKernel<FmtBGRA16><<<grid, block, 0, stream>>>(d_dst, d_gradLut1024, params); break;
    case FmtRGBA16F: gradientFillKernel<FmtRGBA16F><<<grid, block, 0, stream>>>(d_dst, d_gradLut1024, params); break;
    case FmtRGBA32F: gradientFillKernel<FmtRGBA32F><<<grid, block, 0, stream>>>(d_dst, d_gradLut1024, params); break;
    default: break;
    }
}

void launchRandomNoise(uint8_t *d_pixels,
                       const GpuRandomNoiseParams &params,
                       cudaStream_t stream)
{
    if (params.width <= 0 || params.height <= 0) return;
    const dim3 block(16, 16, 1);
    const dim3 grid((params.width + 15) / 16, (params.height + 15) / 16, 1);
    switch (params.colorFmt) {
    case FmtBGRA8:   randomNoiseKernel<FmtBGRA8><<<grid, block, 0, stream>>>(d_pixels, params); break;
    case FmtBGRA16:  randomNoiseKernel<FmtBGRA16><<<grid, block, 0, stream>>>(d_pixels, params); break;
    case FmtRGBA16F: randomNoiseKernel<FmtRGBA16F><<<grid, block, 0, stream>>>(d_pixels, params); break;
    case FmtRGBA32F: randomNoiseKernel<FmtRGBA32F><<<grid, block, 0, stream>>>(d_pixels, params); break;
    default: break;
    }
}

void launchWaveFilter(const float4 *d_srcPremul,
                      uint8_t *d_dst,
                      const GpuWaveParams &params,
                      cudaStream_t stream)
{
    if (params.dstW <= 0 || params.dstH <= 0) return;
    const dim3 block(16, 16, 1);
    const dim3 grid((params.dstW + 15) / 16, (params.dstH + 15) / 16, 1);
    switch (params.colorFmt) {
    case FmtBGRA8:   waveFilterKernel<FmtBGRA8><<<grid, block, 0, stream>>>(d_srcPremul, d_dst, params); break;
    case FmtBGRA16:  waveFilterKernel<FmtBGRA16><<<grid, block, 0, stream>>>(d_srcPremul, d_dst, params); break;
    case FmtRGBA16F: waveFilterKernel<FmtRGBA16F><<<grid, block, 0, stream>>>(d_srcPremul, d_dst, params); break;
    case FmtRGBA32F: waveFilterKernel<FmtRGBA32F><<<grid, block, 0, stream>>>(d_srcPremul, d_dst, params); break;
    default: break;
    }
}

void launchOilPaint(const uint8_t *d_src,
                    uint8_t *d_dst,
                    const GpuOilPaintParams &params,
                    cudaStream_t stream)
{
    if (params.dstW <= 0 || params.dstH <= 0 || params.radius < 1 || params.radius > 7) return;
    const dim3 block(16, 16, 1);
    const dim3 grid((params.dstW + 15) / 16, (params.dstH + 15) / 16, 1);
    switch (params.colorFmt) {
    case FmtBGRA8:   oilPaintKernel<FmtBGRA8><<<grid, block, 0, stream>>>(d_src, d_dst, params); break;
    case FmtBGRA16:  oilPaintKernel<FmtBGRA16><<<grid, block, 0, stream>>>(d_src, d_dst, params); break;
    case FmtRGBA16F: oilPaintKernel<FmtRGBA16F><<<grid, block, 0, stream>>>(d_src, d_dst, params); break;
    case FmtRGBA32F: oilPaintKernel<FmtRGBA32F><<<grid, block, 0, stream>>>(d_src, d_dst, params); break;
    default: break;
    }
}

void launchHistogram(const uint8_t *d_pixels,
                     int count,
                     uint32_t *d_outBuf,
                     const GpuHistogramParams &params,
                     cudaStream_t stream)
{
    if (count <= 0) return;
    cudaMemsetAsync(d_outBuf, 0, 1033 * sizeof(uint32_t), stream);
    const int threads = 256;
    const int blocks = min(1024, (count + threads - 1) / threads);
    switch (params.colorFmt) {
    case FmtBGRA8:   histogramKernel<FmtBGRA8><<<blocks, threads, 0, stream>>>(d_pixels, count, d_outBuf, params); break;
    case FmtBGRA16:  histogramKernel<FmtBGRA16><<<blocks, threads, 0, stream>>>(d_pixels, count, d_outBuf, params); break;
    case FmtRGBA16F: histogramKernel<FmtRGBA16F><<<blocks, threads, 0, stream>>>(d_pixels, count, d_outBuf, params); break;
    case FmtRGBA32F: histogramKernel<FmtRGBA32F><<<blocks, threads, 0, stream>>>(d_pixels, count, d_outBuf, params); break;
    default: break;
    }
}

void launchExtractOpacityBGRA8(const uint8_t *d_raw,
                               uint8_t *d_opacity,
                               int count,
                               cudaStream_t stream)
{
    if (count <= 0) return;
    extractOpacityBGRA8Kernel<<<(count + 255) / 256, 256, 0, stream>>>(d_raw, d_opacity, count);
}

void launchFloodFillUnionFind(const uint8_t *d_match,
                              int *d_parent,
                              uint8_t *d_outMask,
                              int width,
                              int height,
                              int seedIndex,
                              int *d_seedRoot,
                              int *d_bbox4,
                              cudaStream_t stream,
                              uint8_t *d_activeTiles)
{
    if (width <= 0 || height <= 0) return;
    const dim3 block(16, 16, 1);
    const dim3 grid((width + 15) / 16, (height + 15) / 16, 1);
    const int tileCols = (width + 63) / 64;
    const int tileRows = (height + 63) / 64;
    if (d_activeTiles) {
        cudaMemsetAsync(d_activeTiles, 0, size_t(tileCols) * size_t(tileRows), stream);
    }
    ufTileLocalKernel<<<grid, block, 0, stream>>>(d_match, d_parent, width, height);
    const int numHSeams = (height - 1) / 16;
    if (numHSeams > 0) {
        ufMergeHSeamsKernel<<<dim3((width + 255) / 256, numHSeams, 1), 256, 0, stream>>>(d_match, d_parent, width, height);
    }
    const int numVSeams = (width - 1) / 16;
    if (numVSeams > 0) {
        ufMergeVSeamsKernel<<<dim3(numVSeams, (height + 255) / 256, 1), dim3(1, 256, 1), 0, stream>>>(d_match, d_parent, width, height);
    }
    ufSeedRootKernel<<<1, 1, 0, stream>>>(d_match, d_parent, seedIndex, d_seedRoot);
    ufExtractKernel<<<grid, block, 0, stream>>>(d_match, d_parent, d_seedRoot, d_outMask, width, height, d_bbox4, d_activeTiles, tileCols);
}

void launchMaskMorphologyDisk(const uint8_t *d_inMask,
                              uint8_t *d_outMask,
                              int fullW,
                              int fullH,
                              int rx,
                              int ry,
                              int rw,
                              int rh,
                              int radius,
                              uint8_t *d_activeTiles,
                              cudaStream_t stream)
{
    if (rw <= 0 || rh <= 0 || radius == 0) return;
    const int tileCols = (fullW + 63) / 64;
    const int tileRows = (fullH + 63) / 64;
    if (d_activeTiles) {
        cudaMemsetAsync(d_activeTiles, 0, size_t(tileCols) * size_t(tileRows), stream);
    }
    const dim3 block(16, 16, 1);
    const dim3 grid((rw + 15) / 16, (rh + 15) / 16, 1);
    maskMorphologyDiskKernel<<<grid, block, 0, stream>>>(
        d_inMask, d_outMask, fullW, fullH, rx, ry, rw, rh, radius, d_activeTiles, tileCols);
}

void launchMaskFeatherSeparable(const uint8_t *d_inMask,
                                uint8_t *d_tmpMask,
                                uint8_t *d_outMask,
                                int fullW,
                                int fullH,
                                int rx,
                                int ry,
                                int rw,
                                int rh,
                                const float *d_weights,
                                int radius,
                                uint8_t *d_activeTiles,
                                cudaStream_t stream)
{
    if (rw <= 0 || rh <= 0 || radius <= 0) return;
    const int tileCols = (fullW + 63) / 64;
    const int tileRows = (fullH + 63) / 64;
    if (d_activeTiles) {
        cudaMemsetAsync(d_activeTiles, 0, size_t(tileCols) * size_t(tileRows), stream);
    }
    const dim3 block(16, 16, 1);
    const dim3 grid((rw + 15) / 16, (rh + 15) / 16, 1);
    maskFeather1DKernel<<<grid, block, 0, stream>>>(
        d_inMask, d_tmpMask, fullW, fullH, rx, ry, rw, rh, d_weights, radius, 1, nullptr, tileCols);
    maskFeather1DKernel<<<grid, block, 0, stream>>>(
        d_tmpMask, d_outMask, fullW, fullH, rx, ry, rw, rh, d_weights, radius, 0, d_activeTiles, tileCols);
}

void launchFloodFillMatchLab(const uint8_t *d_raw,
                             const uint16_t *d_lab,
                             const uint8_t *d_opacity,
                             uint8_t *d_match,
                             uint8_t *d_reach,
                             const GpuFloodFillLabParams &params,
                             cudaStream_t stream)
{
    const dim3 block(16, 16, 1);
    const dim3 grid((params.width + 15) / 16, (params.height + 15) / 16, 1);
    floodFillMatchLabKernel<<<grid, block, 0, stream>>>(d_raw, d_lab, d_opacity, d_match, d_reach, params);
}

void launchFloodFillMatchMask(const uint8_t *d_src,
                              uint8_t *d_match,
                              uint8_t *d_reach,
                              const GpuFloodFillParams &params,
                              cudaStream_t stream)
{
    if (params.width <= 0 || params.height <= 0) return;
    const dim3 block(16, 16, 1);
    const dim3 grid((params.width + 15) / 16, (params.height + 15) / 16, 1);
    switch (params.colorFmt) {
    case FmtBGRA8:   floodFillMatchMaskKernel<FmtBGRA8><<<grid, block, 0, stream>>>(d_src, d_match, d_reach, params); break;
    case FmtBGRA16:  floodFillMatchMaskKernel<FmtBGRA16><<<grid, block, 0, stream>>>(d_src, d_match, d_reach, params); break;
    case FmtRGBA16F: floodFillMatchMaskKernel<FmtRGBA16F><<<grid, block, 0, stream>>>(d_src, d_match, d_reach, params); break;
    case FmtRGBA32F: floodFillMatchMaskKernel<FmtRGBA32F><<<grid, block, 0, stream>>>(d_src, d_match, d_reach, params); break;
    default: break;
    }
}

void launchFloodFillBlockStep(const uint8_t *d_match,
                              uint8_t *d_reach,
                              int width,
                              int height,
                              int *d_changed,
                              cudaStream_t stream)
{
    if (width <= 0 || height <= 0) return;
    const dim3 block(32, 32, 1);
    const dim3 grid((width + 31) / 32, (height + 31) / 32, 1);
    floodFillBlockStepKernel<<<grid, block, 0, stream>>>(d_match, d_reach, width, height, d_changed);
}

void launchFloodFillFinalizeMask(const uint8_t *d_match,
                                 const uint8_t *d_reach,
                                 uint8_t *d_outMask,
                                 int width,
                                 int height,
                                 int *d_bbox4,
                                 cudaStream_t stream)
{
    if (width <= 0 || height <= 0) return;
    const dim3 block(16, 16, 1);
    const dim3 grid((width + 15) / 16, (height + 15) / 16, 1);
    floodFillFinalizeMaskKernel<<<grid, block, 0, stream>>>(d_match, d_reach, d_outMask, width, height, d_bbox4);
}

void launchFloodFillCompositeColor(uint8_t *d_dst,
                                   const uint8_t *d_mask,
                                   int count,
                                   int colorFmt,
                                   const float fillRgba[4],
                                   float opacity,
                                   int copyMode,
                                   cudaStream_t stream,
                                   int channelMask)
{
    if (count <= 0) return;
    const int threads = 256;
    const int blocks = (count + threads - 1) / threads;
    const float4 fc = make_float4(fillRgba[0], fillRgba[1], fillRgba[2], fillRgba[3]);
    switch (colorFmt) {
    case FmtBGRA8:   floodFillCompositeColorKernel<FmtBGRA8><<<blocks, threads, 0, stream>>>(d_dst, d_mask, count, fc, opacity, copyMode, channelMask); break;
    case FmtBGRA16:  floodFillCompositeColorKernel<FmtBGRA16><<<blocks, threads, 0, stream>>>(d_dst, d_mask, count, fc, opacity, copyMode, channelMask); break;
    case FmtRGBA16F: floodFillCompositeColorKernel<FmtRGBA16F><<<blocks, threads, 0, stream>>>(d_dst, d_mask, count, fc, opacity, copyMode, channelMask); break;
    case FmtRGBA32F: floodFillCompositeColorKernel<FmtRGBA32F><<<blocks, threads, 0, stream>>>(d_dst, d_mask, count, fc, opacity, copyMode, channelMask); break;
    default: break;
    }
}

void launchFloodFillCompositeColor2D(uint8_t *d_dst,
                                     const uint8_t *d_fullMask,
                                     int fullW,
                                     int ex,
                                     int ey,
                                     int ew,
                                     int eh,
                                     int colorFmt,
                                     const float fillRgba[4],
                                     float opacity,
                                     int copyMode,
                                     cudaStream_t stream,
                                     int channelMask)
{
    if (ew <= 0 || eh <= 0) return;
    const dim3 block(16, 16, 1);
    const dim3 grid((ew + 15) / 16, (eh + 15) / 16, 1);
    const float4 fc = make_float4(fillRgba[0], fillRgba[1], fillRgba[2], fillRgba[3]);
    switch (colorFmt) {
    case FmtBGRA8:   floodFillCompositeColor2DKernel<FmtBGRA8><<<grid, block, 0, stream>>>(d_dst, d_fullMask, fullW, ex, ey, ew, eh, fc, opacity, copyMode, channelMask); break;
    case FmtBGRA16:  floodFillCompositeColor2DKernel<FmtBGRA16><<<grid, block, 0, stream>>>(d_dst, d_fullMask, fullW, ex, ey, ew, eh, fc, opacity, copyMode, channelMask); break;
    case FmtRGBA16F: floodFillCompositeColor2DKernel<FmtRGBA16F><<<grid, block, 0, stream>>>(d_dst, d_fullMask, fullW, ex, ey, ew, eh, fc, opacity, copyMode, channelMask); break;
    case FmtRGBA32F: floodFillCompositeColor2DKernel<FmtRGBA32F><<<grid, block, 0, stream>>>(d_dst, d_fullMask, fullW, ex, ey, ew, eh, fc, opacity, copyMode, channelMask); break;
    default: break;
    }
}

__global__ void dilateOrErodeDiscU8Kernel(const uint8_t *__restrict__ src,
                                          uint8_t *__restrict__ dst,
                                          int width,
                                          int height,
                                          int rCeil,
                                          float radius,
                                          float fadeStart,
                                          float rMax,
                                          int erode)
{
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height) return;

    float sum = 0.0f;
    const float rMaxSq = rMax * rMax;

    for (int dy = -rCeil; dy <= rCeil; ++dy) {
        const float dyf = float(dy);
        const float dySq = dyf * dyf;
        if (dySq > rMaxSq) continue;
        const int sy = (y + dy < 0) ? 0 : ((y + dy >= height) ? (height - 1) : (y + dy));
        const uint8_t *row = src + size_t(sy) * size_t(width);

        // Exact horizontal span inside the circle (skips empty corners)
        const int dxMax = int(floorf(sqrtf(rMaxSq - dySq)));
        for (int dx = -dxMax; dx <= dxMax; ++dx) {
            const float dist = sqrtf(float(dx * dx) + dySq);
            if (dist > rMax) continue;
            float w = 1.0f;
            if (dist > fadeStart) {
                w = fmaxf(0.0f, radius - dist);
            }
            const int sx = (x + dx < 0) ? 0 : ((x + dx >= width) ? (width - 1) : (x + dx));
            float v = float(row[sx]);
            if (erode) v = 255.0f - v;
            sum += v * w;
            // Early exit once saturated to 255!
            if (sum >= 255.0f) {
                sum = 255.0f;
                goto done;
            }
        }
    }

done:
    int outVal = __float2int_rn(fminf(fmaxf(sum, 0.0f), 255.0f));
    if (erode) outVal = 255 - outVal;
    dst[size_t(y) * size_t(width) + size_t(x)] = uint8_t(outVal);
}

void launchDilateOrErodeDiscU8(const uint8_t *d_src,
                               uint8_t *d_dst,
                               int width,
                               int height,
                               float radius,
                               int erode,
                               cudaStream_t stream)
{
    if (width <= 0 || height <= 0) return;
    const int rCeil = int(ceilf(radius));
    const float fadeStart = fmaxf(1.0f, radius - 1.0f);
    const float rMax = radius + 1e-3f;
    const dim3 block(16, 16, 1);
    const dim3 grid((width + 15) / 16, (height + 15) / 16, 1);
    dilateOrErodeDiscU8Kernel<<<grid, block, 0, stream>>>(
        d_src, d_dst, width, height, rCeil, radius, fadeStart, rMax, erode);
}

} // namespace KisCuda
