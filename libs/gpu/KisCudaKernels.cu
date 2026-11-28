/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisCudaKernels.h"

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

} // namespace KisCuda
