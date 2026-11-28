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

void launchProjectiveTransform(cudaTextureObject_t srcPremulTex,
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
    ColorFilterHsv = 0,       // HSV / HSL / HSI / HSY relative adjustment
    ColorFilterInvert = 1,    // RGB Invert
    ColorFilterDesaturate = 2 // 6 desaturation modes
};

struct GpuColorFilterParams {
    int op;        // GpuColorFilterOp
    int colorFmt;  // FmtBGRA8, FmtBGRA16, FmtRGBA16F, FmtRGBA32F
    int subType;   // HSV: 0=HSV,1=HSL,2=HSI,3=HSY; Desaturate: 0..5
    float p0;      // HSV: dh [-1,1]
    float p1;      // HSV: ds [-1,1]
    float p2;      // HSV: dv [-1,1]
    float lumaR;
    float lumaG;
    float lumaB;
};

void launchColorFilter(uint8_t *d_pixels,
                       int count,
                       const GpuColorFilterParams &params,
                       cudaStream_t stream);

} // namespace KisCuda

#endif // KIS_GPU_IMAGE_OPS_KERNELS_H
