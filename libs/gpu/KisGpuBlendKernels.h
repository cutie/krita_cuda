/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *
 *  Pure C++17 / CUDA interface (no Qt/KF6 headers) for full Krita GPU brush
 *  stamping, Wash/Build-up accumulation, Color Smudge, and multi-layer compositing.
 */
#ifndef KIS_GPU_BLEND_KERNELS_H
#define KIS_GPU_BLEND_KERNELS_H

#include "KisCudaKernels.h"
#include <cstdint>
#include <cuda_runtime.h>

namespace KisCuda
{

enum GpuColorFormat : int {
    FmtBGRA8 = 0,   // Krita RGBA U8  (4 B/px: B,G,R,A)
    FmtBGRA16 = 1,  // Krita RGBA U16 (8 B/px: B,G,R,A)
    FmtRGBA16F = 2, // Krita RGBA F16 (8 B/px: R,G,B,A)
    FmtRGBA32F = 3, // Krita RGBA F32 (16 B/px: R,G,B,A)
};

enum GpuBlendMode : int {
    BlendUnsupported = -1,
    BlendOver = 0,          // COMPOSITE_OVER ("normal")
    BlendAlphaDarken = 1,   // COMPOSITE_ALPHA_DARKEN ("alphadarken")
    BlendErase = 2,         // COMPOSITE_ERASE ("erase")
    BlendGreater = 3,       // COMPOSITE_GREATER ("greater")
    BlendCopy = 4,          // COMPOSITE_COPY ("copy")
    BlendMultiply = 5,      // COMPOSITE_MULT ("multiply")
    BlendScreen = 6,        // COMPOSITE_SCREEN ("screen")
    BlendOverlay = 7,       // COMPOSITE_OVERLAY ("overlay")
    BlendHardLight = 8,     // COMPOSITE_HARD_LIGHT ("hard_light")
    BlendSoftLight = 9,     // COMPOSITE_SOFT_LIGHT_PHOTOSHOP ("soft_light")
    BlendSoftLightSvg = 10, // COMPOSITE_SOFT_LIGHT_SVG ("soft_light_svg")
    BlendVividLight = 11,   // COMPOSITE_VIVID_LIGHT ("vivid_light")
    BlendLinearLight = 12,  // COMPOSITE_LINEAR_LIGHT ("linear light")
    BlendPinLight = 13,     // COMPOSITE_PIN_LIGHT ("pin_light")
    BlendHardMix = 14,      // COMPOSITE_HARD_MIX_PHOTOSHOP ("hard_mix_photoshop")
    BlendAdd = 15,          // COMPOSITE_ADD / COMPOSITE_LINEAR_DODGE
    BlendColorDodge = 16,   // COMPOSITE_DODGE ("dodge")
    BlendColorBurn = 17,    // COMPOSITE_BURN ("burn")
    BlendLinearBurn = 18,   // COMPOSITE_LINEAR_BURN ("linear_burn")
    BlendDarken = 19,       // COMPOSITE_DARKEN ("darken")
    BlendLighten = 20,      // COMPOSITE_LIGHTEN ("lighten")
    BlendDifference = 21,   // COMPOSITE_DIFF ("diff")
    BlendExclusion = 22,    // COMPOSITE_EXCLUSION ("exclusion")
    BlendSubtract = 23,     // COMPOSITE_SUBTRACT ("subtract")
    BlendDivide = 24,       // COMPOSITE_DIVIDE ("divide")
    BlendGrainMerge = 25,   // COMPOSITE_GRAIN_MERGE ("grain_merge")
    BlendGrainExtract = 26, // COMPOSITE_GRAIN_EXTRACT ("grain_extract")
    BlendColor = 27,        // COMPOSITE_COLOR ("color")
    BlendHue = 28,          // COMPOSITE_HUE ("hue")
    BlendSaturation = 29,   // COMPOSITE_SATURATION ("saturation")
    BlendLuminosity = 30,   // COMPOSITE_LUMINIZE / LIGHTNESS / VALUE
    BlendTint = 31,         // COMPOSITE_TINT ("tint")
    BlendDarkerColor = 32,  // COMPOSITE_DARKER_COLOR ("darker color")
    BlendLighterColor = 33, // COMPOSITE_LIGHTER_COLOR ("lighter color")
    BlendTangentNormalmap = 34, // COMPOSITE_TANGENT_NORMALMAP
    BlendBehind = 35,           // COMPOSITE_BEHIND ("behind")
    BlendDestinationIn = 36,    // COMPOSITE_DESTINATION_IN ("destination-in")
    BlendDestinationAtop = 37,  // COMPOSITE_DESTINATION_ATOP ("destination-atop")
    BlendInverseSubtract = 38,  // COMPOSITE_INVERSE_SUBTRACT
    BlendAllanon = 39,          // COMPOSITE_ALLANON
    BlendGammaDark = 40,        // COMPOSITE_GAMMA_DARK
    BlendGammaLight = 41,       // COMPOSITE_GAMMA_LIGHT
    BlendGlow = 42,             // COMPOSITE_GLOW
    BlendReflect = 43,          // COMPOSITE_REFLECT
    BlendHardOverlay = 44,      // COMPOSITE_HARD_OVERLAY
    // Non-separable HSL / HSV variants (stock CFColor/CFHue/CFSaturation/CFLightness<HSLType|HSVType>)
    BlendColorHSL = 45,
    BlendHueHSL = 46,
    BlendSaturationHSL = 47,
    BlendLightnessHSL = 48,     // COMPOSITE_LIGHTNESS
    BlendColorHSV = 49,
    BlendHueHSV = 50,
    BlendSaturationHSV = 51,
    BlendValueHSV = 52,         // COMPOSITE_VALUE
    BlendHardMixSofter = 53,    // COMPOSITE_HARD_MIX_SOFTER_PHOTOSHOP
    BlendLuminositySAI = 54,    // COMPOSITE_LUMINOSITY_SAI (SC-alpha additive)
    BlendColorDodgeHDR = 55,    // COMPOSITE_DODGE_HDR (unclamped, float only)
    BlendLumToSaturation = 56,     // COMPOSITE_LUM_TO_SATURATION (HSY)
    BlendLumToSaturationHSL = 57,  // COMPOSITE_LUM_TO_SATURATION_HSL
    BlendLumToSaturationHSV = 58   // COMPOSITE_LUM_TO_SATURATION_HSV
};

__host__ __device__ inline bool isNonSeparableBlend(int mode)
{
    return (mode >= BlendColor && mode <= BlendTangentNormalmap)
        || (mode >= BlendColorHSL && mode <= BlendValueHSV)
        || (mode >= BlendLumToSaturation && mode <= BlendLumToSaturationHSV);
}

// Channel mask bits: bit0=R, bit1=G, bit2=B, bit3=A (0xF = all channels enabled; 0x7 = alpha locked / inheritAlpha)
constexpr uint8_t CHANNEL_MASK_ALL = 0x0Fu;
constexpr uint8_t CHANNEL_MASK_RGB_ONLY = 0x07u;

constexpr int MAX_ABOVE_LAYERS = 16;
// Isolated (non-pass-through) ancestor groups composited as nested levels
constexpr int MAX_GROUP_DEPTH = 8;

enum GpuDabKind : int {
    DabNone = 0,
    DabAnalyticMask = 1,
    DabTextureTip = 2,
    DabUploadedBuffer = 3,
};

enum GpuMaskingBrushOp : int {
    MaskingNone = 0,
    MaskingMult = 1,
    MaskingDarken = 2,
    MaskingOverlay = 3,
    MaskingDodge = 4,
    MaskingBurn = 5,
    MaskingLinearBurn = 6,
    MaskingLinearDodge = 7,
    MaskingHardMix = 8,
    MaskingHardMixSofter = 9,
    MaskingSubtract = 10,
    MaskingHeight = 11,
    MaskingLinearHeight = 12,
    MaskingHeightPs = 13,
    MaskingLinearHeightPs = 14,
};

struct GpuAboveLayerRef {
    const uint8_t *tile;       // 256x256 macro-tile in GpuColorFormat (nullable => transparent)
    const uint8_t *transMask;  // Optional Alpha8 transparency mask tile
    int blendMode;
    float opacity;
    uint8_t channelMask;
    // Pop: the current group level is finished; blend it (with this entry's
    // mode/opacity/channels and transMask = the group's transparency mask)
    // onto the level below. tile is unused.
    int isPop;
};

struct GpuMacroTileStrokeJob {
    int originX;
    int originY;
    uint8_t *activeTile;             // Active layer original 256x256 macro-tile (read/write in Build-up, read-only in Wash)
    uint8_t *indirectTile;           // Wash temporaryTarget 256x256 macro-tile (read/write in Wash, null in Build-up)
    uint8_t *maskingBrushTile;       // Optional Dual/Masking brush Alpha8 macro-tile (read/write in Masked Brush mode)
    const uint8_t *selectionTile;    // Optional active selection Alpha8 macro-tile (nullptr => 255 everywhere)
    const uint8_t *layerTransMask;   // Optional active layer transparency mask Alpha8 macro-tile
    const uint8_t *belowTile;        // Pre-baked backdrop below active layer (nullptr => defaultBgPixel)
    uint8_t *projTile;               // Output image projection 256x256 macro-tile
    // Group-local backdrops of isolated ancestor groups, outermost first
    // (nullptr => transparent); the active layer composites onto the innermost.
    const uint8_t *groupBelow[MAX_GROUP_DEPTH];
    int numGroupLevels;
    const uint8_t *onionTile;        // Active layer's onion skins, composited Behind it (stock KisPaintLayer)
    int numAboveLayers;
    GpuAboveLayerRef above[MAX_ABOVE_LAYERS];
};

struct GpuDabParams {
    int dabKind;   // GpuDabKind
    int colorFmt;  // GpuColorFormat

    // Bounding clip box in image coordinates [minX..maxX), [minY..maxY)
    int minX;
    int minY;
    int maxX;
    int maxY;

    // Normalized/linear paint color (R, G, B, A)
    float paintColor[4];
    float defaultBgPixel[4];

    // Dab opacity / flow / Wash params
    float dabOpacity;
    float dabFlow;
    float averageOpacity;
    int creamyAlphaDarken; // 1 = Creamy (Krita default), 0 = Hard

    // Stroke & Indirect composition params
    int hasIndirect;        // 1 = Wash mode (paint into indirectTile, then preview onto activeTile), 0 = Build-up
    int indirectBlendMode;  // Typically BlendAlphaDarken or BlendGreater
    int strokeBlendMode;    // PaintOp / Indirect blend mode onto active layer
    float strokeOpacity;    // Indirect opacity (1.0 in Build-up since dabOpacity carries it)
    uint8_t strokeChannelMask;
    int maskingBrushOp;     // GpuMaskingBrushOp (MaskingNone when not a masked brush)
    int stampToMaskingTile; // 1 = stamp dab into maskingBrushTile (Alpha8) instead of indirectTile

    // Active layer -> Image projection composition params
    int layerBlendMode;
    float layerOpacity;
    uint8_t layerChannelMask;

    // Analytic mask params (DabAnalyticMask)
    int shapeType; // 0 = Circle, 1 = Rectangle
    int fadeMode;  // 0 = Default, 1 = Gauss, 2 = SoftCurve
    int spikes;
    int antialiasEdges;
    float centerX;
    float centerY;
    float cosAngle;
    float sinAngle;
    float spikeCos;
    float spikeSin;
    float xcoef;
    float ycoef;
    float transformedFadeX;
    float transformedFadeY;
    float gaussYCoef;
    float gaussDistFactor;
    float gaussCenter;
    float gaussAlphaFactor;
    float softness;
    float sharpnessThreshold; // < 0 = disabled, [0..1] = step threshold
    float density;            // 1.0 = solid
    float randomness;         // 0.0 = none
    uint32_t randomSeed;
    const float *d_softCurveLut; // 256 floats on device when fadeMode == 2

    // Predefined tip texture params (DabTextureTip)
    cudaTextureObject_t tipTex; // normalized [0..1] coords, float4 RGBA
    int tipApplication;         // 0 = AlphaMask, 1 = LightnessMap, 2 = ImageStamp
    float tipInvCenterX;
    float tipInvCenterY;
    float tipDuDx;
    float tipDuDy;
    float tipDvDx;
    float tipDvDy;
    float lightnessStrength;

    // Uploaded CPU dab buffer params (DabUploadedBuffer)
    const uint8_t *d_uploadedDab;
    const uint8_t *d_uploadedMaskU8;
    int uploadedX;
    int uploadedY;
    int uploadedW;
    int uploadedH;
    // Every pixel of the uploaded rect is written, transparent ones too
    // (Copy with the coverage baked into alpha, as a CPU COPY fill does).
    bool uploadedCoversRect;

    // Optional Brush Pattern Texture (wrapping Alpha8/float CUDA texture)
    cudaTextureObject_t patternTex;
    int patternOp;           // GpuMaskingBrushOp (MaskingNone = disabled)
    int patternW;
    int patternH;
    int patternOffX;
    int patternOffY;
    float patternStrength;
    int patternSoftTexturing;
};

struct GpuBackdropComposeJob {
    uint8_t *dstTile;
    const uint8_t *srcTile;
    const uint8_t *srcTransMask;
};

struct GpuCommitIndirectJob {
    uint8_t *activeTile;
    const uint8_t *indirectTile;
    const uint8_t *maskingBrushTile;
    const uint8_t *selectionTile;
};

struct GpuSmudgeParams {
    int colorFmt;
    int isDulling;  // 1 = Dulling, 0 = Smearing
    int smearAlpha; // 1 = Smear alpha, 0 = Keep alpha opaque/locked
    float smudgeRate;
    float colorRate;
    float opacity;
    float paintColor[4];
    int srcOffsetX; // delta from dst pixel to pickup src pixel (lastPos - newPos)
    int srcOffsetY;
    int carryWidth;
    int carryHeight;
    int dstRectX;
    int dstRectY;
    int colorRateMode;   // the brush's blend mode, used for the colour rate (stock m_colorRateOp)
    int dullX;           // dulling colour: the centre pixel of the previous dab
    int dullY;
    float dullRadiusPx;  // > 0 when SmudgeRadius is enabled: circular averaging radius in px
    int crispEdge;       // 1 = palette-exact verbatim pixel copy + binary tip mask (no blending)
};

void launchStampAndCompositeMacroTiles(const GpuMacroTileStrokeJob *d_jobs,
                                       int numJobs,
                                       const GpuDabParams &params,
                                       cudaStream_t stream);

void launchComposeLayerIntoBackdrop(const GpuBackdropComposeJob *d_jobs,
                                    int numJobs,
                                    int colorFmt,
                                    int blendMode,
                                    float opacity,
                                    uint8_t channelMask,
                                    cudaStream_t stream);

void launchCommitIndirectToActive(const GpuCommitIndirectJob *d_jobs,
                                  int numJobs,
                                  int colorFmt,
                                  int blendMode,
                                  float opacity,
                                  uint8_t channelMask,
                                  int maskingBrushOp,
                                  cudaStream_t stream);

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
                                  cudaStream_t stream);

// Verifies at startup that compiled CUDA kernels can actually launch and execute
// on the active GPU + driver (catches cudaErrorNoKernelImageForDevice,
// cudaErrorUnsupportedPtxVersion, etc. so KisCudaContext falls back cleanly to CPU).
bool probeKernelLaunch(cudaStream_t stream, int *outErrorCode = nullptr);

} // namespace KisCuda

#endif // KIS_GPU_BLEND_KERNELS_H
