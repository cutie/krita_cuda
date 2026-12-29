/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_GPU_GMIC_KERNELS_H
#define KIS_GPU_GMIC_KERNELS_H

#include <cstdint>
#include <cuda_runtime.h>

namespace KisCudaGmic {

enum PixelFmt : int {
    FmtBGRA8   = 0,
    FmtBGRA16  = 1,
    FmtRGBAF16 = 2,
    FmtRGBAF32 = 3,
};

enum FilterId : int {
    FilterNone = 0,
    FilterSmoothGuided,        // fx_smooth_guided
    FilterLocalNormalization,  // fx_normalize_local
    FilterToneMapping,         // fx_map_tones
    FilterDetailsEqualizer,    // fx_equalize_details
    FilterFreakyBW,            // fx_freaky_bw
    FilterIllustrationLook,    // fx_illustration_look
    FilterIsophotes,           // fx_isophotes
    FilterRodilius,            // fx_rodilius
    FilterInkWash,             // fx_ink_wash
    FilterSuperPixels,         // fx_superpixels
    FilterLocalContrast,       // afre_localcontrast
    FilterFreakyDetails,       // fx_freaky_details
    FilterMightyDetails,       // fx_mighty_details
    FilterCartoon,             // cartoon
    FilterPosterize,           // fx_posterize
    FilterBurn,                // fx_burn
    FilterDodgeBurn,           // fx_dodgeburn
    FilterBoostChroma,         // fx_boost_chroma
    FilterColorTemp,           // fx_tk_colortemp
    FilterTempBalance,         // gcd_temp_balance
    FilterAutoBalance,         // gcd_auto_balance
    FilterColorBalanceGamma,   // fx_balance_gamma
    FilterBrightness,          // afre_brightness
    FilterContrast,            // afre_contrast
    FilterZoneSystem,          // fx_zonesystem
    FilterDesaturateNorm,      // fx_gcd_norm_eq
    FilterNormalizeBrightness, // gcd_normalize_brightness
    FilterSpherize,            // fx_spherize
    FilterDistortLens,         // fx_distort_lens
    FilterLensBlur,            // fx_gb_lb
};

struct FilterParams {
    float p[10] = {0.0f};
};

// Bridge conversions: interleaved Krita pixels <-> G'MIC planar float (0..gmicUnitValue)
void launchInterleavedToPlanar(const void *d_interleaved,
                               float *d_planar,
                               int width,
                               int height,
                               int pixelFmt,
                               float gmicUnitValue,
                               cudaStream_t stream);

void launchPlanarToInterleaved(const float *d_planar,
                               void *d_interleaved,
                               int width,
                               int height,
                               int spectrum,
                               int pixelFmt,
                               float gmicUnitValue,
                               cudaStream_t stream);

// Native CUDA filter conversions: interleaved Krita pixels <-> float4 RGBA [0..1]
void launchInterleavedToFloat4(const void *d_interleaved,
                               float4 *d_rgba,
                               int width,
                               int height,
                               int pixelFmt,
                               cudaStream_t stream);

void launchFloat4ToInterleaved(const float4 *d_rgba,
                               void *d_interleaved,
                               int width,
                               int height,
                               int pixelFmt,
                               cudaStream_t stream);

// Direct planar float (0..gmicUnitValue) <-> float4 RGBA [0..1] for zero-quantization libgmic shim
void launchPlanarToFloat4(const float *d_planar,
                          float4 *d_rgba,
                          int width,
                          int height,
                          int spectrum,
                          float gmicUnitValue,
                          cudaStream_t stream);

void launchFloat4ToPlanar(const float4 *d_rgba,
                          float *d_planar,
                          int width,
                          int height,
                          int spectrum,
                          float gmicUnitValue,
                          cudaStream_t stream);

// Execute any ported FilterId on GPU float4 RGBA [0..1] buffers.
// d_tmp0..d_tmp3 must each be at least width*height float4 elements.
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
                      cudaStream_t stream);

} // namespace KisCudaGmic

#endif // KIS_GPU_GMIC_KERNELS_H
