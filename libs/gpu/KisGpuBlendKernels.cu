/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *
 *  CUDA kernels for Krita full-GPU brush stamping, Wash/Build-up accumulation,
 *  Color Smudge, and multi-layer Pigment-compatible blend mode compositing.
 */
#include "KisGpuBlendKernels.h"

#include <cuda_fp16.h>
#include <cmath>
#include <cstdint>

namespace KisCuda
{

namespace
{

__device__ __forceinline__ float clamp01(float v)
{
    return fminf(1.0f, fmaxf(0.0f, v));
}

__device__ __forceinline__ float lerpF(float a, float b, float t)
{
    return a + (b - a) * t;
}

template<int FMT>
__device__ __forceinline__ float4 loadPx(const uint8_t *tile, int idx)
{
    if constexpr (FMT == FmtBGRA8) {
        const uchar4 v = reinterpret_cast<const uchar4 *>(tile)[idx];
        constexpr float k = 1.0f / 255.0f;
        return make_float4(v.z * k, v.y * k, v.x * k, v.w * k);
    } else if constexpr (FMT == FmtBGRA16) {
        const ushort4 v = reinterpret_cast<const ushort4 *>(tile)[idx];
        constexpr float k = 1.0f / 65535.0f;
        return make_float4(v.z * k, v.y * k, v.x * k, v.w * k);
    } else if constexpr (FMT == FmtRGBA16F) {
        const ushort4 v = reinterpret_cast<const ushort4 *>(tile)[idx];
        return make_float4(__half2float(__ushort_as_half(v.x)),
                           __half2float(__ushort_as_half(v.y)),
                           __half2float(__ushort_as_half(v.z)),
                           __half2float(__ushort_as_half(v.w)));
    } else {
        return reinterpret_cast<const float4 *>(tile)[idx];
    }
}

template<int FMT>
__device__ __forceinline__ void storePx(uint8_t *tile, int idx, float4 c)
{
    if constexpr (FMT == FmtBGRA8) {
        uchar4 o;
        o.x = static_cast<uint8_t>(__float2uint_rn(clamp01(c.z) * 255.0f));
        o.y = static_cast<uint8_t>(__float2uint_rn(clamp01(c.y) * 255.0f));
        o.z = static_cast<uint8_t>(__float2uint_rn(clamp01(c.x) * 255.0f));
        o.w = static_cast<uint8_t>(__float2uint_rn(clamp01(c.w) * 255.0f));
        reinterpret_cast<uchar4 *>(tile)[idx] = o;
    } else if constexpr (FMT == FmtBGRA16) {
        ushort4 o;
        o.x = static_cast<uint16_t>(__float2uint_rn(clamp01(c.z) * 65535.0f));
        o.y = static_cast<uint16_t>(__float2uint_rn(clamp01(c.y) * 65535.0f));
        o.z = static_cast<uint16_t>(__float2uint_rn(clamp01(c.x) * 65535.0f));
        o.w = static_cast<uint16_t>(__float2uint_rn(clamp01(c.w) * 65535.0f));
        reinterpret_cast<ushort4 *>(tile)[idx] = o;
    } else if constexpr (FMT == FmtRGBA16F) {
        ushort4 o;
        o.x = __half_as_ushort(__float2half_rn(c.x));
        o.y = __half_as_ushort(__float2half_rn(c.y));
        o.z = __half_as_ushort(__float2half_rn(c.z));
        o.w = __half_as_ushort(__float2half_rn(c.w));
        reinterpret_cast<ushort4 *>(tile)[idx] = o;
    } else {
        reinterpret_cast<float4 *>(tile)[idx] = c;
    }
}

// Krita Rec.709 HSY lightness & saturation helpers (matching KoColorSpaceMaths.h HSYType)
__device__ __forceinline__ float getLightnessHSY(float r, float g, float b)
{
    return 0.299f * r + 0.587f * g + 0.114f * b;
}

__device__ __forceinline__ float getSatHSY(float r, float g, float b)
{
    return fmaxf(r, fmaxf(g, b)) - fminf(r, fminf(g, b));
}

__device__ __forceinline__ void clipColorHSY(float &r, float &g, float &b)
{
    const float lum = getLightnessHSY(r, g, b);
    const float n = fminf(r, fminf(g, b));
    const float x = fmaxf(r, fmaxf(g, b));
    if (n < 0.0f && (lum - n) > 1e-6f) {
        const float k = lum / (lum - n);
        r = lum + (r - lum) * k;
        g = lum + (g - lum) * k;
        b = lum + (b - lum) * k;
    }
    if (x > 1.0f && (x - lum) > 1e-6f) {
        const float k = (1.0f - lum) / (x - lum);
        r = lum + (r - lum) * k;
        g = lum + (g - lum) * k;
        b = lum + (b - lum) * k;
    }
}

__device__ __forceinline__ void setLightnessHSY(float &r, float &g, float &b, float lum)
{
    const float d = lum - getLightnessHSY(r, g, b);
    r += d;
    g += d;
    b += d;
    clipColorHSY(r, g, b);
}

__device__ __forceinline__ void setSatComp(float &minC, float &midC, float &maxC, float sat)
{
    if (maxC > minC + 1e-6f) {
        midC = ((midC - minC) * sat) / (maxC - minC);
        maxC = sat;
    } else {
        midC = 0.0f;
        maxC = 0.0f;
    }
    minC = 0.0f;
}

__device__ __forceinline__ void setSaturationHSY(float &r, float &g, float &b, float sat)
{
    if (r <= g) {
        if (g <= b) setSatComp(r, g, b, sat);
        else if (r <= b) setSatComp(r, b, g, sat);
        else setSatComp(b, r, g, sat);
    } else {
        if (r <= b) setSatComp(g, r, b, sat);
        else if (g <= b) setSatComp(g, b, r, sat);
        else setSatComp(b, g, r, sat);
    }
}

__device__ __forceinline__ float composeSeparableChannel(int mode, float s, float d, bool isFloatFmt)
{
    const float sc = clamp01(s);
    const float dc = clamp01(d);
    switch (mode) {
    case BlendOver:
        return s;
    case BlendMultiply:
        return isFloatFmt ? (s * d) : (sc * dc);
    case BlendScreen:
        return sc + dc - sc * dc;
    case BlendOverlay:
        return (dc < 0.5f) ? (2.0f * sc * dc) : (1.0f - 2.0f * (1.0f - sc) * (1.0f - dc));
    case BlendHardLight:
        return (sc < 0.5f) ? (2.0f * sc * dc) : (1.0f - 2.0f * (1.0f - sc) * (1.0f - dc));
    case BlendSoftLight:
        return (sc > 0.5f)
            ? (dc + (2.0f * sc - 1.0f) * (sqrtf(dc) - dc))
            : (dc - (1.0f - 2.0f * sc) * dc * (1.0f - dc));
    case BlendSoftLightSvg: {
        if (sc > 0.5f) {
            const float D = (dc > 0.25f) ? sqrtf(dc) : (((16.0f * dc - 12.0f) * dc + 4.0f) * dc);
            return dc + (2.0f * sc - 1.0f) * (D - dc);
        }
        return dc - (1.0f - 2.0f * sc) * dc * (1.0f - dc);
    }
    case BlendVividLight: {
        if (sc < 0.5f) {
            if (sc <= 1e-6f) return (dc >= 1.0f - 1e-6f) ? 1.0f : 0.0f;
            return clamp01(1.0f - (1.0f - dc) / (2.0f * sc));
        }
        if (sc >= 1.0f - 1e-6f) return (dc <= 1e-6f) ? 0.0f : 1.0f;
        return clamp01(dc / (2.0f * (1.0f - sc)));
    }
    case BlendLinearLight:
        return clamp01(dc + 2.0f * sc - 1.0f);
    case BlendPinLight:
        return fmaxf(2.0f * sc - 1.0f, fminf(dc, 2.0f * sc));
    case BlendHardMix:
        return (sc + dc > 1.0f) ? 1.0f : 0.0f;
    case BlendAdd:
        return isFloatFmt ? (s + d) : clamp01(sc + dc);
    case BlendColorDodge:
        if (sc >= 1.0f - 1e-6f) return (dc <= 1e-6f) ? 0.0f : 1.0f;
        return isFloatFmt ? fmaxf(0.0f, d / (1.0f - sc)) : clamp01(dc / (1.0f - sc));
    case BlendColorBurn:
        if (dc >= 1.0f - 1e-6f) return 1.0f;
        if (sc <= 1e-6f) return 0.0f;
        return 1.0f - clamp01((1.0f - dc) / sc);
    case BlendLinearBurn:
        return isFloatFmt ? (sc + d - 1.0f) : clamp01(sc + dc - 1.0f);
    case BlendDarken:
        return fminf(s, d);
    case BlendLighten:
        return fmaxf(s, d);
    case BlendDifference:
        return fabsf(d - s);
    case BlendExclusion:
        return clamp01(dc + sc - 2.0f * sc * dc);
    case BlendSubtract:
        return isFloatFmt ? fmaxf(0.0f, d - s) : clamp01(dc - sc);
    case BlendDivide:
        if (dc <= 1e-6f) return 0.0f;
        if (sc <= 1e-6f) return 1.0f;
        return clamp01(dc / sc);
    case BlendGrainMerge:
        return clamp01(dc + sc - 0.5f);
    case BlendGrainExtract:
        return clamp01(dc - sc + 0.5f);
    case BlendInverseSubtract:
        return isFloatFmt ? fmaxf(0.0f, s - d) : clamp01(sc - dc);
    case BlendAllanon:
        return clamp01(0.5f * (sc + dc));
    case BlendGammaDark:
        return (sc <= 1e-6f) ? 0.0f : clamp01(powf(fmaxf(0.0f, dc), 1.0f / fmaxf(1e-4f, sc)));
    case BlendGammaLight:
        return clamp01(powf(fmaxf(0.0f, dc), fmaxf(0.0f, sc)));
    case BlendGlow:
        return (dc >= 0.99999f) ? 1.0f : clamp01((sc * sc) / fmaxf(1.0f - dc, 1e-6f));
    case BlendReflect:
        return (sc >= 0.99999f) ? 1.0f : clamp01((dc * dc) / fmaxf(1.0f - sc, 1e-6f));
    case BlendHardOverlay:
        return (sc <= 0.5f)
            ? clamp01(dc * 2.0f * sc)
            : ((sc >= 0.99999f) ? 1.0f : clamp01(dc / fmaxf(2.0f * (1.0f - sc), 1e-6f)));
    default:
        return s;
    }
}

__device__ __forceinline__ void composeRgbChannels(int mode, float sr, float sg, float sb,
                                                   float dr, float dg, float db,
                                                   float &or_, float &og, float &ob, bool isFloatFmt)
{
    if (mode >= BlendColor && mode <= BlendTangentNormalmap) {
        float r = clamp01(dr), g = clamp01(dg), b = clamp01(db);
        const float sR = clamp01(sr), sG = clamp01(sg), sB = clamp01(sb);
        switch (mode) {
        case BlendColor: {
            const float lum = getLightnessHSY(r, g, b);
            r = sR; g = sG; b = sB;
            setLightnessHSY(r, g, b, lum);
            break;
        }
        case BlendHue: {
            const float sat = getSatHSY(r, g, b);
            const float lum = getLightnessHSY(r, g, b);
            r = sR; g = sG; b = sB;
            setSaturationHSY(r, g, b, sat);
            setLightnessHSY(r, g, b, lum);
            break;
        }
        case BlendSaturation: {
            const float sat = getSatHSY(sR, sG, sB);
            const float lum = getLightnessHSY(r, g, b);
            setSaturationHSY(r, g, b, sat);
            setLightnessHSY(r, g, b, lum);
            break;
        }
        case BlendLuminosity: {
            setLightnessHSY(r, g, b, getLightnessHSY(sR, sG, sB));
            break;
        }
        case BlendTint: {
            const float light = getLightnessHSY(r, g, b);
            const float invL = 1.0f - light;
            r = light + sR * invL;
            g = light + sG * invL;
            b = light + sB * invL;
            break;
        }
        case BlendDarkerColor: {
            if (getLightnessHSY(r, g, b) > getLightnessHSY(sR, sG, sB)) {
                r = sR; g = sG; b = sB;
            }
            break;
        }
        case BlendLighterColor: {
            if (getLightnessHSY(r, g, b) < getLightnessHSY(sR, sG, sB)) {
                r = sR; g = sG; b = sB;
            }
            break;
        }
        case BlendTangentNormalmap: {
            r = clamp01(sR + (r - 0.5f));
            g = clamp01(sG + (g - 0.5f));
            b = clamp01(sB + (b - 1.0f));
            break;
        }
        default:
            break;
        }
        or_ = fmaxf(0.0f, r);
        og = fmaxf(0.0f, g);
        ob = fmaxf(0.0f, b);
    } else {
        or_ = composeSeparableChannel(mode, sr, dr, isFloatFmt);
        og = composeSeparableChannel(mode, sg, dg, isFloatFmt);
        ob = composeSeparableChannel(mode, sb, db, isFloatFmt);
    }
}

// Exact Krita KoCompositeOpAlphaDarken (Creamy & Hard)
__device__ __forceinline__ void applyAlphaDarken(float4 src, float maskVal, float opacity, float flow,
                                                 float avgOpacity, int isCreamy, float4 &dst)
{
    const float op = isCreamy ? opacity : (opacity * flow);
    const float avgOp = isCreamy ? avgOpacity : (avgOpacity * flow);
    const float mskAlpha = maskVal * src.w;
    const float srcAlpha = mskAlpha * op;
    const float dstAlpha = dst.w;

    if (dstAlpha > 1e-7f) {
        dst.x = lerpF(dst.x, src.x, srcAlpha);
        dst.y = lerpF(dst.y, src.y, srcAlpha);
        dst.z = lerpF(dst.z, src.z, srcAlpha);
    } else if (mskAlpha > 0.0f) {
        dst.x = src.x;
        dst.y = src.y;
        dst.z = src.z;
    }

    float fullFlowAlpha;
    if (avgOp > op) {
        const float revBlend = (avgOp > 1e-7f) ? fminf(1.0f, dstAlpha / avgOp) : 0.0f;
        fullFlowAlpha = (avgOp > dstAlpha) ? lerpF(srcAlpha, avgOp, revBlend) : dstAlpha;
    } else {
        fullFlowAlpha = (op > dstAlpha) ? lerpF(dstAlpha, op, mskAlpha) : dstAlpha;
    }

    if (flow >= 0.999999f) {
        dst.w = fullFlowAlpha;
    } else {
        const float zeroFlow = isCreamy ? dstAlpha : (srcAlpha + dstAlpha - srcAlpha * dstAlpha);
        dst.w = lerpF(zeroFlow, fullFlowAlpha, flow);
    }
}

// Full Krita KoCompositeOpGeneric / Over / Erase / Greater / Copy blend with channelMask + maskAlpha
__device__ __forceinline__ void applyGeneralBlend(int mode,
                                                  float4 src,
                                                  float maskAlpha,
                                                  float opacity,
                                                  uint8_t channelMask,
                                                  bool isFloatFmt,
                                                  float4 &dst)
{
    if (mode == BlendCopy) {
        const float w = clamp01(maskAlpha * opacity);
        if (w <= 0.0f) return;
        if (channelMask & 1u) dst.x = lerpF(dst.x, src.x, w);
        if (channelMask & 2u) dst.y = lerpF(dst.y, src.y, w);
        if (channelMask & 4u) dst.z = lerpF(dst.z, src.z, w);
        if (channelMask & 8u) dst.w = lerpF(dst.w, src.w, w);
        return;
    }

    if (mode == BlendErase) {
        const float eraseA = clamp01(src.w * maskAlpha * opacity);
        if (eraseA > 0.0f && (channelMask & 8u)) {
            dst.w *= (1.0f - eraseA);
        }
        return;
    }

    if (mode == BlendBehind) {
        const float sa = clamp01(src.w * maskAlpha * opacity);
        if (sa <= 1e-7f) return;
        const float da = clamp01(dst.w);
        if (da >= 0.999999f) return;
        const float outA = da + sa * (1.0f - da);
        if (outA > 1e-7f) {
            const float invA = 1.0f / outA;
            const float sKeep = sa * (1.0f - da);
            if (channelMask & 1u) dst.x = (dst.x * da + src.x * sKeep) * invA;
            if (channelMask & 2u) dst.y = (dst.y * da + src.y * sKeep) * invA;
            if (channelMask & 4u) dst.z = (dst.z * da + src.z * sKeep) * invA;
            if (channelMask & 8u) dst.w = outA;
        }
        return;
    }

    if (mode == BlendDestinationIn) {
        const float sa = clamp01(src.w * maskAlpha * opacity);
        if (channelMask & 8u) dst.w = clamp01(dst.w * sa);
        return;
    }

    if (mode == BlendDestinationAtop) {
        const float sa = clamp01(src.w * maskAlpha * opacity);
        const float da = clamp01(dst.w);
        if (sa <= 1e-7f) {
            if (channelMask & 8u) dst.w = 0.0f;
            return;
        }
        const float invSa = 1.0f / sa;
        const float dKeep = da * sa;
        const float sKeep = sa * (1.0f - da);
        if (channelMask & 1u) dst.x = (dst.x * dKeep + src.x * sKeep) * invSa;
        if (channelMask & 2u) dst.y = (dst.y * dKeep + src.y * sKeep) * invSa;
        if (channelMask & 4u) dst.z = (dst.z * dKeep + src.z * sKeep) * invSa;
        if (channelMask & 8u) dst.w = sa;
        return;
    }

    const float sa = clamp01(src.w * maskAlpha * opacity);
    if (sa <= 1e-7f) {
        return;
    }
    const float da = clamp01(dst.w);
    const bool alphaLocked = ((channelMask & 8u) == 0u);

    if (mode == BlendGreater) {
        if (da >= 0.999999f) return;
        const float wSig = 1.0f / (1.0f + expf(-40.0f * (da - sa)));
        float a = fmaxf(da, clamp01(da * wSig + sa * (1.0f - wSig)));
        const float fakeOp = 1.0f - (1.0f - a) / (1.0f - da + 1e-7f);
        if (a > 1e-7f) {
            if (da > 1e-7f) {
                const float nr = lerpF(dst.x * da, src.x, fakeOp) / a;
                const float ng = lerpF(dst.y * da, src.y, fakeOp) / a;
                const float nb = lerpF(dst.z * da, src.z, fakeOp) / a;
                if (channelMask & 1u) dst.x = nr;
                if (channelMask & 2u) dst.y = ng;
                if (channelMask & 4u) dst.z = nb;
            } else if (!alphaLocked) {
                if (channelMask & 1u) dst.x = src.x;
                if (channelMask & 2u) dst.y = src.y;
                if (channelMask & 4u) dst.z = src.z;
            }
        }
        if (!alphaLocked) dst.w = a;
        return;
    }

    if (alphaLocked) {
        if (da > 1e-7f) {
            float cr, cg, cb;
            composeRgbChannels(mode, src.x, src.y, src.z, dst.x, dst.y, dst.z, cr, cg, cb, isFloatFmt);
            if (channelMask & 1u) dst.x = lerpF(dst.x, cr, sa);
            if (channelMask & 2u) dst.y = lerpF(dst.y, cg, sa);
            if (channelMask & 4u) dst.z = lerpF(dst.z, cb, sa);
        }
        return;
    }

    if (da <= 1e-7f) {
        if (channelMask & 1u) dst.x = src.x;
        if (channelMask & 2u) dst.y = src.y;
        if (channelMask & 4u) dst.z = src.z;
        dst.w = sa;
        return;
    }

    // Fast path for pure OVER
    if (mode == BlendOver && channelMask == CHANNEL_MASK_ALL) {
        const float outA = sa + da * (1.0f - sa);
        const float w = sa / fmaxf(outA, 1e-7f);
        dst.x = dst.x + (src.x - dst.x) * w;
        dst.y = dst.y + (src.y - dst.y) * w;
        dst.z = dst.z + (src.z - dst.z) * w;
        dst.w = outA;
        return;
    }

    float cr, cg, cb;
    composeRgbChannels(mode, src.x, src.y, src.z, dst.x, dst.y, dst.z, cr, cg, cb, isFloatFmt);

    const float outA = sa + da - sa * da;
    if (outA > 1e-7f) {
        // SVG/PDF/Pigment unpremultiplied blend: (cf*sa*da + src*sa*(1-da) + dst*da*(1-sa)) / outA
        const float wCf = (sa * da) / outA;
        const float wSrc = (sa * (1.0f - da)) / outA;
        const float wDst = (da * (1.0f - sa)) / outA;
        if (channelMask & 1u) dst.x = cr * wCf + src.x * wSrc + dst.x * wDst;
        if (channelMask & 2u) dst.y = cg * wCf + src.y * wSrc + dst.y * wDst;
        if (channelMask & 4u) dst.z = cb * wCf + src.z * wSrc + dst.z * wDst;
    }
    dst.w = outA;
}

__device__ __forceinline__ float hash01(uint32_t x, uint32_t y, uint32_t seed)
{
    uint32_t h = x * 374761393u + y * 668265263u + seed * 2246822519u;
    h = (h ^ (h >> 13)) * 1274126177u;
    h ^= (h >> 16);
    return float(h & 0x00FFFFFFu) * (1.0f / 16777215.0f);
}

__device__ __forceinline__ float evalAnalyticMask(const GpuDabParams &p, int px, int py)
{
    if (px < p.minX || px >= p.maxX || py < p.minY || py >= p.maxY) {
        return 0.0f;
    }
    const float dx = float(px) - p.centerX;
    const float dy = float(py) - p.centerY;

    float xr = dx * p.cosAngle - dy * p.sinAngle;
    float yr = fabsf(dx * p.sinAngle + dy * p.cosAngle);

    if (p.spikes > 2) {
        // Fold angle into primary wedge matching KisMaskGenerator::fixRotation
        float angle = atan2f(yr, xr);
        if (angle < 0.0f) angle += 6.28318530718f;
        const float sector = 6.28318530718f / float(p.spikes);
        while (angle > sector) {
            const float sx = xr, sy = yr;
            xr = p.spikeCos * sx + p.spikeSin * sy;
            yr = p.spikeCos * sy - p.spikeSin * sx;
            angle -= sector;
        }
        yr = fabsf(yr);
    }

    if (p.randomness > 0.0f) {
        const float jitter = 1.0f + p.randomness * (hash01(uint32_t(px), uint32_t(py), p.randomSeed) - 0.5f);
        xr *= jitter;
        yr *= jitter;
    }

    float opacity = 0.0f;
    if (p.shapeType == 0) {
        // CIRCLE / ELLIPSE
        if (p.fadeMode == 1) {
            // KisGaussCircleMaskGenerator
            const float dist = sqrtf(xr * xr + (yr * p.gaussYCoef) * (yr * p.gaussYCoef));
            const float rMax = 1.0f / fmaxf(p.xcoef, 1e-7f);
            if (dist > rMax + 1.0f) return 0.0f;
            const float dScaled = dist * p.gaussDistFactor;
            opacity = clamp01(p.gaussAlphaFactor * (erff(dScaled + p.gaussCenter) - erff(dScaled - p.gaussCenter)));
        } else if (p.fadeMode == 2 && p.d_softCurveLut != nullptr) {
            // KisCurveCircleMaskGenerator: curveData maps normalized squared distance -> opacity directly
            const float n = (xr * p.xcoef) * (xr * p.xcoef) + (yr * p.ycoef) * (yr * p.ycoef);
            if (n > 1.0f) return 0.0f;
            const float pos = clamp01(n) * 255.0f;
            const int i0 = min(254, max(0, int(pos)));
            const float frac = pos - float(i0);
            const float curveVal = lerpF(p.d_softCurveLut[i0], p.d_softCurveLut[i0 + 1], frac);
            opacity = clamp01(curveVal);
            if (p.antialiasEdges) {
                const float ax = fabsf(xr) + 1.0f;
                const float ay = fabsf(yr) + 1.0f;
                const float na = (ax * p.xcoef) * (ax * p.xcoef) + (ay * p.ycoef) * (ay * p.ycoef);
                if (na > 1.0f) {
                    opacity *= clamp01((1.0f - n) / fmaxf(na - n, 1e-6f));
                }
            }
        } else {
            // KisCircleMaskGenerator (Default)
            const float nx = xr * p.xcoef;
            const float ny = yr * p.ycoef;
            const float n = nx * nx + ny * ny;
            if (n > 1.0f) return 0.0f;
            const float ax = p.antialiasEdges ? (fabsf(xr) + 1.0f) : fabsf(xr);
            const float ay = p.antialiasEdges ? (fabsf(yr) + 1.0f) : fabsf(yr);
            const float nfx = ax * p.transformedFadeX;
            const float nfy = ay * p.transformedFadeY;
            const float nf = nfx * nfx + nfy * nfy;
            if (nf < 1.0f) {
                opacity = 1.0f;
            } else {
                opacity = clamp01(1.0f - (n * (nf - 1.0f)) / fmaxf(nf - n, 1e-6f));
            }
        }
    } else {
        // RECTANGLE
        const float nx = fabsf(xr) * p.xcoef;
        const float ny = fabsf(yr) * p.ycoef;
        if (nx > 1.0f || ny > 1.0f) return 0.0f;
        const float ax = p.antialiasEdges ? (fabsf(xr) + 1.0f) : fabsf(xr);
        const float ay = p.antialiasEdges ? (fabsf(yr) + 1.0f) : fabsf(yr);
        const float fx = ax * p.transformedFadeX;
        const float fy = ay * p.transformedFadeY;
        const float ox = (fx <= 1.0f) ? 1.0f : clamp01((1.0f - nx) / fmaxf(1.0f - nx / fx, 1e-6f));
        const float oy = (fy <= 1.0f) ? 1.0f : clamp01((1.0f - ny) / fmaxf(1.0f - ny / fy, 1e-6f));
        opacity = ox * oy;
    }

    if (p.density < 0.9999f && opacity > 0.0f) {
        if (hash01(uint32_t(px) ^ 0x9E3779B9u, uint32_t(py), p.randomSeed) > p.density) {
            return 0.0f;
        }
    }
    if (p.sharpnessThreshold >= 0.0f) {
        opacity = (opacity >= p.sharpnessThreshold) ? 1.0f : 0.0f;
    }
    return opacity;
}

__device__ __forceinline__ float applyPatternTextureOp(int op, float src, float dst, float strength, int softTex)
{
    const float invStr = 1.0f - strength;
    const float effSrc = softTex ? (src + invStr - src * invStr) : src;
    const float effDst = softTex ? dst : (dst * strength);
    switch (op) {
    case MaskingMult:
        return clamp01(effSrc * effDst);
    case MaskingDarken:
        return fminf(effSrc, effDst);
    case MaskingOverlay:
        return clamp01(effDst < 0.5f ? (2.0f * effSrc * effDst) : (1.0f - 2.0f * (1.0f - effSrc) * (1.0f - effDst)));
    case MaskingDodge:
        if (effSrc >= 0.99999f) return 1.0f;
        return clamp01(effDst / fmaxf(1.0f - effSrc, 1e-6f));
    case MaskingBurn:
        if (effSrc <= 1e-6f) return 0.0f;
        return clamp01(1.0f - (1.0f - effDst) / fmaxf(effSrc, 1e-6f));
    case MaskingLinearBurn:
        return clamp01(effSrc + effDst - 1.0f);
    case MaskingLinearDodge:
        return clamp01(effSrc + effDst);
    case MaskingHardMix:
        return (effSrc + effDst >= 1.0f) ? 1.0f : 0.0f;
    case MaskingHardMixSofter:
        return clamp01(3.0f * effDst - 2.0f * (1.0f - effSrc));
    case MaskingSubtract:
        return clamp01(effDst - effSrc);
    case MaskingHeight:
    case MaskingHeightPs: {
        const float modDst = dst * (1.0f + strength);
        const float ss = src * strength;
        return clamp01(fmaxf(modDst * (1.0f - ss), modDst - ss));
    }
    case MaskingLinearHeight:
    case MaskingLinearHeightPs: {
        const float modDst = dst * (1.0f + strength);
        return clamp01(modDst - src * strength);
    }
    default:
        return dst;
    }
}

template<int FMT>
__device__ __forceinline__ bool evalDabSample(const GpuDabParams &p, int px, int py, float4 &outColor, float &outMask)
{
    if (px < p.minX || px >= p.maxX || py < p.minY || py >= p.maxY) {
        return false;
    }
    bool hit = false;
    if (p.dabKind == DabAnalyticMask) {
        const float m = evalAnalyticMask(p, px, py);
        if (m > 0.0f) {
            outColor = make_float4(p.paintColor[0], p.paintColor[1], p.paintColor[2], p.paintColor[3]);
            outMask = m;
            hit = true;
        }
    } else if (p.dabKind == DabTextureTip) {
        const float dx = (float(px) + 0.5f) - p.tipInvCenterX;
        const float dy = (float(py) + 0.5f) - p.tipInvCenterY;
        const float u = 0.5f + dx * p.tipDuDx + dy * p.tipDuDy;
        const float v = 0.5f + dx * p.tipDvDx + dy * p.tipDvDy;
        if (u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f) {
            const float4 tip = tex2D<float4>(p.tipTex, u, v);
            float alpha = tip.w;
            if (p.softness != 1.0f && p.softness > 0.0f) {
                alpha = powf(clamp01(alpha), 1.0f / fmaxf(0.05f, p.softness));
            }
            if (p.sharpnessThreshold >= 0.0f) {
                alpha = (alpha >= p.sharpnessThreshold) ? 1.0f : 0.0f;
            }
            if (alpha > 0.0f) {
                if (p.tipApplication == 2) {
                    outColor = make_float4(tip.x, tip.y, tip.z, 1.0f);
                    outMask = alpha;
                } else if (p.tipApplication == 1) {
                    float r = p.paintColor[0], g = p.paintColor[1], b = p.paintColor[2];
                    const float tipLum = getLightnessHSY(tip.x, tip.y, tip.z);
                    const float delta = (tipLum - 0.5f) * 2.0f * p.lightnessStrength;
                    setLightnessHSY(r, g, b, clamp01(getLightnessHSY(r, g, b) + delta));
                    outColor = make_float4(r, g, b, p.paintColor[3]);
                    outMask = alpha;
                } else {
                    outColor = make_float4(p.paintColor[0], p.paintColor[1], p.paintColor[2], p.paintColor[3]);
                    outMask = alpha;
                }
                hit = true;
            }
        }
    } else if (p.dabKind == DabUploadedBuffer && p.d_uploadedDab != nullptr) {
        const int lx = px - p.uploadedX;
        const int ly = py - p.uploadedY;
        if (lx >= 0 && lx < p.uploadedW && ly >= 0 && ly < p.uploadedH) {
            const int off = ly * p.uploadedW + lx;
            outColor = loadPx<FMT>(p.d_uploadedDab, off);
            outMask = p.d_uploadedMaskU8 ? (float(p.d_uploadedMaskU8[off]) * (1.0f / 255.0f)) : 1.0f;
            hit = (outColor.w * outMask) > 0.0f;
        }
    }

    if (!hit) return false;

    if (p.patternOp != MaskingNone && p.patternTex != 0 && p.patternW > 0 && p.patternH > 0) {
        const float pu = (float(px - p.patternOffX) + 0.5f) / float(p.patternW);
        const float pv = (float(py - p.patternOffY) + 0.5f) / float(p.patternH);
        const float texVal = tex2D<float>(p.patternTex, pu, pv);
        outMask = applyPatternTextureOp(p.patternOp, texVal, outMask, p.patternStrength, p.patternSoftTexturing);
        if (outMask <= 0.0f) return false;
    }
    return true;
}

__device__ __forceinline__ float applyMaskingBrushOp(int op, float src, float dst)
{
    switch (op) {
    case MaskingMult:
        return clamp01(src * dst);
    case MaskingDarken:
        return fminf(src, dst);
    case MaskingOverlay:
        return clamp01(dst < 0.5f ? (2.0f * src * dst) : (1.0f - 2.0f * (1.0f - src) * (1.0f - dst)));
    case MaskingDodge:
        if (src >= 0.99999f) return 1.0f;
        return clamp01(dst / fmaxf(1.0f - src, 1e-6f));
    case MaskingBurn:
        if (src <= 1e-6f) return 0.0f;
        return clamp01(1.0f - (1.0f - dst) / fmaxf(src, 1e-6f));
    case MaskingLinearBurn:
        return clamp01(src + dst - 1.0f);
    case MaskingLinearDodge:
        return clamp01(src + dst);
    case MaskingHardMix:
        return (src + dst >= 1.0f) ? 1.0f : 0.0f;
    case MaskingHardMixSofter:
        return clamp01(3.0f * dst - 2.0f * (1.0f - src));
    case MaskingSubtract:
        return clamp01(dst - src);
    default:
        return dst;
    }
}

template<int FMT>
__global__ void stampAndCompositeMacroTilesKernel(const GpuMacroTileStrokeJob *jobs, GpuDabParams p)
{
    const int tx = blockIdx.x * blockDim.x + threadIdx.x;
    const int ty = blockIdx.y * blockDim.y + threadIdx.y;
    if (tx >= MACRO_TILE_DIM || ty >= MACRO_TILE_DIM) {
        return;
    }

    const GpuMacroTileStrokeJob &job = jobs[blockIdx.z];
    const int px = job.originX + tx;
    const int py = job.originY + ty;
    const int idx = ty * MACRO_TILE_DIM + tx;
    constexpr bool isFloatFmt = (FMT == FmtRGBA16F || FMT == FmtRGBA32F);

    const float selMask = job.selectionTile ? (float(job.selectionTile[idx]) * (1.0f / 255.0f)) : 1.0f;
    float4 activePx = loadPx<FMT>(job.activeTile, idx);
    float4 layerEffectivePx = activePx;

    if (p.hasIndirect) {
        float4 indPx = loadPx<FMT>(job.indirectTile, idx);
        float maskBrushVal = job.maskingBrushTile ? (float(job.maskingBrushTile[idx]) * (1.0f / 255.0f)) : 0.0f;

        if (p.dabKind != DabNone) {
            float4 dabCol;
            float dabMask = 0.0f;
            if (evalDabSample<FMT>(p, px, py, dabCol, dabMask)) {
                if (p.stampToMaskingTile && job.maskingBrushTile != nullptr) {
                    // Masking brush stamps into Alpha8 maskingBrushTile (GrayA8 gray*alpha)
                    float4 mPx = make_float4(1.0f, 1.0f, 1.0f, maskBrushVal);
                    const float grayVal = clamp01(0.299f * dabCol.x + 0.587f * dabCol.y + 0.114f * dabCol.z);
                    float4 mSrc = make_float4(1.0f, 1.0f, 1.0f, grayVal * dabCol.w);
                    if (p.indirectBlendMode == BlendAlphaDarken) {
                        applyAlphaDarken(mSrc, dabMask, p.dabOpacity, p.dabFlow, p.averageOpacity, p.creamyAlphaDarken, mPx);
                    } else {
                        applyGeneralBlend(p.indirectBlendMode, mSrc, dabMask, p.dabOpacity * p.dabFlow, CHANNEL_MASK_ALL, false, mPx);
                    }
                    maskBrushVal = clamp01(mPx.w);
                    job.maskingBrushTile[idx] = static_cast<uint8_t>(__float2uint_rn(maskBrushVal * 255.0f));
                } else {
                    if (p.indirectBlendMode == BlendAlphaDarken) {
                        applyAlphaDarken(dabCol, dabMask, p.dabOpacity, p.dabFlow, p.averageOpacity, p.creamyAlphaDarken, indPx);
                    } else {
                        applyGeneralBlend(p.indirectBlendMode, dabCol, dabMask, p.dabOpacity * p.dabFlow, CHANNEL_MASK_ALL, isFloatFmt, indPx);
                    }
                    storePx<FMT>(job.indirectTile, idx, indPx);
                }
            }
        }
        if (p.maskingBrushOp != MaskingNone && job.maskingBrushTile != nullptr) {
            indPx.w = applyMaskingBrushOp(p.maskingBrushOp, maskBrushVal, indPx.w);
        }
        // Preview indirect target onto active layer (applying selection, alpha lock, and stroke blend mode)
        applyGeneralBlend(p.strokeBlendMode, indPx, selMask, p.strokeOpacity, p.strokeChannelMask, isFloatFmt, layerEffectivePx);
    } else {
        // Build-up mode: paint directly into activeTile
        if (p.dabKind != DabNone && selMask > 0.0f) {
            float4 dabCol;
            float dabMask = 0.0f;
            if (evalDabSample<FMT>(p, px, py, dabCol, dabMask)) {
                const float effMask = dabMask * selMask;
                if (p.strokeBlendMode == BlendAlphaDarken) {
                    applyAlphaDarken(dabCol, effMask, p.dabOpacity, p.dabFlow, p.averageOpacity, p.creamyAlphaDarken, activePx);
                } else {
                    applyGeneralBlend(p.strokeBlendMode, dabCol, effMask, p.dabOpacity * p.dabFlow, p.strokeChannelMask, isFloatFmt, activePx);
                }
                storePx<FMT>(job.activeTile, idx, activePx);
                layerEffectivePx = activePx;
            }
        }
    }

    if (job.projTile != nullptr) {
        if (job.layerTransMask != nullptr) {
            layerEffectivePx.w *= float(job.layerTransMask[idx]) * (1.0f / 255.0f);
        }

        float4 projPx = job.belowTile
            ? loadPx<FMT>(job.belowTile, idx)
            : make_float4(p.defaultBgPixel[0], p.defaultBgPixel[1], p.defaultBgPixel[2], p.defaultBgPixel[3]);

        applyGeneralBlend(p.layerBlendMode, layerEffectivePx, 1.0f, p.layerOpacity, p.layerChannelMask, isFloatFmt, projPx);

        for (int i = 0; i < job.numAboveLayers; ++i) {
            const GpuAboveLayerRef &ab = job.above[i];
            if (ab.tile != nullptr) {
                float4 abPx = loadPx<FMT>(ab.tile, idx);
                const float tm = ab.transMask ? (float(ab.transMask[idx]) * (1.0f / 255.0f)) : 1.0f;
                applyGeneralBlend(ab.blendMode, abPx, tm, ab.opacity, ab.channelMask, isFloatFmt, projPx);
            }
        }

        storePx<FMT>(job.projTile, idx, projPx);
    }
}

template<int FMT>
__global__ void composeLayerIntoBackdropKernel(const GpuBackdropComposeJob *jobs,
                                               int blendMode,
                                               float opacity,
                                               uint8_t channelMask)
{
    const int tx = blockIdx.x * blockDim.x + threadIdx.x;
    const int ty = blockIdx.y * blockDim.y + threadIdx.y;
    if (tx >= MACRO_TILE_DIM || ty >= MACRO_TILE_DIM) return;

    const GpuBackdropComposeJob &job = jobs[blockIdx.z];
    if (!job.dstTile || !job.srcTile) return;

    const int idx = ty * MACRO_TILE_DIM + tx;
    constexpr bool isFloatFmt = (FMT == FmtRGBA16F || FMT == FmtRGBA32F);
    float4 dst = loadPx<FMT>(job.dstTile, idx);
    float4 src = loadPx<FMT>(job.srcTile, idx);
    const float tm = job.srcTransMask ? (float(job.srcTransMask[idx]) * (1.0f / 255.0f)) : 1.0f;
    applyGeneralBlend(blendMode, src, tm, opacity, channelMask, isFloatFmt, dst);
    storePx<FMT>(job.dstTile, idx, dst);
}

template<int FMT>
__global__ void commitIndirectToActiveKernel(const GpuCommitIndirectJob *jobs,
                                             int blendMode,
                                             float opacity,
                                             uint8_t channelMask,
                                             int maskingBrushOp)
{
    const int tx = blockIdx.x * blockDim.x + threadIdx.x;
    const int ty = blockIdx.y * blockDim.y + threadIdx.y;
    if (tx >= MACRO_TILE_DIM || ty >= MACRO_TILE_DIM) return;

    const GpuCommitIndirectJob &job = jobs[blockIdx.z];
    if (!job.activeTile || !job.indirectTile) return;

    const int idx = ty * MACRO_TILE_DIM + tx;
    constexpr bool isFloatFmt = (FMT == FmtRGBA16F || FMT == FmtRGBA32F);
    float4 dst = loadPx<FMT>(job.activeTile, idx);
    float4 src = loadPx<FMT>(job.indirectTile, idx);
    if (maskingBrushOp != MaskingNone && job.maskingBrushTile != nullptr) {
        const float maskVal = float(job.maskingBrushTile[idx]) * (1.0f / 255.0f);
        src.w = applyMaskingBrushOp(maskingBrushOp, maskVal, src.w);
    }
    const float sel = job.selectionTile ? (float(job.selectionTile[idx]) * (1.0f / 255.0f)) : 1.0f;
    applyGeneralBlend(blendMode, src, sel, opacity, channelMask, isFloatFmt, dst);
    storePx<FMT>(job.activeTile, idx, dst);
}

template<int FMT>
__global__ void colorSmudgeCarryUpdateKernel(float4 *carryBuf,
                                             const uint8_t *const *srcTiles,
                                             int tableOriginCol,
                                             int tableOriginRow,
                                             int tableCols,
                                             int tableRows,
                                             GpuSmudgeParams sp,
                                             GpuDabParams maskParams,
                                             uint8_t *outDabPixels,
                                             uint8_t *outMaskU8)
{
    const int lx = blockIdx.x * blockDim.x + threadIdx.x;
    const int ly = blockIdx.y * blockDim.y + threadIdx.y;
    if (lx >= sp.carryWidth || ly >= sp.carryHeight) return;

    const int off = ly * sp.carryWidth + lx;
    const int dstX = sp.dstRectX + lx;
    const int dstY = sp.dstRectY + ly;
    const int srcX = dstX + sp.srcOffsetX;
    const int srcY = dstY + sp.srcOffsetY;

    const int col = (srcX >> 8) - tableOriginCol;
    const int row = (srcY >> 8) - tableOriginRow;
    float4 canvasPx = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
    if (col >= 0 && row >= 0 && col < tableCols && row < tableRows) {
        const uint8_t *tile = srcTiles[row * tableCols + col];
        if (tile) {
            canvasPx = loadPx<FMT>(tile, (srcY & (MACRO_TILE_DIM - 1)) * MACRO_TILE_DIM + (srcX & (MACRO_TILE_DIM - 1)));
        }
    }

    float4 carry = carryBuf[off];
    // Blend picked-up canvas color with carry buffer according to smudgeRate
    carry.x = lerpF(canvasPx.x, carry.x, sp.smudgeRate);
    carry.y = lerpF(canvasPx.y, carry.y, sp.smudgeRate);
    carry.z = lerpF(canvasPx.z, carry.z, sp.smudgeRate);
    carry.w = sp.smearAlpha ? lerpF(canvasPx.w, carry.w, sp.smudgeRate) : fmaxf(canvasPx.w, carry.w);

    // Mix foreground paintColor according to colorRate
    if (sp.colorRate > 0.0f) {
        carry.x = lerpF(carry.x, sp.paintColor[0], sp.colorRate);
        carry.y = lerpF(carry.y, sp.paintColor[1], sp.colorRate);
        carry.z = lerpF(carry.z, sp.paintColor[2], sp.colorRate);
        carry.w = fmaxf(carry.w, sp.colorRate * sp.paintColor[3]);
    }
    carryBuf[off] = carry;

    float4 dummyCol;
    float maskVal = 0.0f;
    evalDabSample<FMT>(maskParams, dstX, dstY, dummyCol, maskVal);

    storePx<FMT>(outDabPixels, off, carry);
    outMaskU8[off] = static_cast<uint8_t>(__float2uint_rn(clamp01(maskVal * sp.opacity) * 255.0f));
}

} // namespace

void launchStampAndCompositeMacroTiles(const GpuMacroTileStrokeJob *d_jobs,
                                       int numJobs,
                                       const GpuDabParams &params,
                                       cudaStream_t stream)
{
    if (numJobs <= 0) return;
    const dim3 block(16, 16, 1);
    const dim3 grid(MACRO_TILE_DIM / 16, MACRO_TILE_DIM / 16, numJobs);
    switch (params.colorFmt) {
    case FmtBGRA8:   stampAndCompositeMacroTilesKernel<FmtBGRA8><<<grid, block, 0, stream>>>(d_jobs, params); break;
    case FmtBGRA16:  stampAndCompositeMacroTilesKernel<FmtBGRA16><<<grid, block, 0, stream>>>(d_jobs, params); break;
    case FmtRGBA16F: stampAndCompositeMacroTilesKernel<FmtRGBA16F><<<grid, block, 0, stream>>>(d_jobs, params); break;
    case FmtRGBA32F: stampAndCompositeMacroTilesKernel<FmtRGBA32F><<<grid, block, 0, stream>>>(d_jobs, params); break;
    default: break;
    }
}

void launchComposeLayerIntoBackdrop(const GpuBackdropComposeJob *d_jobs,
                                    int numJobs,
                                    int colorFmt,
                                    int blendMode,
                                    float opacity,
                                    uint8_t channelMask,
                                    cudaStream_t stream)
{
    if (numJobs <= 0) return;
    const dim3 block(16, 16, 1);
    const dim3 grid(MACRO_TILE_DIM / 16, MACRO_TILE_DIM / 16, numJobs);
    switch (colorFmt) {
    case FmtBGRA8:   composeLayerIntoBackdropKernel<FmtBGRA8><<<grid, block, 0, stream>>>(d_jobs, blendMode, opacity, channelMask); break;
    case FmtBGRA16:  composeLayerIntoBackdropKernel<FmtBGRA16><<<grid, block, 0, stream>>>(d_jobs, blendMode, opacity, channelMask); break;
    case FmtRGBA16F: composeLayerIntoBackdropKernel<FmtRGBA16F><<<grid, block, 0, stream>>>(d_jobs, blendMode, opacity, channelMask); break;
    case FmtRGBA32F: composeLayerIntoBackdropKernel<FmtRGBA32F><<<grid, block, 0, stream>>>(d_jobs, blendMode, opacity, channelMask); break;
    default: break;
    }
}

void launchCommitIndirectToActive(const GpuCommitIndirectJob *d_jobs,
                                  int numJobs,
                                  int colorFmt,
                                  int blendMode,
                                  float opacity,
                                  uint8_t channelMask,
                                  int maskingBrushOp,
                                  cudaStream_t stream)
{
    if (numJobs <= 0) return;
    const dim3 block(16, 16, 1);
    const dim3 grid(MACRO_TILE_DIM / 16, MACRO_TILE_DIM / 16, numJobs);
    switch (colorFmt) {
    case FmtBGRA8:   commitIndirectToActiveKernel<FmtBGRA8><<<grid, block, 0, stream>>>(d_jobs, blendMode, opacity, channelMask, maskingBrushOp); break;
    case FmtBGRA16:  commitIndirectToActiveKernel<FmtBGRA16><<<grid, block, 0, stream>>>(d_jobs, blendMode, opacity, channelMask, maskingBrushOp); break;
    case FmtRGBA16F: commitIndirectToActiveKernel<FmtRGBA16F><<<grid, block, 0, stream>>>(d_jobs, blendMode, opacity, channelMask, maskingBrushOp); break;
    case FmtRGBA32F: commitIndirectToActiveKernel<FmtRGBA32F><<<grid, block, 0, stream>>>(d_jobs, blendMode, opacity, channelMask, maskingBrushOp); break;
    default: break;
    }
}

void launchColorSmudgeCarryUpdate(float4 *d_carryBuf,
                                  const uint8_t *const *d_srcMacroTiles,
                                  int tableOriginCol,
                                  int tableOriginRow,
                                  int tableCols,
                                  int tableRows,
                                  const GpuSmudgeParams &sp,
                                  const GpuDabParams &maskParams,
                                  uint8_t *d_outDabPixels,
                                  uint8_t *d_outMaskU8,
                                  cudaStream_t stream)
{
    if (sp.carryWidth <= 0 || sp.carryHeight <= 0) return;
    const dim3 block(16, 16, 1);
    const dim3 grid((sp.carryWidth + 15) / 16, (sp.carryHeight + 15) / 16, 1);
    switch (sp.colorFmt) {
    case FmtBGRA8:
        colorSmudgeCarryUpdateKernel<FmtBGRA8><<<grid, block, 0, stream>>>(
            d_carryBuf, d_srcMacroTiles, tableOriginCol, tableOriginRow, tableCols, tableRows, sp, maskParams, d_outDabPixels, d_outMaskU8);
        break;
    case FmtBGRA16:
        colorSmudgeCarryUpdateKernel<FmtBGRA16><<<grid, block, 0, stream>>>(
            d_carryBuf, d_srcMacroTiles, tableOriginCol, tableOriginRow, tableCols, tableRows, sp, maskParams, d_outDabPixels, d_outMaskU8);
        break;
    case FmtRGBA16F:
        colorSmudgeCarryUpdateKernel<FmtRGBA16F><<<grid, block, 0, stream>>>(
            d_carryBuf, d_srcMacroTiles, tableOriginCol, tableOriginRow, tableCols, tableRows, sp, maskParams, d_outDabPixels, d_outMaskU8);
        break;
    case FmtRGBA32F:
        colorSmudgeCarryUpdateKernel<FmtRGBA32F><<<grid, block, 0, stream>>>(
            d_carryBuf, d_srcMacroTiles, tableOriginCol, tableOriginRow, tableCols, tableRows, sp, maskParams, d_outDabPixels, d_outMaskU8);
        break;
    default:
        break;
    }
}

} // namespace KisCuda
