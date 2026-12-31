/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  Pure C++/CUDA header (no Qt/KF6/Eigen headers).
 */
#ifndef KIS_GPU_IMAGE_OPS_KERNELS_H
#define KIS_GPU_IMAGE_OPS_KERNELS_H

#include <cstdint>
#include <cuda_runtime.h>

namespace KisCuda
{

constexpr int FmtAlpha8Op = 4; // 1 B/px Alpha8 mask/selection

struct ProjectiveTransformParams {
    int colorFmt;      // FmtBGRA8, FmtBGRA16, FmtRGBA16F, FmtRGBA32F
    int srcOriginX;
    int srcOriginY;
    int srcW;
    int srcH;
    int dstOriginX;
    int dstOriginY;
    int dstW;
    int dstH;
    int nearestNeighbor; // 1 = nearest, 0 = bilinear
    // 3x3 inverse projective matrix (row-major):
    // sx_h = m00*dx + m01*dy + m02
    // sy_h = m10*dx + m11*dy + m12
    // sw_h = m20*dx + m21*dy + m22
    float invM[9];
};

struct GpuMacroTileTransformJob {
    uint8_t *dstTile;
    int originX;
    int originY;
};

void launchProjectiveTransform(cudaTextureObject_t srcPremulTex,
                               uint8_t *d_dst,
                               const ProjectiveTransformParams &params,
                               cudaStream_t stream,
                               uint8_t *d_activeTiles = nullptr,
                               int tileCols = 0);

void launchProjectiveTransformMacroTiles(cudaTextureObject_t srcPremulTex,
                                         const GpuMacroTileTransformJob *d_jobs,
                                         int numJobs,
                                         const ProjectiveTransformParams &params,
                                         cudaStream_t stream);

void launchProjectiveTransformRaw(const uint8_t *d_srcRaw,
                                  uint8_t *d_dst,
                                  const ProjectiveTransformParams &params,
                                  cudaStream_t stream);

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
                            int horizontal, // 1 = H pass, 0 = V pass
                            cudaStream_t stream);

void launchUnpackToPremulFloat4(const uint8_t *d_src,
                                 float4 *d_dstPremul,
                                 int count,
                                 int colorFmt,
                                 cudaStream_t stream);

void launchPackFromPremulFloat4(const float4 *d_srcPremul,
                                const uint8_t *d_origDst,
                                uint8_t *d_dst,
                                int count,
                                int colorFmt,
                                uint8_t channelMask,
                                cudaStream_t stream);

enum GpuColorFilterOp : int {
    ColorFilterHsv = 0,          // HSV / HSL / HSI / HSY relative adjustment
    ColorFilterInvert = 1,       // RGB Invert
    ColorFilterDesaturate = 2,   // 6 desaturation modes
    ColorFilterColorBalance = 3, // Shadows / Midtones / Highlights + preserve luminosity
    ColorFilterThreshold = 4,    // Binary luma threshold
    ColorFilterPosterize = 5,    // Steps quantization
    ColorFilterAscCdl = 6,       // Slope, Offset, Power
    ColorFilterNormalize = 7,    // Normal map unit-vector normalize
    ColorFilterColorToAlpha = 8, // Color to Alpha (lineart extraction)
    ColorFilterDodgeBurn = 9     // Dodge (subType 0..2) / Burn (subType 3..5)
};

struct GpuColorFilterParams {
    int op;        // GpuColorFilterOp
    int colorFmt;  // FmtBGRA8, FmtBGRA16, FmtRGBA16F, FmtRGBA32F
    int subType;   // HSV: 0..3; Desat: 0..5; ColorBalance: preserveLuma (0/1)
    float p0;      // HSV: dh [-1,1]; Threshold: cutoff [0,1]
    float p1;      // HSV: ds [-1,1]
    float p2;      // HSV: dv [-1,1]
    float lumaR;
    float lumaG;
    float lumaB;
    float cbShadows[3];    // R(cyan-red), G(magenta-green), B(yellow-blue)
    float cbMidtones[3];
    float cbHighlights[3];
};

void launchColorFilter(uint8_t *d_pixels,
                       int count,
                       const GpuColorFilterParams &params,
                       cudaStream_t stream);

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
                      cudaStream_t stream);

void launchChannelLutFilter(uint8_t *d_pixels,
                            int count,
                            int colorFmt,
                            const float *d_lutRGBA4x256, // 4 * 256 floats: [R0..255, G0..255, B0..255, A0..255]
                            cudaStream_t stream);

constexpr int MAX_WARP_POINTS = 64;

struct GpuWarpParams {
    int colorFmt;      // FmtBGRA8, FmtBGRA16, FmtRGBA16F, FmtRGBA32F, FmtAlpha8Op
    int warpType;      // 0 = Affine, 1 = Rigid, 2 = Similitude
    int srcOriginX;
    int srcOriginY;
    int srcW;
    int srcH;
    int dstOriginX;
    int dstOriginY;
    int dstW;
    int dstH;
    int numPoints;
    float alpha;
    // Inverse mapping: transf (dst) -> orig (src)
    float dstPtsX[MAX_WARP_POINTS];
    float dstPtsY[MAX_WARP_POINTS];
    float srcPtsX[MAX_WARP_POINTS];
    float srcPtsY[MAX_WARP_POINTS];
};

void launchWarpTransform(cudaTextureObject_t srcPremulTex,
                         uint8_t *d_dst,
                         const GpuWarpParams &params,
                         cudaStream_t stream,
                         uint8_t *d_activeTiles = nullptr,
                         int tileCols = 0);

void launchWarpTransformMacroTiles(cudaTextureObject_t srcPremulTex,
                                   const GpuMacroTileTransformJob *d_jobs,
                                   int numJobs,
                                   const GpuWarpParams &params,
                                   cudaStream_t stream);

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
                         cudaStream_t stream);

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
                    cudaStream_t stream);

void launchLightnessLutFilter(uint8_t *d_pixels,
                              int count,
                              int colorFmt,
                              const float *d_lut256,
                              cudaStream_t stream);

void launchGradientMap(uint8_t *d_pixels,
                       int count,
                       int colorFmt,
                       const float4 *d_gradLut256,
                       float lumaR,
                       float lumaG,
                       float lumaB,
                       int nearest,
                       cudaStream_t stream);

struct GpuGradientFillParams {
    int colorFmt;    // FmtBGRA8, FmtBGRA16, FmtRGBA16F, FmtRGBA32F
    int originX;
    int originY;
    int width;
    int height;
    int shape;       // 0=Linear, 1=BiLinear, 2=Radial, 3=Square, 4=Conical, 5=ConicalSym
    int repeat;      // 0=None, 1=Forwards, 2=Alternate
    int reverse;     // 0 or 1
    int copyMode;    // 1=COMPOSITE_COPY, 0=COMPOSITE_OVER
    float opacity;   // 0..1
    float startX;
    float startY;
    float endX;
    float endY;
};

void launchGradientFill(uint8_t *d_dst,
                        const float4 *d_gradLut1024,
                        const GpuGradientFillParams &params,
                        cudaStream_t stream);

struct GpuRandomNoiseParams {
    int colorFmt;
    int originX;
    int originY;
    int width;
    int height;
    int grayscale;
    float threshold;
    float opacity;
    uint64_t seedThreshold;
    uint64_t seedRed;
    uint64_t seedGreen;
    uint64_t seedBlue;
};

void launchRandomNoise(uint8_t *d_pixels,
                       const GpuRandomNoiseParams &params,
                       cudaStream_t stream);

struct GpuWaveParams {
    int colorFmt;
    int srcOriginX;
    int srcOriginY;
    int srcW;
    int srcH;
    int dstOriginX;
    int dstOriginY;
    int dstW;
    int dstH;
    int hWavelength;
    int hShift;
    int hAmplitude;
    int hShape;
    int vWavelength;
    int vShift;
    int vAmplitude;
    int vShape;
};

void launchWaveFilter(const float4 *d_srcPremul,
                      uint8_t *d_dst,
                      const GpuWaveParams &params,
                      cudaStream_t stream);

struct GpuOilPaintParams {
    int colorFmt;
    int srcW;
    int srcH;
    int dstW;
    int dstH;
    int radius;
    int smoothness;
    float lumaR;
    float lumaG;
    float lumaB;
};

void launchOilPaint(const uint8_t *d_src,
                    uint8_t *d_dst,
                    const GpuOilPaintParams &params,
                    cudaStream_t stream);

struct GpuHistogramParams {
    int colorFmt;        // FmtBGRA8, FmtBGRA16, FmtRGBA16F, FmtRGBA32F
    int mode;            // 0 = native 4ch RGBA, 1 = generic 3ch RGB, 2 = generic 3ch CIE Lab (D50)
    int skipTransparent; // 0 or 1
    float viewFrom;      // usually 0.0f
    float viewWidth;     // usually 1.0f
};

// d_outBuf layout: [4 * 256 bins (uint32_t), 4 outLeft (uint32_t), 4 outRight (uint32_t), 1 totalCount (uint32_t)]
// Total size = (1024 + 4 + 4 + 1) * sizeof(uint32_t) = 1033 * 4 bytes.
void launchHistogram(const uint8_t *d_pixels,
                     int count,
                     uint32_t *d_outBuf,
                     const GpuHistogramParams &params,
                     cudaStream_t stream);

struct GpuFloodFillParams {
    int colorFmt;        // FmtBGRA8, FmtBGRA16, FmtRGBA16F, FmtRGBA32F
    int width;
    int height;
    int seedX;           // relative to boundingRect
    int seedY;
    int threshold;       // 0..255
    int softness;        // 0..100 (100 - opacitySpread)
    int untilColor;      // 0 = match refColor, 1 = fill until refColor (boundary)
    float refRgba[4];    // reference color (normalized 0..1)
};

// Stock-exact colour selection: difference as KoColorSpace::differenceA
// on LCMS LabA16 (LcmsColorSpace), byte compare at threshold 1
// (KisColorSelectionPolicies::SlowDifferencePolicy), stock opacity formulas.
struct GpuFloodFillLabParams {
    int width;
    int height;
    int seedX;
    int seedY;
    int threshold;
    int softness;
    int untilColor;
    int pixelSize;           // raw source bytes per pixel (<= 16)
    uint16_t refLab[4];      // LabA16 of the reference colour
    int refOpacity;          // opacityU8 of the reference colour
    uint8_t refRaw[16];
};

void launchFloodFillMatchLab(const uint8_t *d_raw,
                             const uint16_t *d_lab,
                             const uint8_t *d_opacity,
                             uint8_t *d_match,
                             uint8_t *d_reach,
                             const GpuFloodFillLabParams &params,
                             cudaStream_t stream);

void launchFloodFillMatchMask(const uint8_t *d_src,
                              uint8_t *d_match,
                              uint8_t *d_reach,
                              const GpuFloodFillParams &params,
                              cudaStream_t stream);

// Extract 8-bit opacity channel from BGRA8 raw buffer directly on GPU.
void launchExtractOpacityBGRA8(const uint8_t *d_raw,
                               uint8_t *d_opacity,
                               int count,
                               cudaStream_t stream);

// Connected component of the seed among pixels with match > 0 (4-connected),
// by 2-level shared-memory tile CCL + seam-pruned path-halving union-find.
// Writes outMask = match inside the component, 0 elsewhere, the component's
// bounding box, and optionally marks active 64x64 tiles (tileCols = (w+63)/64).
void launchFloodFillUnionFind(const uint8_t *d_match,
                              int *d_parent,
                              uint8_t *d_outMask,
                              int width,
                              int height,
                              int seedIndex,
                              int *d_seedRoot,
                              int *d_bbox4,
                              cudaStream_t stream,
                              uint8_t *d_activeTiles = nullptr);

// Circular disk grow (radius > 0) or shrink (radius < 0) on an Alpha8 mask
// within ROI [rx, rx+rw) x [ry, ry+rh) of a full-image (fullW x fullH) mask.
// Updates d_activeTiles (if non-null) for every 64x64 tile with non-zero output.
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
                              cudaStream_t stream);

// Separable Gaussian feather on an Alpha8 mask within ROI [rx, rx+rw) x [ry, ry+rh).
// Uses d_tmpMask (fullW x fullH) for the intermediate pass and updates d_activeTiles.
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
                                cudaStream_t stream);

void launchFloodFillBlockStep(const uint8_t *d_match,
                              uint8_t *d_reach,
                              int width,
                              int height,
                              int *d_changed,
                              cudaStream_t stream);

void launchFloodFillFinalizeMask(const uint8_t *d_match,
                                 const uint8_t *d_reach,
                                 uint8_t *d_outMask,
                                 int width,
                                 int height,
                                 int *d_bbox4, // [minX, minY, maxX, maxY]
                                 cudaStream_t stream);

void launchFloodFillCompositeColor(uint8_t *d_dst,
                                   const uint8_t *d_mask,
                                   int count,
                                   int colorFmt,
                                   const float fillRgba[4],
                                   float opacity,
                                   int copyMode,
                                   cudaStream_t stream,
                                   int channelMask = 0x0F);   // bit0 R, bit1 G, bit2 B, bit3 A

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
                                     int channelMask = 0x0F);

/// Exact 1:1 circular disc dilate/erode for 1-byte U8 alpha/selection devices
/// (matches KisGaussianKernel::createDilateMatrix + applyErodeU8).
/// When `erode != 0`, fuses the 255-v inversion into both read and write in a single pass.
void launchDilateOrErodeDiscU8(const uint8_t *d_src,
                               uint8_t *d_dst,
                               int width,
                               int height,
                               float radius,
                               int erode,
                               cudaStream_t stream);

} // namespace KisCuda

#endif // KIS_GPU_IMAGE_OPS_KERNELS_H
