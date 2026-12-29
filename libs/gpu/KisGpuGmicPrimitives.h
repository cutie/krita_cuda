/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *
 *  Pure C ABI for CUDA-accelerated CImg<float> primitives invoked from
 *  intrinsic libs/gmic/src/CImg.h. No Qt/CImg headers so both CImg.h and
 *  pure-CUDA .cu translation units stay cleanly decoupled.
 */
#ifndef KIS_GPU_GMIC_PRIMITIVES_H
#define KIS_GPU_GMIC_PRIMITIVES_H

#include "kritagpu_export.h"

#ifdef __cplusplus
extern "C" {
#endif

// Runtime toggle (used by CPU-vs-CUDA parity tests and diagnostics)
KRITAGPU_EXPORT void kritaGmicCudaSetPrimitivesEnabled(bool enabled);
KRITAGPU_EXPORT bool kritaGmicCudaPrimitivesEnabled(void);

// 2D separable Gaussian (Van Vliet) or quasi-Gaussian (Deriche) blur in-place
// on planar float32 buffer [spectrum][height][width]. Returns true if handled on GPU.
KRITAGPU_EXPORT bool kritaGmicCudaBlur2D(float *data,
                                         int width,
                                         int height,
                                         int spectrum,
                                         float sigmaX,
                                         float sigmaY,
                                         int boundaryConditions,
                                         bool isGaussian);

// 1D Van Vliet recursive filter along 'x' or 'y' (order 0..2, boundary 0..1)
KRITAGPU_EXPORT bool kritaGmicCudaVanVliet1D(float *data,
                                             int width,
                                             int height,
                                             int spectrum,
                                             float sigma,
                                             int order,
                                             char axis,
                                             int boundaryConditions);

// 1D Deriche recursive filter along 'x' or 'y' (order 0..2, boundary 0..1)
KRITAGPU_EXPORT bool kritaGmicCudaDeriche1D(float *data,
                                            int width,
                                            int height,
                                            int spectrum,
                                            float sigma,
                                            int order,
                                            char axis,
                                            int boundaryConditions);

// 2D rectangular morphological erosion or dilation in-place on planar float32
KRITAGPU_EXPORT bool kritaGmicCudaErodeDilateRect2D(float *data,
                                                    int width,
                                                    int height,
                                                    int spectrum,
                                                    int sx,
                                                    int sy,
                                                    bool isDilate);

// 2D correlation / convolution (planar float32, channel_mode == 1, boundary 0..3)
KRITAGPU_EXPORT bool kritaGmicCudaCorrelate2D(const float *src,
                                              float *dst,
                                              int width,
                                              int height,
                                              int spectrum,
                                              const float *kernel,
                                              int kw,
                                              int kh,
                                              int ks,
                                              int boundaryConditions,
                                              bool isNormalized,
                                              int xcenter,
                                              int ycenter,
                                              int xdilation,
                                              int ydilation);

// 2D separable box blur in-place on planar float32 (exact subpixel boxsize, boundary 0..3)
KRITAGPU_EXPORT bool kritaGmicCudaBlurBox2D(float *data,
                                            int width,
                                            int height,
                                            int spectrum,
                                            float boxX,
                                            float boxY,
                                            int boundaryConditions,
                                            int nbIter);

// 2D guided filter (all 6 box blurs + elementwise ops stay 100% in VRAM)
KRITAGPU_EXPORT bool kritaGmicCudaBlurGuided2D(const float *src,
                                               const float *guide,
                                               float *dst,
                                               int width,
                                               int height,
                                               int spectrum,
                                               int radius,
                                               float regularization);

// 2D median filter (n in [2, 11], with optional threshold >= 0)
KRITAGPU_EXPORT bool kritaGmicCudaBlurMedian2D(const float *src,
                                               float *dst,
                                               int width,
                                               int height,
                                               int spectrum,
                                               int n,
                                               float threshold);

// In-place color-space conversions on planar float32:
// op: 0=sRGBtoRGB, 1=RGBtosRGB, 2=RGBtoHSV, 3=HSVtoRGB, 4=RGBtoLab, 5=LabtoRGB,
//     6=RGBtoYCbCr, 7=YCbCrtoRGB
KRITAGPU_EXPORT bool kritaGmicCudaColorSpace(float *data,
                                             int whd,
                                             int spectrum,
                                             int op,
                                             bool useD65);

// 2D joint bilateral grid filter in-place on planar float32
KRITAGPU_EXPORT bool kritaGmicCudaBlurBilateral2D(float *data,
                                                  const float *guide,
                                                  int width,
                                                  int height,
                                                  int spectrum,
                                                  int guideSpectrum,
                                                  float edgeMin,
                                                  float edgeDelta,
                                                  float samplingX,
                                                  float samplingY,
                                                  float samplingR,
                                                  float derivedSigmaX,
                                                  float derivedSigmaY,
                                                  float derivedSigmaR,
                                                  int padX,
                                                  int padY,
                                                  int padR,
                                                  int bx,
                                                  int by,
                                                  int br);

// 2D exact Meijster distance transform in-place on planar float32
// metric: 0=Chebyshev, 1=Manhattan, 2=Euclidean, 3=Squared Euclidean
KRITAGPU_EXPORT bool kritaGmicCudaDistance2D(float *data,
                                             int width,
                                             int height,
                                             int spectrum,
                                             float value,
                                             int metric);

// 2D backward warp (mode: 0=absolute, 1=relative; interp: 0=nearest, 1=linear; bc: 0..3)
KRITAGPU_EXPORT bool kritaGmicCudaWarp2D(const float *src,
                                         int srcW,
                                         int srcH,
                                         int spectrum,
                                         const float *warpField,
                                         int dstW,
                                         int dstH,
                                         float *dst,
                                         int mode,
                                         int interpolation,
                                         int boundaryConditions);

// 2D image resize (interp: 1=nearest, 2=moving average, 3=linear; bc: 0 or 1)
KRITAGPU_EXPORT bool kritaGmicCudaResize2D(const float *src,
                                           int srcW,
                                           int srcH,
                                           int spectrum,
                                           float *dst,
                                           int dstW,
                                           int dstH,
                                           int interpolation,
                                           int boundaryConditions);

#ifdef __cplusplus
}
#endif

#endif // KIS_GPU_GMIC_PRIMITIVES_H
