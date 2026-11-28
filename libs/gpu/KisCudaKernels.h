/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *
 *  Pure C++17 / CUDA interface (no Qt headers) so nvcc and g++ share types cleanly.
 */
#ifndef KIS_CUDA_KERNELS_H
#define KIS_CUDA_KERNELS_H

#include <cstddef>
#include <cstdint>
#include <cuda_runtime.h>

namespace KisCuda {

constexpr int MACRO_TILE_DIM = 256;
constexpr int MACRO_TILE_PIXELS = MACRO_TILE_DIM * MACRO_TILE_DIM;

struct TileCompositeJob {
    int originX;
    int originY;
    uint8_t *layerTile;        // Active layer 256x256 macro-tile in VRAM (read/write)
    const uint8_t *belowTile;  // Pre-baked visible stack below active layer (nullable)
    const uint8_t *aboveTile;  // Pre-baked visible stack above active layer (nullable)
    uint8_t *projTile;         // Output 256x256 projection macro-tile in VRAM (nullable)
};

struct CircleDabParams {
    float centerX;
    float centerY;
    float invRadiusX;
    float invRadiusY;
    float cosAngle;
    float sinAngle;
    float hardness;       // 0..1 (1 = hard edge, 0.5 = soft fade)
    float effectiveAlpha; // opacity * flow (0..1)
    float layerOpacity;   // active layer opacity (0..1)
    int minX;
    int minY;
    int maxX;
    int maxY;
    uint8_t colorU8[4];   // Krita BGRA8
    uint16_t colorU16[4]; // Krita BGRA16
    float colorF32[4];    // Normalized [0..1] or linear float channels
};

// Fill a batch of newly allocated 256x256 VRAM macro-tiles with a pixel pattern.
void launchFillMacroTiles(uint8_t *const *d_tiles,
                          int numTiles,
                          const uint8_t *pixelBytes,
                          int bytesPerPixel,
                          cudaStream_t stream);

// Fused RGBA8 (BGRA8 in Krita memory) analytic circle dab + 3-plane layer compositor.
void launchCircleDabAndCompositeU8(const TileCompositeJob *d_jobs,
                                   int numJobs,
                                   const CircleDabParams &dab,
                                   cudaStream_t stream);

// Fused RGBA16 (BGRA16 in Krita memory) analytic circle dab + 3-plane layer compositor.
void launchCircleDabAndCompositeU16(const TileCompositeJob *d_jobs,
                                    int numJobs,
                                    const CircleDabParams &dab,
                                    cudaStream_t stream);

// Copy a 256x256 BGRA8 VRAM macro-tile directly into a mapped OpenGL RGBA8 texture surface (zero PCIe traffic).
void launchBlitMacroTileBgra8ToGLSurfaceRgba8(const uint8_t *d_srcBgra8,
                                              cudaSurfaceObject_t dstSurface,
                                              int dstOffsetX,
                                              int dstOffsetY,
                                              int copyWidth,
                                              int copyHeight,
                                              cudaStream_t stream);

} // namespace KisCuda

#endif // KIS_CUDA_KERNELS_H
