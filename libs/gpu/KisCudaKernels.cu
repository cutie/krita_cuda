/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisCudaKernels.h"

#include <cuda_fp16.h>

#include <cmath>
#include <cstring>

namespace KisCuda {

namespace {

__device__ __forceinline__ float evalCircleMask(const CircleDabParams &dab, int px, int py)
{
    if (px < dab.minX || px >= dab.maxX || py < dab.minY || py >= dab.maxY) {
        return 0.0f;
    }
    const float dx = (float(px) + 0.5f) - dab.centerX;
    const float dy = (float(py) + 0.5f) - dab.centerY;

    const float rx = (dx * dab.cosAngle + dy * dab.sinAngle) * dab.invRadiusX;
    const float ry = (-dx * dab.sinAngle + dy * dab.cosAngle) * dab.invRadiusY;
    const float dist = sqrtf(rx * rx + ry * ry);
    if (dist >= 1.0f) {
        return 0.0f;
    }
    const float h = fminf(0.999f, fmaxf(0.001f, dab.hardness));
    if (dist <= h) {
        return dab.effectiveAlpha;
    }
    const float t = (1.0f - dist) / (1.0f - h);
    // Smooth hermite falloff matching Krita soft brush fade
    return dab.effectiveAlpha * (t * t * (3.0f - 2.0f * t));
}

// Unpremultiplied Porter-Duff OVER matching KoCompositeOpOver (channels: 0=B, 1=G, 2=R, 3=A)
__device__ __forceinline__ void blendOverNorm(const float src[4], float srcAlphaScale, float dst[4])
{
    const float sa = src[3] * srcAlphaScale;
    if (sa <= 0.0f) {
        return;
    }
    const float da = dst[3];
    if (sa >= 0.999999f || da <= 0.0f) {
        dst[0] = src[0];
        dst[1] = src[1];
        dst[2] = src[2];
        dst[3] = sa + da * (1.0f - sa);
        return;
    }
    const float outA = sa + da * (1.0f - sa);
    if (outA <= 1e-7f) {
        dst[0] = dst[1] = dst[2] = dst[3] = 0.0f;
        return;
    }
    const float w = sa / outA;
    dst[0] = dst[0] + (src[0] - dst[0]) * w;
    dst[1] = dst[1] + (src[1] - dst[1]) * w;
    dst[2] = dst[2] + (src[2] - dst[2]) * w;
    dst[3] = outA;
}

__global__ void fillMacroTilesKernel(uint8_t *const *tiles, uint64_t patternLo, uint64_t patternHi, int bytesPerPixel)
{
    const int tx = blockIdx.x * blockDim.x + threadIdx.x;
    const int ty = blockIdx.y * blockDim.y + threadIdx.y;
    const int tileIdx = blockIdx.z;
    if (tx >= MACRO_TILE_DIM || ty >= MACRO_TILE_DIM) {
        return;
    }
    const int pixIdx = ty * MACRO_TILE_DIM + tx;
    uint8_t *dst = tiles[tileIdx] + size_t(pixIdx) * bytesPerPixel;
    if (bytesPerPixel == 4) {
        *reinterpret_cast<uint32_t *>(dst) = static_cast<uint32_t>(patternLo);
    } else if (bytesPerPixel == 8) {
        *reinterpret_cast<uint64_t *>(dst) = patternLo;
    } else if (bytesPerPixel == 16) {
        uint64_t *dst64 = reinterpret_cast<uint64_t *>(dst);
        dst64[0] = patternLo;
        dst64[1] = patternHi;
    } else {
        const uint8_t *pat = reinterpret_cast<const uint8_t *>(&patternLo);
        for (int b = 0; b < bytesPerPixel; ++b) {
            dst[b] = pat[b & 7];
        }
    }
}

__global__ void circleDabAndCompositeU8Kernel(const TileCompositeJob *jobs, CircleDabParams dab)
{
    const int tx = blockIdx.x * blockDim.x + threadIdx.x;
    const int ty = blockIdx.y * blockDim.y + threadIdx.y;
    if (tx >= MACRO_TILE_DIM || ty >= MACRO_TILE_DIM) {
        return;
    }

    const TileCompositeJob job = jobs[blockIdx.z];
    const int px = job.originX + tx;
    const int py = job.originY + ty;
    const int pixOffset = ty * MACRO_TILE_DIM + tx;

    uint32_t *layerPtr = reinterpret_cast<uint32_t *>(job.layerTile) + pixOffset;
    uint32_t packedLayer = *layerPtr;

    constexpr float inv255 = 1.0f / 255.0f;
    float layerPx[4] = {
        float(packedLayer & 0xFFu) * inv255,
        float((packedLayer >> 8) & 0xFFu) * inv255,
        float((packedLayer >> 16) & 0xFFu) * inv255,
        float((packedLayer >> 24) & 0xFFu) * inv255,
    };

    const float dabAlpha = evalCircleMask(dab, px, py);
    if (dabAlpha > 0.0f) {
        float src[4] = {
            float(dab.colorU8[0]) * inv255,
            float(dab.colorU8[1]) * inv255,
            float(dab.colorU8[2]) * inv255,
            (float(dab.colorU8[3]) * inv255),
        };
        blendOverNorm(src, dabAlpha, layerPx);

        const uint32_t b = __float2uint_rn(fminf(255.0f, fmaxf(0.0f, layerPx[0] * 255.0f)));
        const uint32_t g = __float2uint_rn(fminf(255.0f, fmaxf(0.0f, layerPx[1] * 255.0f)));
        const uint32_t r = __float2uint_rn(fminf(255.0f, fmaxf(0.0f, layerPx[2] * 255.0f)));
        const uint32_t a = __float2uint_rn(fminf(255.0f, fmaxf(0.0f, layerPx[3] * 255.0f)));
        *layerPtr = b | (g << 8) | (r << 16) | (a << 24);
    }

    if (job.projTile != nullptr) {
        float outPx[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        if (job.belowTile != nullptr) {
            const uint32_t pb = reinterpret_cast<const uint32_t *>(job.belowTile)[pixOffset];
            outPx[0] = float(pb & 0xFFu) * inv255;
            outPx[1] = float((pb >> 8) & 0xFFu) * inv255;
            outPx[2] = float((pb >> 16) & 0xFFu) * inv255;
            outPx[3] = float((pb >> 24) & 0xFFu) * inv255;
        }

        blendOverNorm(layerPx, dab.layerOpacity, outPx);

        if (job.aboveTile != nullptr) {
            const uint32_t pa = reinterpret_cast<const uint32_t *>(job.aboveTile)[pixOffset];
            float abovePx[4] = {
                float(pa & 0xFFu) * inv255,
                float((pa >> 8) & 0xFFu) * inv255,
                float((pa >> 16) & 0xFFu) * inv255,
                float((pa >> 24) & 0xFFu) * inv255,
            };
            blendOverNorm(abovePx, 1.0f, outPx);
        }

        const uint32_t b = __float2uint_rn(fminf(255.0f, fmaxf(0.0f, outPx[0] * 255.0f)));
        const uint32_t g = __float2uint_rn(fminf(255.0f, fmaxf(0.0f, outPx[1] * 255.0f)));
        const uint32_t r = __float2uint_rn(fminf(255.0f, fmaxf(0.0f, outPx[2] * 255.0f)));
        const uint32_t a = __float2uint_rn(fminf(255.0f, fmaxf(0.0f, outPx[3] * 255.0f)));
        reinterpret_cast<uint32_t *>(job.projTile)[pixOffset] = b | (g << 8) | (r << 16) | (a << 24);
    }
}

__global__ void circleDabAndCompositeU16Kernel(const TileCompositeJob *jobs, CircleDabParams dab)
{
    const int tx = blockIdx.x * blockDim.x + threadIdx.x;
    const int ty = blockIdx.y * blockDim.y + threadIdx.y;
    if (tx >= MACRO_TILE_DIM || ty >= MACRO_TILE_DIM) {
        return;
    }

    const TileCompositeJob job = jobs[blockIdx.z];
    const int px = job.originX + tx;
    const int py = job.originY + ty;
    const int pixOffset = ty * MACRO_TILE_DIM + tx;

    ushort4 *layerPtr = reinterpret_cast<ushort4 *>(job.layerTile) + pixOffset;
    ushort4 rawLayer = *layerPtr;

    constexpr float inv65535 = 1.0f / 65535.0f;
    float layerPx[4] = {
        float(rawLayer.x) * inv65535,
        float(rawLayer.y) * inv65535,
        float(rawLayer.z) * inv65535,
        float(rawLayer.w) * inv65535,
    };

    const float dabAlpha = evalCircleMask(dab, px, py);
    if (dabAlpha > 0.0f) {
        float src[4] = {
            float(dab.colorU16[0]) * inv65535,
            float(dab.colorU16[1]) * inv65535,
            float(dab.colorU16[2]) * inv65535,
            float(dab.colorU16[3]) * inv65535,
        };
        blendOverNorm(src, dabAlpha, layerPx);

        ushort4 updated;
        updated.x = static_cast<uint16_t>(__float2uint_rn(fminf(65535.0f, fmaxf(0.0f, layerPx[0] * 65535.0f))));
        updated.y = static_cast<uint16_t>(__float2uint_rn(fminf(65535.0f, fmaxf(0.0f, layerPx[1] * 65535.0f))));
        updated.z = static_cast<uint16_t>(__float2uint_rn(fminf(65535.0f, fmaxf(0.0f, layerPx[2] * 65535.0f))));
        updated.w = static_cast<uint16_t>(__float2uint_rn(fminf(65535.0f, fmaxf(0.0f, layerPx[3] * 65535.0f))));
        *layerPtr = updated;
    }

    if (job.projTile != nullptr) {
        float outPx[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        if (job.belowTile != nullptr) {
            const ushort4 pb = reinterpret_cast<const ushort4 *>(job.belowTile)[pixOffset];
            outPx[0] = float(pb.x) * inv65535;
            outPx[1] = float(pb.y) * inv65535;
            outPx[2] = float(pb.z) * inv65535;
            outPx[3] = float(pb.w) * inv65535;
        }

        blendOverNorm(layerPx, dab.layerOpacity, outPx);

        if (job.aboveTile != nullptr) {
            const ushort4 pa = reinterpret_cast<const ushort4 *>(job.aboveTile)[pixOffset];
            float abovePx[4] = {
                float(pa.x) * inv65535,
                float(pa.y) * inv65535,
                float(pa.z) * inv65535,
                float(pa.w) * inv65535,
            };
            blendOverNorm(abovePx, 1.0f, outPx);
        }

        ushort4 outU16;
        outU16.x = static_cast<uint16_t>(__float2uint_rn(fminf(65535.0f, fmaxf(0.0f, outPx[0] * 65535.0f))));
        outU16.y = static_cast<uint16_t>(__float2uint_rn(fminf(65535.0f, fmaxf(0.0f, outPx[1] * 65535.0f))));
        outU16.z = static_cast<uint16_t>(__float2uint_rn(fminf(65535.0f, fmaxf(0.0f, outPx[2] * 65535.0f))));
        outU16.w = static_cast<uint16_t>(__float2uint_rn(fminf(65535.0f, fmaxf(0.0f, outPx[3] * 65535.0f))));
        reinterpret_cast<ushort4 *>(job.projTile)[pixOffset] = outU16;
    }
}

__global__ void blitBgra8ToGLSurfaceRgba8Kernel(const uint32_t *srcBgra8,
                                                cudaSurfaceObject_t dstSurface,
                                                int dstOffsetX,
                                                int dstOffsetY,
                                                int copyWidth,
                                                int copyHeight)
{
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= copyWidth || y >= copyHeight) {
        return;
    }
    const uint32_t bgra = srcBgra8[y * MACRO_TILE_DIM + x];
    uchar4 rgba;
    rgba.x = static_cast<uint8_t>((bgra >> 16) & 0xFFu);
    rgba.y = static_cast<uint8_t>((bgra >> 8) & 0xFFu);
    rgba.z = static_cast<uint8_t>(bgra & 0xFFu);
    rgba.w = static_cast<uint8_t>((bgra >> 24) & 0xFFu);
    surf2Dwrite(rgba, dstSurface, (dstOffsetX + x) * int(sizeof(uchar4)), dstOffsetY + y);
}

} // namespace

void launchFillMacroTiles(uint8_t *const *d_tiles,
                          int numTiles,
                          const uint8_t *pixelBytes,
                          int bytesPerPixel,
                          cudaStream_t stream)
{
    if (numTiles <= 0) {
        return;
    }
    uint64_t lo = 0, hi = 0;
    if (pixelBytes != nullptr) {
        std::memcpy(&lo, pixelBytes, bytesPerPixel < 8 ? bytesPerPixel : 8);
        if (bytesPerPixel > 8) {
            std::memcpy(&hi, pixelBytes + 8, bytesPerPixel - 8 < 8 ? bytesPerPixel - 8 : 8);
        }
    }
    const dim3 block(16, 16, 1);
    const dim3 grid(MACRO_TILE_DIM / 16, MACRO_TILE_DIM / 16, numTiles);
    fillMacroTilesKernel<<<grid, block, 0, stream>>>(d_tiles, lo, hi, bytesPerPixel);
}

void launchCircleDabAndCompositeU8(const TileCompositeJob *d_jobs,
                                   int numJobs,
                                   const CircleDabParams &dab,
                                   cudaStream_t stream)
{
    if (numJobs <= 0) {
        return;
    }
    const dim3 block(16, 16, 1);
    const dim3 grid(MACRO_TILE_DIM / 16, MACRO_TILE_DIM / 16, numJobs);
    circleDabAndCompositeU8Kernel<<<grid, block, 0, stream>>>(d_jobs, dab);
}

void launchCircleDabAndCompositeU16(const TileCompositeJob *d_jobs,
                                    int numJobs,
                                    const CircleDabParams &dab,
                                    cudaStream_t stream)
{
    if (numJobs <= 0) {
        return;
    }
    const dim3 block(16, 16, 1);
    const dim3 grid(MACRO_TILE_DIM / 16, MACRO_TILE_DIM / 16, numJobs);
    circleDabAndCompositeU16Kernel<<<grid, block, 0, stream>>>(d_jobs, dab);
}

void launchBlitMacroTileBgra8ToGLSurfaceRgba8(const uint8_t *d_srcBgra8,
                                              cudaSurfaceObject_t dstSurface,
                                              int dstOffsetX,
                                              int dstOffsetY,
                                              int copyWidth,
                                              int copyHeight,
                                              cudaStream_t stream)
{
    if (copyWidth <= 0 || copyHeight <= 0) {
        return;
    }
    const dim3 block(16, 16, 1);
    const dim3 grid((copyWidth + 15) / 16, (copyHeight + 15) / 16, 1);
    blitBgra8ToGLSurfaceRgba8Kernel<<<grid, block, 0, stream>>>(
        reinterpret_cast<const uint32_t *>(d_srcBgra8),
        dstSurface, dstOffsetX, dstOffsetY, copyWidth, copyHeight);
}

// ---------------------------------------------------------------------------
// Zero-copy canvas display seam
// ---------------------------------------------------------------------------

namespace {

template<int SRC>
__device__ __forceinline__ float4 loadSrcPixel(const uint8_t *tile, int idx)
{
    if constexpr (SRC == PresentSrcBGRA8) {
        const uchar4 v = reinterpret_cast<const uchar4 *>(tile)[idx];
        constexpr float k = 1.0f / 255.0f;
        return make_float4(v.z * k, v.y * k, v.x * k, v.w * k);
    } else if constexpr (SRC == PresentSrcBGRA16) {
        const ushort4 v = reinterpret_cast<const ushort4 *>(tile)[idx];
        constexpr float k = 1.0f / 65535.0f;
        return make_float4(v.z * k, v.y * k, v.x * k, v.w * k);
    } else if constexpr (SRC == PresentSrcRGBA16F) {
        const ushort4 v = reinterpret_cast<const ushort4 *>(tile)[idx];
        return make_float4(__half2float(__ushort_as_half(v.x)),
                           __half2float(__ushort_as_half(v.y)),
                           __half2float(__ushort_as_half(v.z)),
                           __half2float(__ushort_as_half(v.w)));
    } else {
        return reinterpret_cast<const float4 *>(tile)[idx];
    }
}

__device__ __forceinline__ unsigned int quantize(float v, float scale)
{
    return __float2uint_rn(fminf(fmaxf(v, 0.0f), 1.0f) * scale);
}

template<int DST>
__device__ __forceinline__ void storeDstPixel(cudaSurfaceObject_t surf, int x, int y, float4 c)
{
    if constexpr (DST == PresentDstRGBA8) {
        uchar4 o;
        o.x = quantize(c.x, 255.0f);
        o.y = quantize(c.y, 255.0f);
        o.z = quantize(c.z, 255.0f);
        o.w = quantize(c.w, 255.0f);
        surf2Dwrite(o, surf, x * int(sizeof(uchar4)), y);
    } else if constexpr (DST == PresentDstRGBA16) {
        ushort4 o;
        o.x = quantize(c.x, 65535.0f);
        o.y = quantize(c.y, 65535.0f);
        o.z = quantize(c.z, 65535.0f);
        o.w = quantize(c.w, 65535.0f);
        surf2Dwrite(o, surf, x * int(sizeof(ushort4)), y);
    } else if constexpr (DST == PresentDstRGBA16F) {
        ushort4 o;
        o.x = __half_as_ushort(__float2half_rn(c.x));
        o.y = __half_as_ushort(__float2half_rn(c.y));
        o.z = __half_as_ushort(__float2half_rn(c.z));
        o.w = __half_as_ushort(__float2half_rn(c.w));
        surf2Dwrite(o, surf, x * int(sizeof(ushort4)), y);
    } else {
        surf2Dwrite(c, surf, x * int(sizeof(float4)), y);
    }
}

template<int DST>
__device__ __forceinline__ float4 loadDstPixel(cudaSurfaceObject_t surf, int x, int y)
{
    if constexpr (DST == PresentDstRGBA8) {
        const uchar4 v = surf2Dread<uchar4>(surf, x * int(sizeof(uchar4)), y);
        constexpr float k = 1.0f / 255.0f;
        return make_float4(v.x * k, v.y * k, v.z * k, v.w * k);
    } else if constexpr (DST == PresentDstRGBA16) {
        const ushort4 v = surf2Dread<ushort4>(surf, x * int(sizeof(ushort4)), y);
        constexpr float k = 1.0f / 65535.0f;
        return make_float4(v.x * k, v.y * k, v.z * k, v.w * k);
    } else if constexpr (DST == PresentDstRGBA16F) {
        const ushort4 v = surf2Dread<ushort4>(surf, x * int(sizeof(ushort4)), y);
        return make_float4(__half2float(__ushort_as_half(v.x)),
                           __half2float(__ushort_as_half(v.y)),
                           __half2float(__ushort_as_half(v.z)),
                           __half2float(__ushort_as_half(v.w)));
    } else {
        return surf2Dread<float4>(surf, x * int(sizeof(float4)), y);
    }
}

template<int SRC, int DST>
__global__ void presentToGLSurfacesKernel(const PresentJob *jobs, PresentTileTable table, PresentParams p)
{
    const PresentJob job = jobs[blockIdx.z];
    const int tx = blockIdx.x * blockDim.x + threadIdx.x;
    const int ty = blockIdx.y * blockDim.y + threadIdx.y;
    if (tx >= job.w || ty >= job.h) {
        return;
    }
    const int texX = job.x0 + tx;
    const int texY = job.y0 + ty;

    // Match KisTextureTile::update() edge replication: replicate orthogonal border strips,
    // while outer border-x-border corners remain transparent zero.
    const int rawX = job.texOriginX + texX;
    const int rawY = job.texOriginY + texY;
    const bool outX = (rawX < p.clampX0 || rawX > p.clampX1);
    const bool outY = (rawY < p.clampY0 || rawY > p.clampY1);
    if (outX && outY) {
        storeDstPixel<DST>(job.surface, texX, texY, make_float4(0.0f, 0.0f, 0.0f, 0.0f));
        return;
    }

    const int imgX = min(max(rawX, p.clampX0), p.clampX1);
    const int imgY = min(max(rawY, p.clampY0), p.clampY1);

    const int col = (imgX >> 8) - table.originCol;
    const int row = (imgY >> 8) - table.originRow;

    float4 c = make_float4(p.defaultPixel[0], p.defaultPixel[1], p.defaultPixel[2], p.defaultPixel[3]);
    if (col >= 0 && row >= 0 && col < table.cols && row < table.rows) {
        const uint8_t *tile = table.d_tiles[row * table.cols + col];
        if (tile) {
            c = loadSrcPixel<SRC>(tile, (imgY & (MACRO_TILE_DIM - 1)) * MACRO_TILE_DIM + (imgX & (MACRO_TILE_DIM - 1)));
        }
    }

    if (p.lut) {
        // Unpremultiplied colour -> monitor profile through baked LittleCMS 3D LUT (alpha untouched)
        const float n = float(p.lutSize);
        const float s = (n - 1.0f) / n;
        const float o = 0.5f / n;
        const float4 m = tex3D<float4>(p.lut,
                                       fminf(fmaxf(c.x, 0.0f), 1.0f) * s + o,
                                       fminf(fmaxf(c.y, 0.0f), 1.0f) * s + o,
                                       fminf(fmaxf(c.z, 0.0f), 1.0f) * s + o);
        c.x = m.x;
        c.y = m.y;
        c.z = m.z;
        if (p.gamutWarning && m.w > 0.5f) {
            c.x = p.warningColor[0];
            c.y = p.warningColor[1];
            c.z = p.warningColor[2];
        }
    }

    storeDstPixel<DST>(job.surface, texX, texY, c);
}

template<int DST>
__global__ void downsampleMipKernel(const MipJob *jobs)
{
    const MipJob job = jobs[blockIdx.z];
    const int tx = blockIdx.x * blockDim.x + threadIdx.x;
    const int ty = blockIdx.y * blockDim.y + threadIdx.y;
    if (tx >= job.w || ty >= job.h) {
        return;
    }
    const int dx = job.x0 + tx;
    const int dy = job.y0 + ty;
    const int sx0 = min(2 * dx, job.srcW - 1);
    const int sy0 = min(2 * dy, job.srcH - 1);
    const int sx1 = min(2 * dx + 1, job.srcW - 1);
    const int sy1 = min(2 * dy + 1, job.srcH - 1);

    const float4 a = loadDstPixel<DST>(job.src, sx0, sy0);
    const float4 b = loadDstPixel<DST>(job.src, sx1, sy0);
    const float4 c = loadDstPixel<DST>(job.src, sx0, sy1);
    const float4 d = loadDstPixel<DST>(job.src, sx1, sy1);
    const float4 avg = make_float4(0.25f * (a.x + b.x + c.x + d.x),
                                   0.25f * (a.y + b.y + c.y + d.y),
                                   0.25f * (a.z + b.z + c.z + d.z),
                                   0.25f * (a.w + b.w + c.w + d.w));
    storeDstPixel<DST>(job.dst, dx, dy, avg);
}

template<int SRC>
void dispatchPresentDst(dim3 grid, dim3 block, cudaStream_t stream, const PresentJob *jobs, const PresentTileTable &t, const PresentParams &p)
{
    switch (p.dstFormat) {
    case PresentDstRGBA8:   presentToGLSurfacesKernel<SRC, PresentDstRGBA8><<<grid, block, 0, stream>>>(jobs, t, p); break;
    case PresentDstRGBA16:  presentToGLSurfacesKernel<SRC, PresentDstRGBA16><<<grid, block, 0, stream>>>(jobs, t, p); break;
    case PresentDstRGBA16F: presentToGLSurfacesKernel<SRC, PresentDstRGBA16F><<<grid, block, 0, stream>>>(jobs, t, p); break;
    case PresentDstRGBA32F: presentToGLSurfacesKernel<SRC, PresentDstRGBA32F><<<grid, block, 0, stream>>>(jobs, t, p); break;
    default: break;
    }
}

} // namespace

void launchPresentToGLSurfaces(const PresentJob *d_jobs,
                               int numJobs,
                               int maxW,
                               int maxH,
                               const PresentTileTable &table,
                               const PresentParams &params,
                               cudaStream_t stream)
{
    if (numJobs <= 0 || maxW <= 0 || maxH <= 0) {
        return;
    }
    const dim3 block(16, 16, 1);
    const dim3 grid((maxW + 15) / 16, (maxH + 15) / 16, numJobs);
    switch (params.srcFormat) {
    case PresentSrcBGRA8:   dispatchPresentDst<PresentSrcBGRA8>(grid, block, stream, d_jobs, table, params); break;
    case PresentSrcBGRA16:  dispatchPresentDst<PresentSrcBGRA16>(grid, block, stream, d_jobs, table, params); break;
    case PresentSrcRGBA16F: dispatchPresentDst<PresentSrcRGBA16F>(grid, block, stream, d_jobs, table, params); break;
    case PresentSrcRGBA32F: dispatchPresentDst<PresentSrcRGBA32F>(grid, block, stream, d_jobs, table, params); break;
    default: break;
    }
}

void launchDownsampleMipLevel(const MipJob *d_jobs,
                              int numJobs,
                              int maxW,
                              int maxH,
                              int dstFormat,
                              cudaStream_t stream)
{
    if (numJobs <= 0 || maxW <= 0 || maxH <= 0) {
        return;
    }
    const dim3 block(16, 16, 1);
    const dim3 grid((maxW + 15) / 16, (maxH + 15) / 16, numJobs);
    switch (dstFormat) {
    case PresentDstRGBA8:   downsampleMipKernel<PresentDstRGBA8><<<grid, block, 0, stream>>>(d_jobs); break;
    case PresentDstRGBA16:  downsampleMipKernel<PresentDstRGBA16><<<grid, block, 0, stream>>>(d_jobs); break;
    case PresentDstRGBA16F: downsampleMipKernel<PresentDstRGBA16F><<<grid, block, 0, stream>>>(d_jobs); break;
    case PresentDstRGBA32F: downsampleMipKernel<PresentDstRGBA32F><<<grid, block, 0, stream>>>(d_jobs); break;
    default: break;
    }
}

} // namespace KisCuda
