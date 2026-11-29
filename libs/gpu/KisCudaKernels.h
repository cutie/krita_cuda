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

// ---------------------------------------------------------------------------
// Zero-copy canvas display seam (Prerequisite 3)
// ---------------------------------------------------------------------------

enum PresentSrcFormat : int {
    PresentSrcBGRA8 = 0,   // Krita RGBA U8  (memory B,G,R,A)
    PresentSrcBGRA16 = 1,  // Krita RGBA U16 (memory B,G,R,A)
    PresentSrcRGBA16F = 2, // Krita RGBA F16 (memory R,G,B,A)
    PresentSrcRGBA32F = 3, // Krita RGBA F32 (memory R,G,B,A)
};

enum PresentDstFormat : int {
    PresentDstRGBA8 = 0,   // GL_RGBA8
    PresentDstRGBA16 = 1,  // GL_RGBA16
    PresentDstRGBA16F = 2, // GL_RGBA16F
    PresentDstRGBA32F = 3, // GL_RGBA32F
};

// Dense lookup table of 256x256 projection macro-tiles covering the region being presented.
struct PresentTileTable {
    const uint8_t *const *d_tiles; // [rows * cols], nullptr => defaultPixel
    int originCol;
    int originRow;
    int cols;
    int rows;
};

// One GL texture tile (level 0) to refresh.
struct PresentJob {
    cudaSurfaceObject_t surface;
    int texOriginX; // image-space coordinate of texel (0,0) (includes Krita's texture border)
    int texOriginY;
    int x0; // texel rect to write (texture space)
    int y0;
    int w;
    int h;
};

struct PresentParams {
    int srcFormat;
    int dstFormat;
    int clampX0; // image bounds (inclusive) used for Krita's edge-replication border
    int clampY0;
    int clampX1;
    int clampY1;
    float defaultPixel[4];   // normalized R,G,B,A for absent macro-tiles
    cudaTextureObject_t lut; // 3D float4 LUT (R,G,B) -> monitor RGB, 0 = identity
    int lutSize;
    // Soft-proofing gamut warning: the LUT's w is an out-of-gamut flag
    // (0/1 at grid points); above 0.5 after interpolation the pixel shows
    // the warning colour, as LCMS' alarm code would.
    int gamutWarning;
    float warningColor[3];
};

void launchPresentToGLSurfaces(const PresentJob *d_jobs,
                               int numJobs,
                               int maxW,
                               int maxH,
                               const PresentTileTable &table,
                               const PresentParams &params,
                               cudaStream_t stream);

// One mip level of one GL texture tile: 2x2 box downsample src level -> dst level.
struct MipJob {
    cudaSurfaceObject_t src;
    cudaSurfaceObject_t dst;
    int srcW; // src level dimensions
    int srcH;
    int x0;   // dst level texel rect
    int y0;
    int w;
    int h;
};

void launchDownsampleMipLevel(const MipJob *d_jobs,
                              int numJobs,
                              int maxW,
                              int maxH,
                              int dstFormat,
                              cudaStream_t stream);

} // namespace KisCuda

#endif // KIS_CUDA_KERNELS_H
