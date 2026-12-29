/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisGpuGmicKernels.h"

#include <cuda_fp16.h>
#include <cmath>
#include <algorithm>

namespace KisCudaGmic {

namespace {

__host__ __device__ __forceinline__ float clamp01(float v) {
    return fminf(1.0f, fmaxf(0.0f, v));
}

__device__ __forceinline__ float lum709(float3 c) {
    return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z;
}

__device__ __forceinline__ float4 loadInterleaved(const void *buf, int idx, int fmt) {
    if (fmt == FmtBGRA8) {
        const uchar4 px = static_cast<const uchar4 *>(buf)[idx];
        return make_float4(px.z * (1.0f / 255.0f),
                           px.y * (1.0f / 255.0f),
                           px.x * (1.0f / 255.0f),
                           px.w * (1.0f / 255.0f));
    }
    if (fmt == FmtBGRA16) {
        const ushort4 px = static_cast<const ushort4 *>(buf)[idx];
        return make_float4(px.z * (1.0f / 65535.0f),
                           px.y * (1.0f / 65535.0f),
                           px.x * (1.0f / 65535.0f),
                           px.w * (1.0f / 65535.0f));
    }
    if (fmt == FmtRGBAF16) {
        const __half *p = static_cast<const __half *>(buf) + size_t(idx) * 4;
        return make_float4(__half2float(p[0]),
                           __half2float(p[1]),
                           __half2float(p[2]),
                           __half2float(p[3]));
    }
    return static_cast<const float4 *>(buf)[idx];
}

__device__ __forceinline__ void storeInterleaved(void *buf, int idx, int fmt, float4 c) {
    if (fmt == FmtBGRA8) {
        uchar4 px;
        px.x = static_cast<unsigned char>(__float2uint_rn(clamp01(c.z) * 255.0f));
        px.y = static_cast<unsigned char>(__float2uint_rn(clamp01(c.y) * 255.0f));
        px.z = static_cast<unsigned char>(__float2uint_rn(clamp01(c.x) * 255.0f));
        px.w = static_cast<unsigned char>(__float2uint_rn(clamp01(c.w) * 255.0f));
        static_cast<uchar4 *>(buf)[idx] = px;
    } else if (fmt == FmtBGRA16) {
        ushort4 px;
        px.x = static_cast<unsigned short>(__float2uint_rn(clamp01(c.z) * 65535.0f));
        px.y = static_cast<unsigned short>(__float2uint_rn(clamp01(c.y) * 65535.0f));
        px.z = static_cast<unsigned short>(__float2uint_rn(clamp01(c.x) * 65535.0f));
        px.w = static_cast<unsigned short>(__float2uint_rn(clamp01(c.w) * 65535.0f));
        static_cast<ushort4 *>(buf)[idx] = px;
    } else if (fmt == FmtRGBAF16) {
        __half *p = static_cast<__half *>(buf) + size_t(idx) * 4;
        p[0] = __float2half(c.x);
        p[1] = __float2half(c.y);
        p[2] = __float2half(c.z);
        p[3] = __float2half(c.w);
    } else {
        static_cast<float4 *>(buf)[idx] = c;
    }
}

__global__ void kInterleavedToPlanar(const void *src, float *planar,
                                     int nPixels, int fmt, float scale) {
    const int idx = blockIdx.x * blockDim.x + threadIdx.x;
    if (idx >= nPixels) return;
    const float4 c = loadInterleaved(src, idx, fmt);
    const size_t plane = size_t(nPixels);
    planar[idx]             = c.x * scale;
    planar[plane + idx]     = c.y * scale;
    planar[plane * 2 + idx] = c.z * scale;
    planar[plane * 3 + idx] = c.w * scale;
}

__global__ void kPlanarToInterleaved(const float *planar, void *dst,
                                     int nPixels, int spectrum, int fmt, float invScale) {
    const int idx = blockIdx.x * blockDim.x + threadIdx.x;
    if (idx >= nPixels) return;
    const size_t plane = size_t(nPixels);
    float4 c;
    if (spectrum == 1) {
        const float g = planar[idx] * invScale;
        c = make_float4(g, g, g, 1.0f);
    } else if (spectrum == 2) {
        const float g = planar[idx] * invScale;
        const float a = planar[plane + idx] * invScale;
        c = make_float4(g, g, g, a);
    } else if (spectrum == 3) {
        c = make_float4(planar[idx] * invScale,
                        planar[plane + idx] * invScale,
                        planar[plane * 2 + idx] * invScale,
                        1.0f);
    } else {
        c = make_float4(planar[idx] * invScale,
                        planar[plane + idx] * invScale,
                        planar[plane * 2 + idx] * invScale,
                        planar[plane * 3 + idx] * invScale);
    }
    storeInterleaved(dst, idx, fmt, c);
}

__global__ void kInterleavedToFloat4(const void *src, float4 *dst, int nPixels, int fmt) {
    const int idx = blockIdx.x * blockDim.x + threadIdx.x;
    if (idx >= nPixels) return;
    dst[idx] = loadInterleaved(src, idx, fmt);
}

__global__ void kFloat4ToInterleaved(const float4 *src, void *dst, int nPixels, int fmt) {
    const int idx = blockIdx.x * blockDim.x + threadIdx.x;
    if (idx >= nPixels) return;
    storeInterleaved(dst, idx, fmt, src[idx]);
}

__global__ void kPlanarToFloat4(const float *planar, float4 *dst, int nPixels, int spectrum, float invScale) {
    const int idx = blockIdx.x * blockDim.x + threadIdx.x;
    if (idx >= nPixels) return;
    const size_t plane = size_t(nPixels);
    if (spectrum == 3) {
        dst[idx] = make_float4(planar[idx] * invScale,
                               planar[plane + idx] * invScale,
                               planar[plane * 2 + idx] * invScale,
                               1.0f);
    } else if (spectrum >= 4) {
        dst[idx] = make_float4(planar[idx] * invScale,
                               planar[plane + idx] * invScale,
                               planar[plane * 2 + idx] * invScale,
                               planar[plane * 3 + idx] * invScale);
    } else if (spectrum == 2) {
        const float g = planar[idx] * invScale;
        dst[idx] = make_float4(g, g, g, planar[plane + idx] * invScale);
    } else {
        const float g = planar[idx] * invScale;
        dst[idx] = make_float4(g, g, g, 1.0f);
    }
}

__global__ void kFloat4ToPlanar(const float4 *src, float *planar, int nPixels, int spectrum, float scale) {
    const int idx = blockIdx.x * blockDim.x + threadIdx.x;
    if (idx >= nPixels) return;
    const size_t plane = size_t(nPixels);
    const float4 c = src[idx];
    if (spectrum == 3) {
        planar[idx]             = c.x * scale;
        planar[plane + idx]     = c.y * scale;
        planar[plane * 2 + idx] = c.z * scale;
    } else if (spectrum >= 4) {
        planar[idx]             = c.x * scale;
        planar[plane + idx]     = c.y * scale;
        planar[plane * 2 + idx] = c.z * scale;
        planar[plane * 3 + idx] = c.w * scale;
    } else if (spectrum == 2) {
        planar[idx]         = lum709(make_float3(c.x, c.y, c.z)) * scale;
        planar[plane + idx] = c.w * scale;
    } else {
        planar[idx] = lum709(make_float3(c.x, c.y, c.z)) * scale;
    }
}

// ---------------------------------------------------------------------------
// Reusable GPU blur primitives (box & Gaussian)
// ---------------------------------------------------------------------------

__global__ void kBoxBlurH(const float4 *src, float4 *dst, int w, int h, int radius) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || y >= h) return;
    const int row = y * w;
    float4 sum = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
    const int r = min(radius, 64);
    for (int dx = -r; dx <= r; ++dx) {
        const int sx = min(max(x + dx, 0), w - 1);
        const float4 c = src[row + sx];
        sum.x += c.x; sum.y += c.y; sum.z += c.z; sum.w += c.w;
    }
    const float inv = 1.0f / float(2 * r + 1);
    dst[row + x] = make_float4(sum.x * inv, sum.y * inv, sum.z * inv, sum.w * inv);
}

__global__ void kBoxBlurV(const float4 *src, float4 *dst, int w, int h, int radius) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || y >= h) return;
    float4 sum = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
    const int r = min(radius, 64);
    for (int dy = -r; dy <= r; ++dy) {
        const int sy = min(max(y + dy, 0), h - 1);
        const float4 c = src[sy * w + x];
        sum.x += c.x; sum.y += c.y; sum.z += c.z; sum.w += c.w;
    }
    const float inv = 1.0f / float(2 * r + 1);
    dst[y * w + x] = make_float4(sum.x * inv, sum.y * inv, sum.z * inv, sum.w * inv);
}

__global__ void kGaussBlurH(const float4 *src, float4 *dst, int w, int h, float sigma) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || y >= h) return;
    const int r = min(max(1, int(ceilf(sigma * 2.5f))), 48);
    const float inv2s2 = 1.0f / fmaxf(2.0f * sigma * sigma, 1e-4f);
    const int row = y * w;
    float4 sum = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
    float wsum = 0.0f;
    for (int dx = -r; dx <= r; ++dx) {
        const float wt = expf(-float(dx * dx) * inv2s2);
        const int sx = min(max(x + dx, 0), w - 1);
        const float4 c = src[row + sx];
        sum.x += c.x * wt; sum.y += c.y * wt; sum.z += c.z * wt; sum.w += c.w * wt;
        wsum += wt;
    }
    const float inv = 1.0f / fmaxf(wsum, 1e-6f);
    dst[row + x] = make_float4(sum.x * inv, sum.y * inv, sum.z * inv, sum.w * inv);
}

__global__ void kGaussBlurV(const float4 *src, float4 *dst, int w, int h, float sigma) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || y >= h) return;
    const int r = min(max(1, int(ceilf(sigma * 2.5f))), 48);
    const float inv2s2 = 1.0f / fmaxf(2.0f * sigma * sigma, 1e-4f);
    float4 sum = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
    float wsum = 0.0f;
    for (int dy = -r; dy <= r; ++dy) {
        const float wt = expf(-float(dy * dy) * inv2s2);
        const int sy = min(max(y + dy, 0), h - 1);
        const float4 c = src[sy * w + x];
        sum.x += c.x * wt; sum.y += c.y * wt; sum.z += c.z * wt; sum.w += c.w * wt;
        wsum += wt;
    }
    const float inv = 1.0f / fmaxf(wsum, 1e-6f);
    dst[y * w + x] = make_float4(sum.x * inv, sum.y * inv, sum.z * inv, sum.w * inv);
}

static void runBoxBlur(const float4 *src, float4 *dst, float4 *tmp, int w, int h, int r, cudaStream_t st) {
    dim3 blk(16, 16);
    dim3 grd((w + 15) / 16, (h + 15) / 16);
    kBoxBlurH<<<grd, blk, 0, st>>>(src, tmp, w, h, r);
    kBoxBlurV<<<grd, blk, 0, st>>>(tmp, dst, w, h, r);
}

static void runGaussBlur(const float4 *src, float4 *dst, float4 *tmp, int w, int h, float sigma, cudaStream_t st) {
    dim3 blk(16, 16);
    dim3 grd((w + 15) / 16, (h + 15) / 16);
    kGaussBlurH<<<grd, blk, 0, st>>>(src, tmp, w, h, fmaxf(sigma, 0.5f));
    kGaussBlurV<<<grd, blk, 0, st>>>(tmp, dst, w, h, fmaxf(sigma, 0.5f));
}

// ---------------------------------------------------------------------------
// Guided Filter (He et al.) on GPU
// ---------------------------------------------------------------------------

__global__ void kSquareRgb(const float4 *src, float4 *dst, int n) {
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const float4 c = src[i];
    dst[i] = make_float4(c.x * c.x, c.y * c.y, c.z * c.z, c.w);
}

__global__ void kGuidedAB(const float4 *meanI, const float4 *meanII,
                          float4 *outA, float4 *outB, int n, float eps) {
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const float4 m = meanI[i];
    const float4 m2 = meanII[i];
    const float vr = fmaxf(0.0f, m2.x - m.x * m.x);
    const float vg = fmaxf(0.0f, m2.y - m.y * m.y);
    const float vb = fmaxf(0.0f, m2.z - m.z * m.z);
    const float ar = vr / (vr + eps);
    const float ag = vg / (vg + eps);
    const float ab = vb / (vb + eps);
    outA[i] = make_float4(ar, ag, ab, 1.0f);
    outB[i] = make_float4(m.x - ar * m.x, m.y - ag * m.y, m.z - ab * m.z, 1.0f);
}

__global__ void kGuidedApply(const float4 *src, const float4 *meanA, const float4 *meanB,
                             float4 *dst, int n) {
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const float4 c = src[i];
    const float4 a = meanA[i];
    const float4 b = meanB[i];
    dst[i] = make_float4(clamp01(a.x * c.x + b.x),
                         clamp01(a.y * c.y + b.y),
                         clamp01(a.z * c.z + b.z),
                         c.w);
}

static void runGuidedFilter(const float4 *src, float4 *dst,
                            float4 *t0, float4 *t1, float4 *t2, float4 *t3,
                            int w, int h, int radius, float eps, cudaStream_t st) {
    const int n = w * h;
    const int blk = 256;
    const int grd = (n + blk - 1) / blk;
    // t0 = mean(I)
    runBoxBlur(src, t0, t3, w, h, radius, st);
    // t2 = I^2, t1 = mean(I^2)
    kSquareRgb<<<grd, blk, 0, st>>>(src, t2, n);
    runBoxBlur(t2, t1, t3, w, h, radius, st);
    // t2 = a, t1 = b (in-place overwrite t1 after reading t0/t1)
    kGuidedAB<<<grd, blk, 0, st>>>(t0, t1, t2, t1, n, fmaxf(eps, 1e-6f));
    // t0 = mean(a)
    runBoxBlur(t2, t0, t3, w, h, radius, st);
    // t2 = mean(b)
    runBoxBlur(t1, t2, t3, w, h, radius, st);
    // dst = mean(a)*I + mean(b)
    kGuidedApply<<<grd, blk, 0, st>>>(src, t0, t2, dst, n);
}

// ---------------------------------------------------------------------------
// Local Normalization (fx_normalize_local)
// ---------------------------------------------------------------------------

__global__ void kLocalNorm(const float4 *src, const float4 *mean, const float4 *meanSq,
                           float4 *dst, int n, float amp, float cutMin, float cutMax) {
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const float4 c = src[i];
    const float4 m = mean[i];
    const float4 m2 = meanSq[i];
    const float sr = sqrtf(fmaxf(m2.x - m.x * m.x, 1e-5f)) + 0.02f;
    const float sg = sqrtf(fmaxf(m2.y - m.y * m.y, 1e-5f)) + 0.02f;
    const float sb = sqrtf(fmaxf(m2.z - m.z * m.z, 1e-5f)) + 0.02f;
    const float r = clamp01(0.5f + ((c.x - m.x) / sr) * 0.18f * amp);
    const float g = clamp01(0.5f + ((c.y - m.y) / sg) * 0.18f * amp);
    const float b = clamp01(0.5f + ((c.z - m.z) / sb) * 0.18f * amp);
    const float lo = cutMin * 0.01f;
    const float hi = fmaxf(lo + 0.01f, 1.0f - cutMax * 0.01f);
    const float inv = 1.0f / (hi - lo);
    dst[i] = make_float4(clamp01((r - lo) * inv),
                         clamp01((g - lo) * inv),
                         clamp01((b - lo) * inv),
                         c.w);
}

// ---------------------------------------------------------------------------
// Tone Mapping (fx_map_tones)
// ---------------------------------------------------------------------------

__global__ void kToneMap(const float4 *src, const float4 *low, float4 *dst, int n,
                         float threshold, float gamma, float detailBoost) {
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const float4 c = src[i];
    const float4 l = low[i];
    const float y = fmaxf(lum709(make_float3(c.x, c.y, c.z)), 1e-5f);
    const float yLow = fmaxf(lum709(make_float3(l.x, l.y, l.z)), 1e-5f);
    const float detail = y / yLow;
    // Compress base luminance with gamma/Reinhard curve
    const float yComp = powf(clamp01(yLow), fmaxf(0.2f, 1.0f - threshold * 0.55f));
    const float yOut = clamp01(yComp * powf(detail, 1.0f + detailBoost * 0.5f));
    const float gain = yOut / y;
    const float gPow = fmaxf(0.25f, 1.0f / fmaxf(0.25f, 0.5f + gamma));
    dst[i] = make_float4(clamp01(powf(clamp01(c.x * gain), gPow)),
                         clamp01(powf(clamp01(c.y * gain), gPow)),
                         clamp01(powf(clamp01(c.z * gain), gPow)),
                         c.w);
}

// ---------------------------------------------------------------------------
// Details Equalizer (fx_equalize_details)
// ---------------------------------------------------------------------------

__global__ void kDetailsEq(const float4 *src, const float4 *b1, const float4 *b2, const float4 *b3,
                           float4 *dst, int n, float gFine, float gMid, float gCoarse) {
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const float4 c = src[i];
    const float4 s1 = b1[i];
    const float4 s2 = b2[i];
    const float4 s3 = b3[i];
    auto eq = [&](float v, float v1, float v2, float v3) {
        const float d1 = v - v1;
        const float d2 = v1 - v2;
        const float d3 = v2 - v3;
        return clamp01(v3 + d3 * gCoarse + d2 * gMid + d1 * gFine);
    };
    dst[i] = make_float4(eq(c.x, s1.x, s2.x, s3.x),
                         eq(c.y, s1.y, s2.y, s3.y),
                         eq(c.z, s1.z, s2.z, s3.z),
                         c.w);
}

// ---------------------------------------------------------------------------
// Freaky B&W (fx_freaky_bw)
// ---------------------------------------------------------------------------

__global__ void kFreakyBW(const float4 *src, const float4 *blur, float4 *dst, int n,
                          float threshold, float scale) {
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const float4 c = src[i];
    const float4 b = blur[i];
    const float y = lum709(make_float3(c.x, c.y, c.z));
    const float yb = lum709(make_float3(b.x, b.y, b.z));
    const float detail = (y - yb) * (1.0f + scale * 0.08f);
    const float th = clamp01(threshold * 0.01f);
    const float v = clamp01(0.5f + (y - th * 0.5f + detail) * 1.8f);
    // Crisp S-curve for graphic B&W look
    const float bw = v * v * (3.0f - 2.0f * v);
    dst[i] = make_float4(bw, bw, bw, c.w);
}

// ---------------------------------------------------------------------------
// Illustration Look (fx_illustration_look)
// ---------------------------------------------------------------------------

__global__ void kIllustrationLook(const float4 *src, const float4 *smooth, const float4 *blur,
                                  float4 *dst, int n, float strength, float toneMap, float desat) {
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const float4 orig = src[i];
    const float4 sm = smooth[i];
    const float4 bl = blur[i];
    const float s = clamp01(strength * 0.01f);
    const float tm = clamp01(toneMap * 0.01f);
    // Local contrast detail from smooth vs blur
    const float yS = lum709(make_float3(sm.x, sm.y, sm.z));
    const float yB = lum709(make_float3(bl.x, bl.y, bl.z));
    const float boost = (yS - yB) * (0.8f * tm);
    float r = clamp01(sm.x + boost);
    float g = clamp01(sm.y + boost);
    float b = clamp01(sm.z + boost);
    // Soft-light contrast punch
    auto softLight = [](float v) {
        return clamp01((1.0f - 2.0f * v) * v * v + 2.0f * v * v);
    };
    r = r + (softLight(r) - r) * (0.35f * s);
    g = g + (softLight(g) - g) * (0.35f * s);
    b = b + (softLight(b) - b) * (0.35f * s);
    // Optional saturation adjustment
    const float l = lum709(make_float3(r, g, b));
    const float satMul = 1.0f + 0.25f * s - clamp01(desat * 0.01f);
    r = clamp01(l + (r - l) * satMul);
    g = clamp01(l + (g - l) * satMul);
    b = clamp01(l + (b - l) * satMul);
    dst[i] = make_float4(orig.x + (r - orig.x) * s,
                         orig.y + (g - orig.y) * s,
                         orig.z + (b - orig.z) * s,
                         orig.w);
}

// ---------------------------------------------------------------------------
// Isophotes (fx_isophotes)
// ---------------------------------------------------------------------------

__global__ void kIsophotes(const float4 *src, float4 *dst, int w, int h,
                           int levels, float thickness) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || y >= h) return;
    const float lv = fmaxf(2.0f, float(levels));
    auto qAt = [&](int px, int py) {
        const float4 c = src[min(max(py, 0), h - 1) * w + min(max(px, 0), w - 1)];
        return floorf(lum709(make_float3(c.x, c.y, c.z)) * lv);
    };
    const float q0 = qAt(x, y);
    const int r = min(max(1, int(roundf(thickness * 0.5f))), 4);
    bool edge = false;
    for (int dy = -r; dy <= r && !edge; ++dy) {
        for (int dx = -r; dx <= r; ++dx) {
            if (qAt(x + dx, y + dy) != q0) { edge = true; break; }
        }
    }
    const float4 c = src[y * w + x];
    if (edge) {
        dst[y * w + x] = make_float4(c.x, c.y, c.z, c.w);
    } else {
        dst[y * w + x] = make_float4(0.0f, 0.0f, 0.0f, c.w);
    }
}

// ---------------------------------------------------------------------------
// Rodilius (fx_rodilius) — multi-angle directional max-decay rays (Fractalius)
// ---------------------------------------------------------------------------

__global__ void kRodilius(const float4 *src, float4 *dst, int w, int h,
                          float amplitude, int length, float sharpness, int orientations, float offsetDeg) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || y >= h) return;
    const int nAng = min(max(orientations, 1), 16);
    const int len = min(max(length, 2), 40);
    const float decay = expf(-fmaxf(0.05f, sharpness * 0.002f));
    const float baseRad = offsetDeg * (3.14159265f / 180.0f);
    float3 best = make_float3(0.0f, 0.0f, 0.0f);
    for (int a = 0; a < nAng; ++a) {
        const float ang = baseRad + float(a) * (3.14159265f / float(nAng));
        const float dx = cosf(ang);
        const float dy = sinf(ang);
        float3 acc = make_float3(0.0f, 0.0f, 0.0f);
        float wAcc = 0.0f;
        float wt = 1.0f;
        for (int s = -len; s <= len; ++s) {
            const int sx = min(max(int(roundf(float(x) + dx * float(s))), 0), w - 1);
            const int sy = min(max(int(roundf(float(y) + dy * float(s))), 0), h - 1);
            const float4 p = src[sy * w + sx];
            const float k = expf(-fabsf(float(s)) / fmaxf(1.0f, float(len) * 0.45f));
            acc.x += p.x * k; acc.y += p.y * k; acc.z += p.z * k;
            wAcc += k;
            wt *= decay;
        }
        const float inv = 1.0f / fmaxf(wAcc, 1e-6f);
        best.x = fmaxf(best.x, acc.x * inv);
        best.y = fmaxf(best.y, acc.y * inv);
        best.z = fmaxf(best.z, acc.z * inv);
    }
    const float4 orig = src[y * w + x];
    const float blend = clamp01(amplitude * 0.05f);
    dst[y * w + x] = make_float4(clamp01(orig.x * (1.0f - blend) + best.x * blend * 1.15f),
                                 clamp01(orig.y * (1.0f - blend) + best.y * blend * 1.15f),
                                 clamp01(orig.z * (1.0f - blend) + best.z * blend * 1.15f),
                                 orig.w);
}

// ---------------------------------------------------------------------------
// Ink Wash (fx_ink_wash)
// ---------------------------------------------------------------------------

__global__ void kInkWash(const float4 *src, const float4 *blur, float4 *dst, int w, int h,
                         float size, float amplitude, float skip) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || y >= h) return;
    const int idx = y * w + x;
    const float4 c = src[idx];
    const float4 b = blur[idx];
    // Sobel edge on blurred luminance
    auto lAt = [&](int px, int py) {
        const float4 p = blur[min(max(py, 0), h - 1) * w + min(max(px, 0), w - 1)];
        return lum709(make_float3(p.x, p.y, p.z));
    };
    const float gx = -lAt(x - 1, y - 1) - 2.0f * lAt(x - 1, y) - lAt(x - 1, y + 1)
                     + lAt(x + 1, y - 1) + 2.0f * lAt(x + 1, y) + lAt(x + 1, y + 1);
    const float gy = -lAt(x - 1, y - 1) - 2.0f * lAt(x, y - 1) - lAt(x + 1, y - 1)
                     + lAt(x - 1, y + 1) + 2.0f * lAt(x, y + 1) + lAt(x + 1, y + 1);
    const float edge = clamp01(sqrtf(gx * gx + gy * gy) * fmaxf(0.5f, amplitude * 0.08f));
    const float wash = clamp01(powf(lum709(make_float3(b.x, b.y, b.z)), fmaxf(0.3f, 0.8f + size)) * (1.0f - edge * 0.85f));
    const float paper = clamp01(wash + skip * 0.08f);
    dst[idx] = make_float4(paper, paper, paper, c.w);
}

// ---------------------------------------------------------------------------
// Super-Pixels (fx_superpixels) — SLIC-style single-pass Voronoi grid cells
// ---------------------------------------------------------------------------

__global__ void kSuperPixels(const float4 *src, float4 *dst, int w, int h,
                             int cellSize, float regularity) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || y >= h) return;
    const int S = min(max(cellSize, 4), 128);
    const float m = fmaxf(0.1f, regularity * 0.02f);
    const float invS2 = (m * m) / float(S * S);
    const float4 c = src[y * w + x];
    const int gx = x / S;
    const int gy = y / S;
    float bestDist = 1e30f;
    float4 bestCol = c;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            const int cx = min(max((gx + dx) * S + S / 2, 0), w - 1);
            const int cy = min(max((gy + dy) * S + S / 2, 0), h - 1);
            const float4 sc = src[cy * w + cx];
            const float dr = c.x - sc.x, dg = c.y - sc.y, db = c.z - sc.z;
            const float dCol = dr * dr + dg * dg + db * db;
            const float dPos = float((x - cx) * (x - cx) + (y - cy) * (y - cy));
            const float dist = dCol + dPos * invS2;
            if (dist < bestDist) {
                bestDist = dist;
                bestCol = sc;
            }
        }
    }
    dst[y * w + x] = make_float4(bestCol.x, bestCol.y, bestCol.z, c.w);
}

// ---------------------------------------------------------------------------
// Local Contrast (afre_localcontrast), Freaky Details, Mighty Details
// ---------------------------------------------------------------------------

__global__ void kLocalContrast(const float4 *src, const float4 *guided, float4 *dst, int n, float amount) {
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const float4 c = src[i];
    const float4 g = guided[i];
    const float a = amount * 0.02f;
    dst[i] = make_float4(clamp01(c.x + (c.x - g.x) * a),
                         clamp01(c.y + (c.y - g.y) * a),
                         clamp01(c.z + (c.z - g.z) * a),
                         c.w);
}

__global__ void kFreakyDetails(const float4 *src, const float4 *blur, float4 *dst, int n, float amp) {
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const float4 c = src[i];
    const float4 b = blur[i];
    auto vivid = [&](float base, float det) {
        const float high = clamp01(0.5f + (base - det) * amp * 0.5f);
        if (high < 0.5f) {
            return clamp01(1.0f - (1.0f - base) / fmaxf(2.0f * high, 1e-3f));
        }
        return clamp01(base / fmaxf(2.0f * (1.0f - high), 1e-3f));
    };
    dst[i] = make_float4(vivid(c.x, b.x), vivid(c.y, b.y), vivid(c.z, b.z), c.w);
}

// ---------------------------------------------------------------------------
// Cartoon & Posterize
// ---------------------------------------------------------------------------

__global__ void kCartoon(const float4 *src, const float4 *smooth, float4 *dst, int w, int h,
                         float edgeThresh, float thickness, float colorBoost, int quant) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || y >= h) return;
    const int idx = y * w + x;
    const float4 s = smooth[idx];
    const float lv = fmaxf(2.0f, float(quant));
    float r = floorf(s.x * lv + 0.5f) / lv;
    float g = floorf(s.y * lv + 0.5f) / lv;
    float b = floorf(s.z * lv + 0.5f) / lv;
    const float l = lum709(make_float3(r, g, b));
    r = clamp01(l + (r - l) * fmaxf(0.0f, colorBoost));
    g = clamp01(l + (g - l) * fmaxf(0.0f, colorBoost));
    b = clamp01(l + (b - l) * fmaxf(0.0f, colorBoost));
    if (thickness > 0.01f) {
        auto lAt = [&](int px, int py) {
            const float4 p = smooth[min(max(py, 0), h - 1) * w + min(max(px, 0), w - 1)];
            return lum709(make_float3(p.x, p.y, p.z));
        };
        const float gx = lAt(x + 1, y) - lAt(x - 1, y);
        const float gy = lAt(x, y + 1) - lAt(x, y - 1);
        const float mag = sqrtf(gx * gx + gy * gy);
        const float thr = fmaxf(0.01f, edgeThresh * 0.005f);
        if (mag > thr) {
            const float ink = clamp01(1.0f - (mag - thr) * 8.0f * thickness);
            r *= ink; g *= ink; b *= ink;
        }
    }
    dst[idx] = make_float4(r, g, b, src[idx].w);
}

__global__ void kPosterize(const float4 *smooth, float4 *dst, int n, int levels) {
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const float4 s = smooth[i];
    const float lv = fmaxf(2.0f, float(levels));
    dst[i] = make_float4(clamp01(floorf(s.x * lv + 0.5f) / lv),
                         clamp01(floorf(s.y * lv + 0.5f) / lv),
                         clamp01(floorf(s.z * lv + 0.5f) / lv),
                         s.w);
}

// ---------------------------------------------------------------------------
// Color / Tone point operations
// ---------------------------------------------------------------------------

__global__ void kPointOps(const float4 *src, float4 *dst, int n, int filterId, FilterParams fp) {
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const float4 c = src[i];
    float r = c.x, g = c.y, b = c.z;

    switch (filterId) {
    case FilterBurn: {
        const float amp = fmaxf(0.05f, fp.p[0]);
        const float expP = 1.0f + amp * 1.4f;
        r = clamp01(powf(r, expP));
        g = clamp01(powf(g, expP));
        b = clamp01(powf(b, expP));
        break;
    }
    case FilterDodgeBurn: {
        const float hiAmp = fp.p[0] * 0.01f;
        const float shAmp = fp.p[4] * 0.01f;
        const float y = lum709(make_float3(r, g, b));
        const float dodge = (1.0f + hiAmp * 0.6f * y);
        const float burn  = (1.0f - shAmp * 0.5f * (1.0f - y));
        const float m = dodge * burn;
        r = clamp01(r * m); g = clamp01(g * m); b = clamp01(b * m);
        break;
    }
    case FilterBoostChroma: {
        const float amp = 1.0f + fp.p[0] * 0.015f;
        const float y = lum709(make_float3(r, g, b));
        r = clamp01(y + (r - y) * amp);
        g = clamp01(y + (g - y) * amp);
        b = clamp01(y + (b - y) * amp);
        break;
    }
    case FilterColorTemp:
    case FilterTempBalance: {
        const float temp = fp.p[0] * 0.004f;
        const float tint = fp.p[1] * 0.004f;
        r = clamp01(r + temp + tint * 0.3f);
        g = clamp01(g - tint * 0.6f);
        b = clamp01(b - temp + tint * 0.3f);
        break;
    }
    case FilterColorBalanceGamma: {
        // p[0..2] = target RGB (0..255, neutral=128)
        const float gr = fmaxf(0.15f, 128.0f / fmaxf(1.0f, fp.p[0]));
        const float gg = fmaxf(0.15f, 128.0f / fmaxf(1.0f, fp.p[1]));
        const float gb = fmaxf(0.15f, 128.0f / fmaxf(1.0f, fp.p[2]));
        r = clamp01(powf(r, gr));
        g = clamp01(powf(g, gg));
        b = clamp01(powf(b, gb));
        break;
    }
    case FilterBrightness: {
        const float amt = fp.p[0] * 0.01f; // -100..100
        const float pw = powf(2.0f, -amt);
        r = clamp01(powf(r, pw));
        g = clamp01(powf(g, pw));
        b = clamp01(powf(b, pw));
        break;
    }
    case FilterContrast: {
        const float amt = clamp01(0.5f + fp.p[0] * 0.0025f); // maps -200..200 -> 0..1
        const float k = (amt - 0.5f) * 3.0f;
        auto sc = [&](float v) {
            const float s = v * v * (3.0f - 2.0f * v);
            return clamp01(v + (s - v) * k);
        };
        r = sc(r); g = sc(g); b = sc(b);
        break;
    }
    case FilterZoneSystem: {
        // Handled by multi-pass exact Lab + adjust_colors + curve pipeline in launchGmicFilter
        break;
    }
    case FilterDesaturateNorm: {
        const float pNorm = fmaxf(0.25f, fp.p[2]);
        const float v = powf((powf(r, pNorm) + powf(g, pNorm) + powf(b, pNorm)) / 3.0f, 1.0f / pNorm);
        const float amt = clamp01(fp.p[0]);
        r = clamp01(r + (v - r) * amt);
        g = clamp01(g + (v - g) * amt);
        b = clamp01(b + (v - b) * amt);
        break;
    }
    default:
        break;
    }
    dst[i] = make_float4(r, g, b, c.w);
}

// ---------------------------------------------------------------------------
// Exact CImg D65 RGB <-> Lab + fx_zonesystem (matches update375.gmic:27169)
// ---------------------------------------------------------------------------

__device__ __forceinline__ float cimgLabF(float x) {
    return (24389.0f * x > 216.0f) ? cbrtf(x) : ((24389.0f * x / 27.0f + 16.0f) / 116.0f);
}

__device__ __forceinline__ float3 cimgRgbToLab(float3 rgb01) {
    const float X = 0.4124564f * rgb01.x + 0.3575761f * rgb01.y + 0.1804375f * rgb01.z;
    const float Y = 0.2126729f * rgb01.x + 0.7151522f * rgb01.y + 0.0721750f * rgb01.z;
    const float Z = 0.0193339f * rgb01.x + 0.1191920f * rgb01.y + 0.9503041f * rgb01.z;
    const float fX = cimgLabF(X / 0.9504700f);
    const float fY = cimgLabF(Y / 1.0000001f);
    const float fZ = cimgLabF(Z / 1.0888300f);
    const float L = fminf(100.0f, fmaxf(0.0f, 116.0f * fY - 16.0f));
    const float a = 500.0f * (fX - fY);
    const float b = 200.0f * (fY - fZ);
    return make_float3(L, a, b);
}

__device__ __forceinline__ float3 cimgLabToRgb01(float3 lab) {
    const float L = lab.x, a = lab.y, b = lab.z;
    const float cY = (L + 16.0f) / 116.0f;
    const float cZ = cY - b / 200.0f;
    const float cX = a / 500.0f + cY;
    const float X = ((24389.0f * cX > 216.0f) ? (cX * cX * cX) : ((116.0f * cX - 16.0f) * 27.0f / 24389.0f)) * 0.9504700f;
    const float Y = ((27.0f * L > 216.0f) ? (cY * cY * cY) : (27.0f * L / 24389.0f)) * 1.0000001f;
    const float Z = ((24389.0f * cZ > 216.0f) ? (cZ * cZ * cZ) : ((116.0f * cZ - 16.0f) * 27.0f / 24389.0f)) * 1.0888300f;
    const float R = clamp01( 3.2404542f * X - 1.5371385f * Y - 0.4985314f * Z);
    const float G = clamp01(-0.9692660f * X + 1.8760108f * Y + 0.0415560f * Z);
    const float B = clamp01( 0.0556434f * X - 0.2040259f * Y + 1.0572252f * Z);
    return make_float3(R, G, B);
}

__global__ void kZoneSystemPass1LabMinMax(const float4 *src, float4 *labBuf, int n, int *minMaxL) {
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const float4 c = src[i];
    const float3 lab = cimgRgbToLab(make_float3(c.x, c.y, c.z));
    labBuf[i] = make_float4(lab.x, lab.y, lab.z, c.w);
    const int qL = int(roundf(lab.x * 1000.0f));
    atomicMin(&minMaxL[0], qL);
    atomicMax(&minMaxL[1], qL);
}

__global__ void kZoneSystemPass2RgbMinMax(const float4 *labBuf, float4 *rgbBuf, int n,
                                          const int *minMaxL, float pShadowZone, float pHighlightZone,
                                          int *minMaxRgb) {
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    float4 lab = labBuf[i];
    const float minL = float(minMaxL[0]) * 0.001f;
    const float maxL = float(minMaxL[1]) * 0.001f;
    const float span = maxL - minL;
    if (span > 1e-5f) {
        const float n0 = minL + span * ((pShadowZone - 1.0f) * 0.1f);
        const float n1 = minL + span * (pHighlightZone * 0.1f);
        lab.x = n0 + ((lab.x - minL) / span) * (n1 - n0);
    }
    const float3 rgb = cimgLabToRgb01(make_float3(lab.x, lab.y, lab.z));
    rgbBuf[i] = make_float4(rgb.x, rgb.y, rgb.z, lab.w);
    const float mn = fminf(rgb.x, fminf(rgb.y, rgb.z));
    const float mx = fmaxf(rgb.x, fmaxf(rgb.y, rgb.z));
    atomicMin(&minMaxRgb[0], int(roundf(mn * 65535.0f)));
    atomicMax(&minMaxRgb[1], int(roundf(mx * 65535.0f)));
}

__global__ void kZoneSystemPass3Finalize(const float4 *rgbBuf, float4 *dst, int n,
                                         const int *minMaxRgb,
                                         float gammaParam, float contrastParam,
                                         float blackPt, float whitePt) {
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const float4 c = rgbBuf[i];
    const float m = float(minMaxRgb[0]) * (255.0f / 65535.0f);
    const float M = float(minMaxRgb[1]) * (255.0f / 65535.0f);
    const float fact = 255.0f / fmaxf(1e-5f, M - m);

    // Exact tk_fx_channel_processing -> fx_channel_processing -> adjust_colors
    const float gArg = (gammaParam > 1e-6f) ? logf(gammaParam) : -10.0f;
    const float cArg = (contrastParam < 1.0f)
                           ? (-fminf(1.0f, contrastParam - 1.0f) * 100.0f)
                           : (fminf(1.0f, 0.25f * (contrastParam - 1.0f)) * 100.0f);
    const float gammaExp = powf(10.0f, -(gArg * 0.01f));
    const float contrastMul = expf(cArg / 64.0f);

    auto processChan = [&](float v01) {
        float v = v01 * 255.0f;
        // adjust_colors: normalize to [0,255], apply gamma, contrast, restore [m,M]
        v = (v - m) * fact;
        if (fabsf(gArg) > 1e-6f) {
            v = powf(fmaxf(0.0f, v / 255.0f), gammaExp) * 255.0f;
        }
        if (fabsf(cArg) > 1e-6f) {
            v = (v - 128.0f) * contrastMul + 128.0f;
        }
        v = fminf(M, fmaxf(m, v / fact + m));
        // Black point ($5) -> 0, White point ($6) -> 255
        if (whitePt > blackPt + 1e-4f) {
            v = ((v - blackPt) / (whitePt - blackPt)) * 255.0f;
        }
        return clamp01(v * (1.0f / 255.0f));
    };

    dst[i] = make_float4(processChan(c.x), processChan(c.y), processChan(c.z), c.w);
}

// ---------------------------------------------------------------------------
// Auto Balance & Normalize Brightness (global min/max stretch)
// ---------------------------------------------------------------------------

__global__ void kFindMinMax(const float4 *src, int n, int *minMaxBuf) {
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const float4 c = src[i];
    if (c.w < 0.01f) return;
    const int ir = int(clamp01(c.x) * 65535.0f);
    const int ig = int(clamp01(c.y) * 65535.0f);
    const int ib = int(clamp01(c.z) * 65535.0f);
    atomicMin(&minMaxBuf[0], ir); atomicMax(&minMaxBuf[3], ir);
    atomicMin(&minMaxBuf[1], ig); atomicMax(&minMaxBuf[4], ig);
    atomicMin(&minMaxBuf[2], ib); atomicMax(&minMaxBuf[5], ib);
}

__global__ void kApplyMinMaxStretch(const float4 *src, float4 *dst, int n,
                                    const int *minMaxBuf, float strength, bool lumaOnly) {
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const float4 c = src[i];
    const float loR = minMaxBuf[0] * (1.0f / 65535.0f);
    const float loG = minMaxBuf[1] * (1.0f / 65535.0f);
    const float loB = minMaxBuf[2] * (1.0f / 65535.0f);
    const float hiR = minMaxBuf[3] * (1.0f / 65535.0f);
    const float hiG = minMaxBuf[4] * (1.0f / 65535.0f);
    const float hiB = minMaxBuf[5] * (1.0f / 65535.0f);
    const float s = clamp01(strength);
    if (lumaOnly) {
        const float lo = fminf(loR, fminf(loG, loB));
        const float hi = fmaxf(hiR, fmaxf(hiG, hiB));
        const float inv = (hi > lo + 1e-4f) ? (1.0f / (hi - lo)) : 1.0f;
        dst[i] = make_float4(clamp01(c.x + ((c.x - lo) * inv - c.x) * s),
                             clamp01(c.y + ((c.y - lo) * inv - c.y) * s),
                             clamp01(c.z + ((c.z - lo) * inv - c.z) * s),
                             c.w);
    } else {
        const float nr = (hiR > loR + 1e-4f) ? clamp01((c.x - loR) / (hiR - loR)) : c.x;
        const float ng = (hiG > loG + 1e-4f) ? clamp01((c.y - loG) / (hiG - loG)) : c.y;
        const float nb = (hiB > loB + 1e-4f) ? clamp01((c.z - loB) / (hiB - loB)) : c.z;
        dst[i] = make_float4(c.x + (nr - c.x) * s,
                             c.y + (ng - c.y) * s,
                             c.z + (nb - c.z) * s,
                             c.w);
    }
}

// ---------------------------------------------------------------------------
// Geometric warps (Spherize, Distort Lens) & Lens Blur (circular bokeh)
// ---------------------------------------------------------------------------

__device__ __forceinline__ float4 sampleBilinear(const float4 *src, int w, int h, float fx, float fy) {
    fx = fminf(fmaxf(fx, 0.0f), float(w - 1));
    fy = fminf(fmaxf(fy, 0.0f), float(h - 1));
    const int x0 = int(floorf(fx));
    const int y0 = int(floorf(fy));
    const int x1 = min(x0 + 1, w - 1);
    const int y1 = min(y0 + 1, h - 1);
    const float tx = fx - float(x0);
    const float ty = fy - float(y0);
    const float4 c00 = src[y0 * w + x0];
    const float4 c10 = src[y0 * w + x1];
    const float4 c01 = src[y1 * w + x0];
    const float4 c11 = src[y1 * w + x1];
    auto lerp4 = [](float4 a, float4 b, float t) {
        return make_float4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t,
                           a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t);
    };
    return lerp4(lerp4(c00, c10, tx), lerp4(c01, c11, tx), ty);
}

__global__ void kSpherize(const float4 *src, float4 *dst, int w, int h,
                          float radiusPct, float amount, float cxPct, float cyPct) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || y >= h) return;
    const float cx = w * cxPct * 0.01f;
    const float cy = h * cyPct * 0.01f;
    const float rad = fmaxf(1.0f, 0.5f * fminf(float(w), float(h)) * radiusPct * 0.01f);
    const float dx = float(x) - cx;
    const float dy = float(y) - cy;
    const float dist = sqrtf(dx * dx + dy * dy);
    if (dist < rad && dist > 1e-4f) {
        const float rNorm = dist / rad;
        const float rNew = powf(rNorm, fmaxf(0.1f, amount));
        const float scale = (rNew * rad) / dist;
        dst[y * w + x] = sampleBilinear(src, w, h, cx + dx * scale, cy + dy * scale);
    } else {
        dst[y * w + x] = src[y * w + x];
    }
}

__global__ void kDistortLens(const float4 *src, float4 *dst, int w, int h,
                             float amp, float cxPct, float cyPct) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || y >= h) return;
    const float cx = w * cxPct * 0.01f;
    const float cy = h * cyPct * 0.01f;
    const float maxR = fmaxf(1.0f, 0.5f * sqrtf(float(w * w + h * h)));
    const float dx = (float(x) - cx) / maxR;
    const float dy = (float(y) - cy) / maxR;
    const float r2 = dx * dx + dy * dy;
    const float k = 1.0f + amp * r2;
    dst[y * w + x] = sampleBilinear(src, w, h, cx + dx * k * maxR, cy + dy * k * maxR);
}

__global__ void kLensBlur(const float4 *src, float4 *dst, int w, int h, int radius, float bokehBoost) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || y >= h) return;
    const int r = min(max(radius, 1), 24);
    const int r2 = r * r;
    float4 sum = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
    float wSum = 0.0f;
    for (int dy = -r; dy <= r; ++dy) {
        const int sy = min(max(y + dy, 0), h - 1);
        for (int dx = -r; dx <= r; ++dx) {
            if (dx * dx + dy * dy > r2) continue;
            const int sx = min(max(x + dx, 0), w - 1);
            const float4 c = src[sy * w + sx];
            const float l = lum709(make_float3(c.x, c.y, c.z));
            const float wt = 1.0f + bokehBoost * l * l * l;
            sum.x += c.x * wt; sum.y += c.y * wt; sum.z += c.z * wt; sum.w += c.w * wt;
            wSum += wt;
        }
    }
    const float inv = 1.0f / fmaxf(wSum, 1e-6f);
    dst[y * w + x] = make_float4(clamp01(sum.x * inv), clamp01(sum.y * inv),
                                 clamp01(sum.z * inv), clamp01(sum.w * inv));
}

} // namespace

void launchInterleavedToPlanar(const void *d_interleaved,
                               float *d_planar,
                               int width,
                               int height,
                               int pixelFmt,
                               float gmicUnitValue,
                               cudaStream_t stream) {
    const int n = width * height;
    if (n <= 0) return;
    const int blk = 256;
    const int grd = (n + blk - 1) / blk;
    kInterleavedToPlanar<<<grd, blk, 0, stream>>>(d_interleaved, d_planar, n, pixelFmt, gmicUnitValue);
}

void launchPlanarToInterleaved(const float *d_planar,
                               void *d_interleaved,
                               int width,
                               int height,
                               int spectrum,
                               int pixelFmt,
                               float gmicUnitValue,
                               cudaStream_t stream) {
    const int n = width * height;
    if (n <= 0) return;
    const int blk = 256;
    const int grd = (n + blk - 1) / blk;
    const float invScale = (gmicUnitValue > 1e-6f) ? (1.0f / gmicUnitValue) : (1.0f / 255.0f);
    kPlanarToInterleaved<<<grd, blk, 0, stream>>>(d_planar, d_interleaved, n, spectrum, pixelFmt, invScale);
}

void launchInterleavedToFloat4(const void *d_interleaved,
                               float4 *d_rgba,
                               int width,
                               int height,
                               int pixelFmt,
                               cudaStream_t stream) {
    const int n = width * height;
    if (n <= 0) return;
    const int blk = 256;
    const int grd = (n + blk - 1) / blk;
    kInterleavedToFloat4<<<grd, blk, 0, stream>>>(d_interleaved, d_rgba, n, pixelFmt);
}

void launchFloat4ToInterleaved(const float4 *d_rgba,
                               void *d_interleaved,
                               int width,
                               int height,
                               int pixelFmt,
                               cudaStream_t stream) {
    const int n = width * height;
    if (n <= 0) return;
    const int blk = 256;
    const int grd = (n + blk - 1) / blk;
    kFloat4ToInterleaved<<<grd, blk, 0, stream>>>(d_rgba, d_interleaved, n, pixelFmt);
}

void launchPlanarToFloat4(const float *d_planar,
                          float4 *d_rgba,
                          int width,
                          int height,
                          int spectrum,
                          float gmicUnitValue,
                          cudaStream_t stream) {
    const int n = width * height;
    if (n <= 0) return;
    const int blk = 256;
    const int grd = (n + blk - 1) / blk;
    const float invScale = (gmicUnitValue > 1e-6f) ? (1.0f / gmicUnitValue) : (1.0f / 255.0f);
    kPlanarToFloat4<<<grd, blk, 0, stream>>>(d_planar, d_rgba, n, spectrum, invScale);
}

void launchFloat4ToPlanar(const float4 *d_rgba,
                          float *d_planar,
                          int width,
                          int height,
                          int spectrum,
                          float gmicUnitValue,
                          cudaStream_t stream) {
    const int n = width * height;
    if (n <= 0) return;
    const int blk = 256;
    const int grd = (n + blk - 1) / blk;
    kFloat4ToPlanar<<<grd, blk, 0, stream>>>(d_rgba, d_planar, n, spectrum, gmicUnitValue);
}

void launchGmicFilter(FilterId filterId,
                      const float4 *d_src,
                      float4 *d_dst,
                      float4 *d_tmp0,
                      float4 *d_tmp1,
                      float4 *d_tmp2,
                      float4 *d_tmp3,
                      int width,
                      int height,
                      const FilterParams &params,
                      cudaStream_t stream) {
    const int n = width * height;
    if (n <= 0) return;
    const int blk1 = 256;
    const int grd1 = (n + blk1 - 1) / blk1;
    const dim3 blk2(16, 16);
    const dim3 grd2((width + 15) / 16, (height + 15) / 16);

    switch (filterId) {
    case FilterSmoothGuided: {
        const int radius = max(1, int(roundf(params.p[0])));
        const float eps = fmaxf(1e-5f, (params.p[1] / 255.0f) * (params.p[1] / 255.0f));
        runGuidedFilter(d_src, d_dst, d_tmp0, d_tmp1, d_tmp2, d_tmp3, width, height, radius, eps, stream);
        break;
    }
    case FilterLocalNormalization: {
        const float amp = fmaxf(0.1f, params.p[0]);
        const float rad = fmaxf(1.0f, params.p[1]);
        runGaussBlur(d_src, d_tmp0, d_tmp3, width, height, rad, stream);
        kSquareRgb<<<grd1, blk1, 0, stream>>>(d_src, d_tmp2, n);
        runGaussBlur(d_tmp2, d_tmp1, d_tmp3, width, height, rad, stream);
        kLocalNorm<<<grd1, blk1, 0, stream>>>(d_src, d_tmp0, d_tmp1, d_dst, n, amp, params.p[2], params.p[3]);
        break;
    }
    case FilterToneMapping: {
        const float sigma = fmaxf(2.0f, params.p[3]);
        runGaussBlur(d_src, d_tmp0, d_tmp3, width, height, sigma, stream);
        kToneMap<<<grd1, blk1, 0, stream>>>(d_src, d_tmp0, d_dst, n, params.p[0], params.p[1], params.p[2] * 0.25f);
        break;
    }
    case FilterDetailsEqualizer: {
        runGaussBlur(d_src, d_tmp0, d_tmp3, width, height, 1.5f, stream);
        runGaussBlur(d_tmp0, d_tmp1, d_tmp3, width, height, 4.0f, stream);
        runGaussBlur(d_tmp1, d_tmp2, d_tmp3, width, height, 10.0f, stream);
        kDetailsEq<<<grd1, blk1, 0, stream>>>(d_src, d_tmp0, d_tmp1, d_tmp2, d_dst, n,
                                              fmaxf(0.0f, params.p[0]),
                                              fmaxf(0.0f, params.p[1]),
                                              fmaxf(0.0f, params.p[2]));
        break;
    }
    case FilterFreakyBW: {
        runGaussBlur(d_src, d_tmp0, d_tmp3, width, height, fmaxf(2.0f, params.p[1] * 0.5f), stream);
        kFreakyBW<<<grd1, blk1, 0, stream>>>(d_src, d_tmp0, d_dst, n, params.p[0], params.p[1]);
        break;
    }
    case FilterIllustrationLook: {
        runGuidedFilter(d_src, d_tmp0, d_tmp1, d_tmp2, d_dst, d_tmp3, width, height, 4, 0.008f, stream);
        runGaussBlur(d_tmp0, d_tmp1, d_tmp3, width, height, 10.0f, stream);
        kIllustrationLook<<<grd1, blk1, 0, stream>>>(d_src, d_tmp0, d_tmp1, d_dst, n,
                                                     params.p[0], params.p[1], params.p[2]);
        break;
    }
    case FilterIsophotes: {
        runGaussBlur(d_src, d_tmp0, d_tmp3, width, height, 1.2f, stream);
        kIsophotes<<<grd2, blk2, 0, stream>>>(d_tmp0, d_dst, width, height,
                                              max(2, int(roundf(params.p[0]))),
                                              fmaxf(1.0f, params.p[1]));
        break;
    }
    case FilterRodilius: {
        kRodilius<<<grd2, blk2, 0, stream>>>(d_src, d_dst, width, height,
                                             params.p[0], int(roundf(params.p[1])),
                                             params.p[2], int(roundf(params.p[3])),
                                             params.p[4]);
        break;
    }
    case FilterInkWash: {
        runGaussBlur(d_src, d_tmp0, d_tmp3, width, height, fmaxf(1.0f, 1.5f + params.p[0] * 6.0f), stream);
        kInkWash<<<grd2, blk2, 0, stream>>>(d_src, d_tmp0, d_dst, width, height,
                                            params.p[0], params.p[1], params.p[2]);
        break;
    }
    case FilterSuperPixels: {
        kSuperPixels<<<grd2, blk2, 0, stream>>>(d_src, d_dst, width, height,
                                                int(roundf(params.p[0])), params.p[1]);
        break;
    }
    case FilterLocalContrast: {
        const int radius = max(1, int(roundf(params.p[0])));
        runGuidedFilter(d_src, d_tmp0, d_tmp1, d_tmp2, d_dst, d_tmp3, width, height, radius, 0.01f, stream);
        kLocalContrast<<<grd1, blk1, 0, stream>>>(d_src, d_tmp0, d_dst, n, params.p[1]);
        break;
    }
    case FilterFreakyDetails: {
        runGaussBlur(d_src, d_tmp0, d_tmp3, width, height, fmaxf(1.0f, params.p[1] * 0.5f), stream);
        kFreakyDetails<<<grd1, blk1, 0, stream>>>(d_src, d_tmp0, d_dst, n, fmaxf(0.1f, params.p[0]));
        break;
    }
    case FilterMightyDetails: {
        runGaussBlur(d_src, d_tmp0, d_tmp3, width, height, fmaxf(1.0f, params.p[1] * 2.5f), stream);
        kLocalContrast<<<grd1, blk1, 0, stream>>>(d_src, d_tmp0, d_dst, n, params.p[0] * 2.0f);
        break;
    }
    case FilterCartoon: {
        runGuidedFilter(d_src, d_tmp0, d_tmp1, d_tmp2, d_dst, d_tmp3, width, height,
                        max(1, int(roundf(params.p[0]))), 0.012f, stream);
        kCartoon<<<grd2, blk2, 0, stream>>>(d_src, d_tmp0, d_dst, width, height,
                                            params.p[2], params.p[3], params.p[4],
                                            max(2, int(roundf(params.p[5]))));
        break;
    }
    case FilterPosterize: {
        runGuidedFilter(d_src, d_tmp0, d_tmp1, d_tmp2, d_dst, d_tmp3, width, height,
                        max(1, int(roundf(params.p[0] * 0.04f))), 0.015f, stream);
        kPosterize<<<grd1, blk1, 0, stream>>>(d_tmp0, d_dst, n, max(2, int(roundf(params.p[1]))));
        break;
    }
    case FilterZoneSystem: {
        // Exact 3-pass GPU port of fx_zonesystem ($1..$6)
        int initL[2] = {100000, 0};
        int initRgb[2] = {65535, 0};
        int *d_minMaxL = reinterpret_cast<int *>(d_tmp3);
        int *d_minMaxRgb = reinterpret_cast<int *>(d_tmp3) + 4;
        cudaMemcpyAsync(d_minMaxL, initL, sizeof(initL), cudaMemcpyHostToDevice, stream);
        cudaMemcpyAsync(d_minMaxRgb, initRgb, sizeof(initRgb), cudaMemcpyHostToDevice, stream);
        kZoneSystemPass1LabMinMax<<<grd1, blk1, 0, stream>>>(d_src, d_tmp0, n, d_minMaxL);
        kZoneSystemPass2RgbMinMax<<<grd1, blk1, 0, stream>>>(d_tmp0, d_tmp1, n, d_minMaxL,
                                                             params.p[0], params.p[1], d_minMaxRgb);
        kZoneSystemPass3Finalize<<<grd1, blk1, 0, stream>>>(d_tmp1, d_dst, n, d_minMaxRgb,
                                                            params.p[2], params.p[3],
                                                            params.p[4], params.p[5]);
        break;
    }
    case FilterAutoBalance:
    case FilterNormalizeBrightness: {
        // Use first 6 ints of d_tmp3 as min/max scratch
        int init[6] = {65535, 65535, 65535, 0, 0, 0};
        cudaMemcpyAsync(d_tmp3, init, sizeof(init), cudaMemcpyHostToDevice, stream);
        kFindMinMax<<<grd1, blk1, 0, stream>>>(d_src, n, reinterpret_cast<int *>(d_tmp3));
        const bool lumaOnly = (filterId == FilterNormalizeBrightness);
        const float strength = (filterId == FilterAutoBalance) ? clamp01(params.p[0] * 0.03f) : 1.0f;
        kApplyMinMaxStretch<<<grd1, blk1, 0, stream>>>(d_src, d_dst, n,
                                                       reinterpret_cast<const int *>(d_tmp3),
                                                       strength, lumaOnly);
        break;
    }
    case FilterSpherize: {
        kSpherize<<<grd2, blk2, 0, stream>>>(d_src, d_dst, width, height,
                                             params.p[0], params.p[1], params.p[2], params.p[3]);
        break;
    }
    case FilterDistortLens: {
        kDistortLens<<<grd2, blk2, 0, stream>>>(d_src, d_dst, width, height,
                                                params.p[0], params.p[1], params.p[2]);
        break;
    }
    case FilterLensBlur: {
        kLensBlur<<<grd2, blk2, 0, stream>>>(d_src, d_dst, width, height,
                                             int(roundf(params.p[0])), params.p[1] * 0.2f);
        break;
    }
    default: {
        kPointOps<<<grd1, blk1, 0, stream>>>(d_src, d_dst, n, int(filterId), params);
        break;
    }
    }
}

} // namespace KisCudaGmic
