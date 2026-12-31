/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *
 *  High-throughput host-side dispatcher and thread-local multi-stream CUDA
 *  scratch pool for intrinsic CImg<float> GPU primitives.
 *
 *  Key optimizations:
 *  - Multi-stream per-channel / slice pipelining with RAII cudaHostRegister
 *    on large buffers (>= 8 MB) so PCIe Gen4 H2D, GPU compute, and D2H overlap
 *    full-duplex across channels.
 *  - Single-transpose layout-preserving guided filter + self-guided fast path
 *    (eliminates duplicate mean(I*I) blur and halves VRAM + transposes).
 *  - Parallel multi-stream bilateral grid processing across channels.
 */
#include "KisGpuGmicPrimitives.h"
#include "KisCudaContext.h"

#include <cuda_runtime.h>
#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdint>

extern "C" {
bool kisGpuGmicLaunchTransposeF32(const float *dSrc, float *dDst,
                                  int w, int h, int s, cudaStream_t stream);
bool kisGpuGmicLaunchTransposeI64(const int64_t *dSrc, int64_t *dDst,
                                  int w, int h, int s, cudaStream_t stream);
bool kisGpuGmicLaunchVanVlietY(float *dBuf, int w, int h, int s,
                               double nnsigma, int order,
                               bool neumann, cudaStream_t stream);
bool kisGpuGmicLaunchDericheY(const float *dSrc, float *dDst, float *dTmp,
                              int w, int h, int s,
                              double nnsigma, int order,
                              bool neumann, cudaStream_t stream);
bool kisGpuGmicLaunchMorphRect(const float *dSrc, float *dDst,
                               int w, int h, int s,
                               int size, char axis, bool isDilate,
                               cudaStream_t stream);
bool kisGpuGmicLaunchCorrelate2D(const float *dSrc, float *dDst,
                                 int w, int h, int s, int outS,
                                 const float *dKernel, int kw, int kh, int ks,
                                 int bc, bool isNormalized,
                                 int xcenter, int ycenter,
                                 int xdilation, int ydilation,
                                 cudaStream_t stream);
bool kisGpuGmicLaunchBoxBlurY(const float *dSrc, float *dDst,
                              int w, int h, int s,
                              float boxsize, int bc, cudaStream_t stream);
bool kisGpuGmicLaunchGuidedSqr(const float *dI, float *dISqr,
                               size_t n, cudaStream_t stream);
bool kisGpuGmicLaunchGuidedMulSqr(const float *dP, const float *dI,
                                  float *dPMulI, float *dISqr,
                                  size_t n, cudaStream_t stream);
bool kisGpuGmicLaunchGuidedSelfAB(const float *dMeanI, const float *dMeanII,
                                  float *dA, float *dB,
                                  float regularization, size_t n, cudaStream_t stream);
bool kisGpuGmicLaunchGuidedAB(const float *dMeanP, const float *dMeanI,
                              const float *dMeanPI, const float *dMeanII,
                              float *dA, float *dB,
                              float regularization, size_t n, cudaStream_t stream);
bool kisGpuGmicLaunchGuidedApply(const float *dMeanA, const float *dMeanB,
                                 const float *dI, float *dDst,
                                 size_t n, cudaStream_t stream);
bool kisGpuGmicLaunchBlurMedian2D(const float *dSrc, float *dDst,
                                  int w, int h, int s,
                                  int n, float threshold, cudaStream_t stream);
bool kisGpuGmicLaunchColorSpaceSlice(float *dP1, float *dP2, float *dP3,
                                     size_t count, int op, bool useD65,
                                     cudaStream_t stream);
bool kisGpuGmicLaunchBilateralScatter(const float *dSrcPlane, const float *dGuidePlane,
                                      float *dBgrid, int w, int h,
                                      float edgeMin, float samplingX, float samplingY, float samplingR,
                                      int padX, int padY, int padR,
                                      int bx, int by, int br, cudaStream_t stream);
bool kisGpuGmicLaunchVanVlietZ(float *dBuf, int bx, int by, int br, int s,
                               double nnsigma, bool neumann, cudaStream_t stream);
bool kisGpuGmicLaunchDericheZ(const float *dSrc, float *dDst, float *dTmp,
                              int bx, int by, int br, int s,
                              double nnsigma, bool neumann, cudaStream_t stream);
bool kisGpuGmicLaunchBilateralGather(float *dDstPlane, const float *dGuidePlane,
                                     const float *dBgrid, int w, int h,
                                     float edgeMin, float samplingX, float samplingY, float samplingR,
                                     int padX, int padY, int padR,
                                     int bx, int by, int br, cudaStream_t stream);
bool kisGpuGmicLaunchDistanceInit(const float *dSrc, int64_t *dG, int *dFound,
                                  size_t total, float targetVal, cudaStream_t stream);
bool kisGpuGmicLaunchDistanceColI64(const int64_t *dGIn, int64_t *dDtOut,
                                    int64_t *dS, int64_t *dT,
                                    int w, int h, int s, int metric, cudaStream_t stream);
bool kisGpuGmicLaunchDistanceColToFloat(const int64_t *dGIn, float *dDstOut,
                                        int64_t *dS, int64_t *dT,
                                        int w, int h, int s, int metric, cudaStream_t stream);
bool kisGpuGmicLaunchWarp2D(const float *dSrc, int srcW, int srcH, int spectrum,
                            const float *dWarp, int dstW, int dstH,
                            float *dDst, int mode, int interp, int bc,
                            cudaStream_t stream);
bool kisGpuGmicLaunchResizeNearest2D(const float *dSrc, int srcW, int srcH, int spectrum,
                                     float *dDst, int dstW, int dstH, cudaStream_t stream);
bool kisGpuGmicLaunchResizeAxisY(const float *dSrc, int w, int srcH, int s,
                                 float *dDst, int dstH, int mode, int bc, cudaStream_t stream);
}

namespace {

constexpr size_t kMinGpuFloats = 65536;
constexpr size_t kMinGpuFloatsLight = 2097152; // pure memory-copy ops (nearest resize)
constexpr size_t kMinPinBytes = 8ULL * 1024ULL * 1024ULL; // 8 MB -> dedicated mmap pages, beats pageable
constexpr int kMaxStreams = 4;

std::atomic<bool> g_primitivesEnabled{true};

struct ThreadLocalGpuPool {
    cudaStream_t streams[kMaxStreams] = {nullptr, nullptr, nullptr, nullptr};
    float *bufA = nullptr;
    size_t capA = 0;
    float *bufB = nullptr;
    size_t capB = 0;
    float *bufC = nullptr;
    size_t capC = 0;
    float *ker = nullptr;
    size_t capKer = 0;

    ~ThreadLocalGpuPool()
    {
        if (bufA) cudaFree(bufA);
        if (bufB) cudaFree(bufB);
        if (bufC) cudaFree(bufC);
        if (ker) cudaFree(ker);
        for (int i = 0; i < kMaxStreams; ++i) {
            if (streams[i]) cudaStreamDestroy(streams[i]);
        }
    }

    bool ensureStreams(int count = 1)
    {
        const int n = std::min(std::max(count, 1), kMaxStreams);
        for (int i = 0; i < n; ++i) {
            if (!streams[i]) {
                if (cudaStreamCreateWithFlags(&streams[i], cudaStreamNonBlocking) != cudaSuccess) {
                    streams[i] = nullptr;
                    return false;
                }
            }
        }
        return true;
    }

    bool syncStreams(int count)
    {
        const int n = std::min(std::max(count, 1), kMaxStreams);
        bool ok = true;
        for (int i = 0; i < n; ++i) {
            if (streams[i] && cudaStreamSynchronize(streams[i]) != cudaSuccess) {
                ok = false;
            }
        }
        return ok;
    }

    static bool ensureBuf(float *&ptr, size_t &cap, size_t needed)
    {
        if (needed <= cap && ptr) return true;
        if (ptr) {
            cudaFree(ptr);
            ptr = nullptr;
            cap = 0;
        }
        const size_t allocCount = std::max(needed, cap + cap / 2);
        if (cudaMalloc(&ptr, allocCount * sizeof(float)) != cudaSuccess) {
            ptr = nullptr;
            cap = 0;
            return false;
        }
        cap = allocCount;
        return true;
    }
};

// Temporarily pins a large (>= 8 MB) host buffer for full-duplex async PCIe DMA.
// Always call syncStreams() BEFORE unpinning (done automatically in destructor!).
struct ScopedHostPin {
    void *ptr = nullptr;
    ThreadLocalGpuPool *poolRef = nullptr;
    int streamCount = 1;

    ScopedHostPin(void *p, size_t bytes, ThreadLocalGpuPool &pool, int nStreams,
                  unsigned int flags = cudaHostRegisterDefault)
        : poolRef(&pool), streamCount(nStreams)
    {
        if (p && bytes >= kMinPinBytes) {
            if (cudaHostRegister(p, bytes, flags) == cudaSuccess) {
                ptr = p;
            } else {
                cudaGetLastError(); // clear sticky error, fall back to pageable
            }
        }
    }

    bool pinned() const { return ptr != nullptr; }

    void finishAndUnpin()
    {
        if (ptr) {
            if (poolRef) poolRef->syncStreams(streamCount);
            cudaHostUnregister(ptr);
            ptr = nullptr;
        }
    }

    ~ScopedHostPin()
    {
        finishAndUnpin();
    }
};

bool canUseGpu(size_t floatCount, size_t minThreshold = kMinGpuFloats)
{
    if (!g_primitivesEnabled.load(std::memory_order_relaxed)) return false;
    if (floatCount < minThreshold) return false;
    return KisCudaContext::instance()->isAvailable();
}

ThreadLocalGpuPool &pool()
{
    thread_local ThreadLocalGpuPool s_pool;
    return s_pool;
}

} // namespace

extern "C" {

KRITAGPU_EXPORT void kritaGmicCudaSetPrimitivesEnabled(bool enabled)
{
    g_primitivesEnabled.store(enabled, std::memory_order_relaxed);
}

KRITAGPU_EXPORT bool kritaGmicCudaPrimitivesEnabled(void)
{
    return g_primitivesEnabled.load(std::memory_order_relaxed);
}

KRITAGPU_EXPORT bool kritaGmicCudaBlur2D(float *data,
                                         int width,
                                         int height,
                                         int spectrum,
                                         float sigmaX,
                                         float sigmaY,
                                         int boundaryConditions,
                                         bool isGaussian)
{
    if (!data || width <= 0 || height <= 0 || spectrum <= 0) return false;
    if (boundaryConditions < 0 || boundaryConditions > 1) return false;
    const size_t planeSz = size_t(width) * size_t(height);
    const size_t total = planeSz * size_t(spectrum);
    if (!canUseGpu(total)) return false;

    const double sx = (sigmaX >= 0.0f) ? double(sigmaX) : (-double(sigmaX) * double(width) / 100.0);
    const double sy = (sigmaY >= 0.0f) ? double(sigmaY) : (-double(sigmaY) * double(height) / 100.0);
    const bool doX = (width > 1 && sx >= 0.1);
    const bool doY = (height > 1 && sy >= 0.1);
    if (!doX && !doY) return true;

    const bool xUseVV = isGaussian && (sx >= 0.5);
    const bool yUseVV = isGaussian && (sy >= 0.5);
    const bool needDeriche = (doX && !xUseVV) || (doY && !yUseVV);

    const size_t bytes = total * sizeof(float);

    ThreadLocalGpuPool &p = pool();
    if (!p.ensureStreams(1)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufA, p.capA, total)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufB, p.capB, total)) return false;
    if (needDeriche && !ThreadLocalGpuPool::ensureBuf(p.bufC, p.capC, total)) return false;

    const bool neumann = (boundaryConditions != 0);
    // Keep all channels batched in one launch so recursive FP64 line sweeps saturate all SMs;
    // still pin large (>= 8 MB) buffers for full-speed PCIe Gen4 DMA.
    ScopedHostPin pin(data, bytes, p, 1);
    cudaStream_t st = p.streams[0];
    if (cudaMemcpyAsync(p.bufA, data, bytes, cudaMemcpyHostToDevice, st) != cudaSuccess) return false;
    float *cur = p.bufA;
    float *alt = p.bufB;
    if (doX) {
        if (!kisGpuGmicLaunchTransposeF32(cur, alt, width, height, spectrum, st)) return false;
        std::swap(cur, alt);
        if (xUseVV) {
            if (!kisGpuGmicLaunchVanVlietY(cur, height, width, spectrum, sx, 0, neumann, st)) return false;
        } else {
            if (!kisGpuGmicLaunchDericheY(cur, alt, p.bufC, height, width, spectrum, sx, 0, neumann, st)) return false;
            std::swap(cur, alt);
        }
        if (!kisGpuGmicLaunchTransposeF32(cur, alt, height, width, spectrum, st)) return false;
        std::swap(cur, alt);
    }
    if (doY) {
        if (yUseVV) {
            if (!kisGpuGmicLaunchVanVlietY(cur, width, height, spectrum, sy, 0, neumann, st)) return false;
        } else {
            if (!kisGpuGmicLaunchDericheY(cur, alt, p.bufC, width, height, spectrum, sy, 0, neumann, st)) return false;
            std::swap(cur, alt);
        }
    }
    if (cudaMemcpyAsync(data, cur, bytes, cudaMemcpyDeviceToHost, st) != cudaSuccess) return false;
    const bool ok = (cudaStreamSynchronize(st) == cudaSuccess);
    pin.finishAndUnpin();
    return ok;
}

KRITAGPU_EXPORT bool kritaGmicCudaVanVliet1D(float *data,
                                             int width,
                                             int height,
                                             int spectrum,
                                             float sigma,
                                             int order,
                                             char axis,
                                             int boundaryConditions)
{
    if (!data || width <= 0 || height <= 0 || spectrum <= 0) return false;
    if (order < 0 || order > 2) return false;
    if (boundaryConditions < 0 || boundaryConditions > 1) return false;
    if (axis != 'x' && axis != 'y') return false;
    if ((axis == 'x' && width <= 1) || (axis == 'y' && height <= 1)) return false;

    const double nsigma = (sigma >= 0.0f)
                              ? double(sigma)
                              : (-double(sigma) * double(axis == 'x' ? width : height) / 100.0);
    if (nsigma < 0.5) return false;

    const size_t planeSz = size_t(width) * size_t(height);
    const size_t total = planeSz * size_t(spectrum);
    if (!canUseGpu(total)) return false;

    const size_t bytes = total * sizeof(float);
    const bool usePipeline = (bytes >= kMinPinBytes && spectrum >= 2);
    const int nStreams = usePipeline ? std::min(spectrum, kMaxStreams) : 1;

    ThreadLocalGpuPool &p = pool();
    if (!p.ensureStreams(nStreams)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufA, p.capA, total)) return false;
    if (axis == 'x' && !ThreadLocalGpuPool::ensureBuf(p.bufB, p.capB, total)) return false;

    ScopedHostPin pin(usePipeline ? data : nullptr, bytes, p, nStreams);
    const bool neumann = (boundaryConditions != 0);

    if (usePipeline && pin.pinned()) {
        const size_t planeBytes = planeSz * sizeof(float);
        for (int c = 0; c < spectrum; ++c) {
            cudaStream_t st = p.streams[c % nStreams];
            float *hPlane = data + size_t(c) * planeSz;
            float *dA = p.bufA + size_t(c) * planeSz;
            if (cudaMemcpyAsync(dA, hPlane, planeBytes, cudaMemcpyHostToDevice, st) != cudaSuccess) return false;
            if (axis == 'x') {
                float *dB = p.bufB + size_t(c) * planeSz;
                if (!kisGpuGmicLaunchTransposeF32(dA, dB, width, height, 1, st)) return false;
                if (!kisGpuGmicLaunchVanVlietY(dB, height, width, 1, nsigma, order, neumann, st)) return false;
                if (!kisGpuGmicLaunchTransposeF32(dB, dA, height, width, 1, st)) return false;
            } else {
                if (!kisGpuGmicLaunchVanVlietY(dA, width, height, 1, nsigma, order, neumann, st)) return false;
            }
            if (cudaMemcpyAsync(hPlane, dA, planeBytes, cudaMemcpyDeviceToHost, st) != cudaSuccess) return false;
        }
        const bool ok = p.syncStreams(nStreams);
        pin.finishAndUnpin();
        return ok;
    }

    cudaStream_t st = p.streams[0];
    if (cudaMemcpyAsync(p.bufA, data, bytes, cudaMemcpyHostToDevice, st) != cudaSuccess) return false;
    if (axis == 'x') {
        if (!kisGpuGmicLaunchTransposeF32(p.bufA, p.bufB, width, height, spectrum, st)) return false;
        if (!kisGpuGmicLaunchVanVlietY(p.bufB, height, width, spectrum, nsigma, order, neumann, st)) return false;
        if (!kisGpuGmicLaunchTransposeF32(p.bufB, p.bufA, height, width, spectrum, st)) return false;
    } else {
        if (!kisGpuGmicLaunchVanVlietY(p.bufA, width, height, spectrum, nsigma, order, neumann, st)) return false;
    }
    if (cudaMemcpyAsync(data, p.bufA, bytes, cudaMemcpyDeviceToHost, st) != cudaSuccess) return false;
    return cudaStreamSynchronize(st) == cudaSuccess;
}

KRITAGPU_EXPORT bool kritaGmicCudaDeriche1D(float *data,
                                            int width,
                                            int height,
                                            int spectrum,
                                            float sigma,
                                            int order,
                                            char axis,
                                            int boundaryConditions)
{
    if (!data || width <= 0 || height <= 0 || spectrum <= 0) return false;
    if (order < 0 || order > 2) return false;
    if (boundaryConditions < 0 || boundaryConditions > 1) return false;
    if (axis != 'x' && axis != 'y') return false;
    if ((axis == 'x' && width <= 1) || (axis == 'y' && height <= 1)) return false;

    const double nsigma = (sigma >= 0.0f)
                              ? double(sigma)
                              : (-double(sigma) * double(axis == 'x' ? width : height) / 100.0);
    const double nnsigma = (nsigma < 0.1) ? 0.1 : nsigma;
    if (nsigma < 0.1 && order == 0) return true;

    const size_t planeSz = size_t(width) * size_t(height);
    const size_t total = planeSz * size_t(spectrum);
    if (!canUseGpu(total)) return false;

    const size_t bytes = total * sizeof(float);
    const bool usePipeline = (bytes >= kMinPinBytes && spectrum >= 2);
    const int nStreams = usePipeline ? std::min(spectrum, kMaxStreams) : 1;

    ThreadLocalGpuPool &p = pool();
    if (!p.ensureStreams(nStreams)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufA, p.capA, total)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufB, p.capB, total)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufC, p.capC, total)) return false;

    ScopedHostPin pin(usePipeline ? data : nullptr, bytes, p, nStreams);
    const bool neumann = (boundaryConditions != 0);

    if (usePipeline && pin.pinned()) {
        const size_t planeBytes = planeSz * sizeof(float);
        for (int c = 0; c < spectrum; ++c) {
            cudaStream_t st = p.streams[c % nStreams];
            float *hPlane = data + size_t(c) * planeSz;
            float *dA = p.bufA + size_t(c) * planeSz;
            float *dB = p.bufB + size_t(c) * planeSz;
            float *dC = p.bufC + size_t(c) * planeSz;
            if (cudaMemcpyAsync(dA, hPlane, planeBytes, cudaMemcpyHostToDevice, st) != cudaSuccess) return false;
            if (axis == 'x') {
                if (!kisGpuGmicLaunchTransposeF32(dA, dB, width, height, 1, st)) return false;
                if (!kisGpuGmicLaunchDericheY(dB, dA, dC, height, width, 1, nnsigma, order, neumann, st)) return false;
                if (!kisGpuGmicLaunchTransposeF32(dA, dB, height, width, 1, st)) return false;
            } else {
                if (!kisGpuGmicLaunchDericheY(dA, dB, dC, width, height, 1, nnsigma, order, neumann, st)) return false;
            }
            if (cudaMemcpyAsync(hPlane, dB, planeBytes, cudaMemcpyDeviceToHost, st) != cudaSuccess) return false;
        }
        const bool ok = p.syncStreams(nStreams);
        pin.finishAndUnpin();
        return ok;
    }

    cudaStream_t st = p.streams[0];
    if (cudaMemcpyAsync(p.bufA, data, bytes, cudaMemcpyHostToDevice, st) != cudaSuccess) return false;
    if (axis == 'x') {
        if (!kisGpuGmicLaunchTransposeF32(p.bufA, p.bufB, width, height, spectrum, st)) return false;
        if (!kisGpuGmicLaunchDericheY(p.bufB, p.bufA, p.bufC, height, width, spectrum, nnsigma, order, neumann, st)) return false;
        if (!kisGpuGmicLaunchTransposeF32(p.bufA, p.bufB, height, width, spectrum, st)) return false;
    } else {
        if (!kisGpuGmicLaunchDericheY(p.bufA, p.bufB, p.bufC, width, height, spectrum, nnsigma, order, neumann, st)) return false;
    }
    if (cudaMemcpyAsync(data, p.bufB, bytes, cudaMemcpyDeviceToHost, st) != cudaSuccess) return false;
    return cudaStreamSynchronize(st) == cudaSuccess;
}

KRITAGPU_EXPORT bool kritaGmicCudaErodeDilateRect2D(float *data,
                                                    int width,
                                                    int height,
                                                    int spectrum,
                                                    int sx,
                                                    int sy,
                                                    bool isDilate)
{
    if (!data || width <= 0 || height <= 0 || spectrum <= 0) return false;
    const bool doX = (sx > 1 && width > 1);
    const bool doY = (sy > 1 && height > 1);
    if (!doX && !doY) return true;
    if ((doX && sx > 513) || (doY && sy > 513)) return false;

    const size_t planeSz = size_t(width) * size_t(height);
    const size_t total = planeSz * size_t(spectrum);
    if (!canUseGpu(total)) return false;

    const size_t bytes = total * sizeof(float);
    const bool usePipeline = (bytes >= kMinPinBytes && spectrum >= 2);
    const int nStreams = usePipeline ? std::min(spectrum, kMaxStreams) : 1;

    ThreadLocalGpuPool &p = pool();
    if (!p.ensureStreams(nStreams)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufA, p.capA, total)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufB, p.capB, total)) return false;

    ScopedHostPin pin(usePipeline ? data : nullptr, bytes, p, nStreams);

    if (usePipeline && pin.pinned()) {
        const size_t planeBytes = planeSz * sizeof(float);
        for (int c = 0; c < spectrum; ++c) {
            cudaStream_t st = p.streams[c % nStreams];
            float *hPlane = data + size_t(c) * planeSz;
            float *cur = p.bufA + size_t(c) * planeSz;
            float *alt = p.bufB + size_t(c) * planeSz;
            if (cudaMemcpyAsync(cur, hPlane, planeBytes, cudaMemcpyHostToDevice, st) != cudaSuccess) return false;
            if (doX) {
                if (!kisGpuGmicLaunchMorphRect(cur, alt, width, height, 1, sx, 'x', isDilate, st)) return false;
                std::swap(cur, alt);
            }
            if (doY) {
                if (!kisGpuGmicLaunchMorphRect(cur, alt, width, height, 1, sy, 'y', isDilate, st)) return false;
                std::swap(cur, alt);
            }
            if (cudaMemcpyAsync(hPlane, cur, planeBytes, cudaMemcpyDeviceToHost, st) != cudaSuccess) return false;
        }
        const bool ok = p.syncStreams(nStreams);
        pin.finishAndUnpin();
        return ok;
    }

    cudaStream_t st = p.streams[0];
    if (cudaMemcpyAsync(p.bufA, data, bytes, cudaMemcpyHostToDevice, st) != cudaSuccess) return false;
    float *cur = p.bufA;
    float *alt = p.bufB;
    if (doX) {
        if (!kisGpuGmicLaunchMorphRect(cur, alt, width, height, spectrum, sx, 'x', isDilate, st)) return false;
        std::swap(cur, alt);
    }
    if (doY) {
        if (!kisGpuGmicLaunchMorphRect(cur, alt, width, height, spectrum, sy, 'y', isDilate, st)) return false;
        std::swap(cur, alt);
    }
    if (cudaMemcpyAsync(data, cur, bytes, cudaMemcpyDeviceToHost, st) != cudaSuccess) return false;
    return cudaStreamSynchronize(st) == cudaSuccess;
}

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
                                              int ydilation)
{
    if (!src || !dst || !kernel || width <= 0 || height <= 0 || spectrum <= 0) return false;
    if (kw <= 0 || kh <= 0 || ks <= 0 || kw * kh > 1024) return false;
    if (boundaryConditions < 0 || boundaryConditions > 3) return false;

    const int outS = std::max(spectrum, ks);
    const size_t srcTotal = size_t(width) * size_t(height) * size_t(spectrum);
    const size_t dstTotal = size_t(width) * size_t(height) * size_t(outS);
    const size_t kerTotal = size_t(kw) * size_t(kh) * size_t(ks);
    if (!canUseGpu(dstTotal)) return false;

    ThreadLocalGpuPool &p = pool();
    if (!p.ensureStreams(1)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufA, p.capA, srcTotal)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufB, p.capB, dstTotal)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.ker, p.capKer, kerTotal)) return false;

    cudaStream_t st = p.streams[0];
    if (cudaMemcpyAsync(p.bufA, src, srcTotal * sizeof(float), cudaMemcpyHostToDevice, st) != cudaSuccess) {
        return false;
    }
    if (cudaMemcpyAsync(p.ker, kernel, kerTotal * sizeof(float), cudaMemcpyHostToDevice, st) != cudaSuccess) {
        return false;
    }
    if (!kisGpuGmicLaunchCorrelate2D(p.bufA, p.bufB, width, height, spectrum, outS,
                                     p.ker, kw, kh, ks, boundaryConditions, isNormalized,
                                     xcenter, ycenter, xdilation, ydilation, st)) {
        return false;
    }
    if (cudaMemcpyAsync(dst, p.bufB, dstTotal * sizeof(float), cudaMemcpyDeviceToHost, st) != cudaSuccess) {
        return false;
    }
    return cudaStreamSynchronize(st) == cudaSuccess;
}

KRITAGPU_EXPORT bool kritaGmicCudaBlurBox2D(float *data,
                                            int width,
                                            int height,
                                            int spectrum,
                                            float boxX,
                                            float boxY,
                                            int boundaryConditions,
                                            int nbIter)
{
    if (!data || width <= 0 || height <= 0 || spectrum <= 0 || nbIter <= 0) return false;
    if (boundaryConditions < 0 || boundaryConditions > 1) return false;

    const float bx = (boxX >= 0.0f) ? boxX : (-boxX * float(width) / 100.0f);
    const float by = (boxY >= 0.0f) ? boxY : (-boxY * float(height) / 100.0f);
    const bool doX = (width > 1 && bx > 1.0f);
    const bool doY = (height > 1 && by > 1.0f);
    if (!doX && !doY) return true;

    const size_t planeSz = size_t(width) * size_t(height);
    const size_t total = planeSz * size_t(spectrum);
    if (!canUseGpu(total)) return false;

    const size_t bytes = total * sizeof(float);
    const bool usePipeline = (bytes >= kMinPinBytes && spectrum >= 2);
    const int nStreams = usePipeline ? std::min(spectrum, kMaxStreams) : 1;

    ThreadLocalGpuPool &p = pool();
    if (!p.ensureStreams(nStreams)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufA, p.capA, total)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufB, p.capB, total)) return false;

    ScopedHostPin pin(usePipeline ? data : nullptr, bytes, p, nStreams);

    if (usePipeline && pin.pinned()) {
        const size_t planeBytes = planeSz * sizeof(float);
        for (int c = 0; c < spectrum; ++c) {
            cudaStream_t st = p.streams[c % nStreams];
            float *hPlane = data + size_t(c) * planeSz;
            float *cur = p.bufA + size_t(c) * planeSz;
            float *alt = p.bufB + size_t(c) * planeSz;
            if (cudaMemcpyAsync(cur, hPlane, planeBytes, cudaMemcpyHostToDevice, st) != cudaSuccess) return false;
            if (doX) {
                if (!kisGpuGmicLaunchTransposeF32(cur, alt, width, height, 1, st)) return false;
                std::swap(cur, alt);
                for (int it = 0; it < nbIter; ++it) {
                    if (!kisGpuGmicLaunchBoxBlurY(cur, alt, height, width, 1, bx, boundaryConditions, st)) return false;
                    std::swap(cur, alt);
                }
                if (!kisGpuGmicLaunchTransposeF32(cur, alt, height, width, 1, st)) return false;
                std::swap(cur, alt);
            }
            if (doY) {
                for (int it = 0; it < nbIter; ++it) {
                    if (!kisGpuGmicLaunchBoxBlurY(cur, alt, width, height, 1, by, boundaryConditions, st)) return false;
                    std::swap(cur, alt);
                }
            }
            if (cudaMemcpyAsync(hPlane, cur, planeBytes, cudaMemcpyDeviceToHost, st) != cudaSuccess) return false;
        }
        const bool ok = p.syncStreams(nStreams);
        pin.finishAndUnpin();
        return ok;
    }

    cudaStream_t st = p.streams[0];
    if (cudaMemcpyAsync(p.bufA, data, bytes, cudaMemcpyHostToDevice, st) != cudaSuccess) return false;
    float *cur = p.bufA;
    float *alt = p.bufB;
    if (doX) {
        if (!kisGpuGmicLaunchTransposeF32(cur, alt, width, height, spectrum, st)) return false;
        std::swap(cur, alt);
        for (int it = 0; it < nbIter; ++it) {
            if (!kisGpuGmicLaunchBoxBlurY(cur, alt, height, width, spectrum, bx, boundaryConditions, st)) return false;
            std::swap(cur, alt);
        }
        if (!kisGpuGmicLaunchTransposeF32(cur, alt, height, width, spectrum, st)) return false;
        std::swap(cur, alt);
    }
    if (doY) {
        for (int it = 0; it < nbIter; ++it) {
            if (!kisGpuGmicLaunchBoxBlurY(cur, alt, width, height, spectrum, by, boundaryConditions, st)) return false;
            std::swap(cur, alt);
        }
    }
    if (cudaMemcpyAsync(data, cur, bytes, cudaMemcpyDeviceToHost, st) != cudaSuccess) return false;
    return cudaStreamSynchronize(st) == cudaSuccess;
}

KRITAGPU_EXPORT bool kritaGmicCudaBlurGuided2D(const float *src,
                                               const float *guide,
                                               float *dst,
                                               int width,
                                               int height,
                                               int spectrum,
                                               int radius,
                                               float regularization)
{
    if (!src || !guide || !dst || width <= 0 || height <= 0 || spectrum <= 0 || radius <= 0) {
        return false;
    }
    const size_t planeSz = size_t(width) * size_t(height);
    const size_t total = planeSz * size_t(spectrum);
    if (!canUseGpu(total)) return false;

    const float psize = float(1 + 2 * radius);
    const float reg = std::max(regularization, 0.01f);
    const bool selfGuided = (src == guide);

    ThreadLocalGpuPool &p = pool();
    const bool canPipeSelf = (selfGuided && (total * sizeof(float) >= kMinPinBytes) && spectrum >= 2 && src == dst);
    const int nStreams = canPipeSelf ? std::min(spectrum, kMaxStreams) : 1;
    if (!p.ensureStreams(nStreams)) return false;

    // Single-transpose 2D box blur helpers:
    //  boxBlurToTransposed: canonical (w,h) -> Y-blur -> transpose (w,h)->(h,w) -> Y-blur (ends in (h,w)!)
    //  boxBlurFromTransposed: transposed (h,w) -> Y-blur -> transpose (h,w)->(w,h) -> Y-blur (ends in (w,h)!)
    // Halves total transposes from 10-12 down to 4 (self-guided) or 6 (cross-guided)!
    auto runSingleGuided = [&](const float *dP, const float *dI,
                               float *dMeanP, float *dMeanI,
                               float *dMeanPI, float *dMeanII,
                               float *dTmp1, float *dTmp2,
                               int spec, cudaStream_t st) -> bool {
        const size_t n = planeSz * size_t(spec);
        auto boxBlurToT = [&](const float *inBuf, float *outTransposed) -> bool {
            if (width > 1 && height > 1) {
                if (!kisGpuGmicLaunchBoxBlurY(inBuf, dTmp1, width, height, spec, psize, 1, st)) return false;
                if (!kisGpuGmicLaunchTransposeF32(dTmp1, dTmp2, width, height, spec, st)) return false;
                if (!kisGpuGmicLaunchBoxBlurY(dTmp2, outTransposed, height, width, spec, psize, 1, st)) return false;
            } else if (width > 1) {
                if (!kisGpuGmicLaunchTransposeF32(inBuf, dTmp1, width, height, spec, st)) return false;
                if (!kisGpuGmicLaunchBoxBlurY(dTmp1, outTransposed, height, width, spec, psize, 1, st)) return false;
            } else if (height > 1) {
                if (!kisGpuGmicLaunchBoxBlurY(inBuf, outTransposed, width, height, spec, psize, 1, st)) return false;
            } else if (inBuf != outTransposed) {
                if (cudaMemcpyAsync(outTransposed, inBuf, n * sizeof(float), cudaMemcpyDeviceToDevice, st) != cudaSuccess) {
                    return false;
                }
            }
            return true;
        };

        auto boxBlurFromT = [&](const float *inTransposed, float *outCanonical) -> bool {
            if (width > 1 && height > 1) {
                if (!kisGpuGmicLaunchBoxBlurY(inTransposed, dTmp1, height, width, spec, psize, 1, st)) return false;
                if (!kisGpuGmicLaunchTransposeF32(dTmp1, dTmp2, height, width, spec, st)) return false;
                if (!kisGpuGmicLaunchBoxBlurY(dTmp2, outCanonical, width, height, spec, psize, 1, st)) return false;
            } else if (width > 1) {
                if (!kisGpuGmicLaunchBoxBlurY(inTransposed, dTmp1, height, width, spec, psize, 1, st)) return false;
                if (!kisGpuGmicLaunchTransposeF32(dTmp1, outCanonical, height, width, spec, st)) return false;
            } else if (height > 1) {
                if (!kisGpuGmicLaunchBoxBlurY(inTransposed, outCanonical, width, height, spec, psize, 1, st)) return false;
            } else if (inTransposed != outCanonical) {
                if (cudaMemcpyAsync(outCanonical, inTransposed, n * sizeof(float), cudaMemcpyDeviceToDevice, st) != cudaSuccess) {
                    return false;
                }
            }
            return true;
        };

        if (selfGuided) {
            // Only 4 box blurs + 4 transposes total (skip duplicate dI, dMeanI, and dMeanII)!
            if (!boxBlurToT(dP, dMeanP)) return false;
            if (!kisGpuGmicLaunchGuidedSqr(dP, dMeanPI, n, st)) return false;
            if (!boxBlurToT(dMeanPI, dMeanPI)) return false;
            // Elementwise AB in transposed layout: a -> dMeanPI, b -> dMeanP
            if (!kisGpuGmicLaunchGuidedSelfAB(dMeanP, dMeanPI, dMeanPI, dMeanP, reg, n, st)) return false;
            if (!boxBlurFromT(dMeanPI, dMeanPI)) return false;
            if (!boxBlurFromT(dMeanP, dMeanP)) return false;
            if (!kisGpuGmicLaunchGuidedApply(dMeanPI, dMeanP, dP, dTmp1, n, st)) return false;
            return true;
        }

        if (!boxBlurToT(dP, dMeanP)) return false;
        if (!boxBlurToT(dI, dMeanI)) return false;
        if (!kisGpuGmicLaunchGuidedMulSqr(dP, dI, dMeanPI, dMeanII, n, st)) return false;
        if (!boxBlurToT(dMeanPI, dMeanPI)) return false;
        if (!boxBlurToT(dMeanII, dMeanII)) return false;
        if (!kisGpuGmicLaunchGuidedAB(dMeanP, dMeanI, dMeanPI, dMeanII, dMeanPI, dMeanP, reg, n, st)) return false;
        if (!boxBlurFromT(dMeanPI, dMeanPI)) return false;
        if (!boxBlurFromT(dMeanP, dMeanP)) return false;
        if (!kisGpuGmicLaunchGuidedApply(dMeanPI, dMeanP, dI, dTmp1, n, st)) return false;
        return true;
    };

    const size_t slabFactor = selfGuided ? 5 : 8;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufA, p.capA, total * slabFactor)) return false;

    const size_t bytes = total * sizeof(float);
    if (canPipeSelf) {
        ScopedHostPin pin(dst, bytes, p, nStreams);
        if (pin.pinned()) {
            const size_t planeBytes = planeSz * sizeof(float);
            for (int c = 0; c < spectrum; ++c) {
                cudaStream_t st = p.streams[c % nStreams];
                float *hPlane = dst + size_t(c) * planeSz;
                float *base = p.bufA + size_t(c) * planeSz * 5;
                float *dP      = base + planeSz * 0;
                float *dMeanP  = base + planeSz * 1;
                float *dMeanPI = base + planeSz * 2;
                float *dTmp1   = base + planeSz * 3;
                float *dTmp2   = base + planeSz * 4;
                if (cudaMemcpyAsync(dP, hPlane, planeBytes, cudaMemcpyHostToDevice, st) != cudaSuccess) return false;
                if (!runSingleGuided(dP, dP, dMeanP, dMeanP, dMeanPI, dMeanPI, dTmp1, dTmp2, 1, st)) return false;
                if (cudaMemcpyAsync(hPlane, dTmp1, planeBytes, cudaMemcpyDeviceToHost, st) != cudaSuccess) return false;
            }
            const bool ok = p.syncStreams(nStreams);
            pin.finishAndUnpin();
            return ok;
        }
    }

    cudaStream_t st = p.streams[0];
    if (selfGuided) {
        float *dP      = p.bufA + total * 0;
        float *dMeanP  = p.bufA + total * 1;
        float *dMeanPI = p.bufA + total * 2;
        float *dTmp1   = p.bufA + total * 3;
        float *dTmp2   = p.bufA + total * 4;
        if (cudaMemcpyAsync(dP, src, bytes, cudaMemcpyHostToDevice, st) != cudaSuccess) return false;
        if (!runSingleGuided(dP, dP, dMeanP, dMeanP, dMeanPI, dMeanPI, dTmp1, dTmp2, spectrum, st)) return false;
        if (cudaMemcpyAsync(dst, dTmp1, bytes, cudaMemcpyDeviceToHost, st) != cudaSuccess) return false;
    } else {
        float *dP      = p.bufA + total * 0;
        float *dI      = p.bufA + total * 1;
        float *dMeanP  = p.bufA + total * 2;
        float *dMeanI  = p.bufA + total * 3;
        float *dMeanPI = p.bufA + total * 4;
        float *dMeanII = p.bufA + total * 5;
        float *dTmp1   = p.bufA + total * 6;
        float *dTmp2   = p.bufA + total * 7;
        if (cudaMemcpyAsync(dP, src, bytes, cudaMemcpyHostToDevice, st) != cudaSuccess) return false;
        if (cudaMemcpyAsync(dI, guide, bytes, cudaMemcpyHostToDevice, st) != cudaSuccess) return false;
        if (!runSingleGuided(dP, dI, dMeanP, dMeanI, dMeanPI, dMeanII, dTmp1, dTmp2, spectrum, st)) return false;
        if (cudaMemcpyAsync(dst, dTmp1, bytes, cudaMemcpyDeviceToHost, st) != cudaSuccess) return false;
    }
    return cudaStreamSynchronize(st) == cudaSuccess;
}

KRITAGPU_EXPORT bool kritaGmicCudaBlurMedian2D(const float *src,
                                               float *dst,
                                               int width,
                                               int height,
                                               int spectrum,
                                               int n,
                                               float threshold)
{
    if (!src || !dst || width <= 0 || height <= 0 || spectrum <= 0) return false;
    if (n < 2 || n > 11) return false;
    const size_t total = size_t(width) * size_t(height) * size_t(spectrum);
    if (!canUseGpu(total)) return false;

    ThreadLocalGpuPool &p = pool();
    if (!p.ensureStreams(1)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufA, p.capA, total)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufB, p.capB, total)) return false;

    cudaStream_t st = p.streams[0];
    const size_t bytes = total * sizeof(float);
    if (cudaMemcpyAsync(p.bufA, src, bytes, cudaMemcpyHostToDevice, st) != cudaSuccess) return false;
    if (!kisGpuGmicLaunchBlurMedian2D(p.bufA, p.bufB, width, height, spectrum, n, threshold, st)) {
        return false;
    }
    if (cudaMemcpyAsync(dst, p.bufB, bytes, cudaMemcpyDeviceToHost, st) != cudaSuccess) return false;
    return cudaStreamSynchronize(st) == cudaSuccess;
}

KRITAGPU_EXPORT bool kritaGmicCudaColorSpace(float *data,
                                             int whd,
                                             int spectrum,
                                             int op,
                                             bool useD65)
{
    if (!data || whd <= 0 || spectrum <= 0) return false;
    if (op >= 2 && spectrum != 3) return false;
    const size_t total = size_t(whd) * size_t(spectrum);
    if (!canUseGpu(total)) return false;

    const size_t bytes = total * sizeof(float);
    const bool usePipeline = (bytes >= kMinPinBytes);
    const int nStreams = usePipeline ? kMaxStreams : 1;

    ThreadLocalGpuPool &p = pool();
    if (!p.ensureStreams(nStreams)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufA, p.capA, total)) return false;

    ScopedHostPin pin(usePipeline ? data : nullptr, bytes, p, nStreams);

    if (usePipeline && pin.pinned()) {
        if (op == 0 || op == 1) {
            const size_t chunk = (total + size_t(nStreams) - 1) / size_t(nStreams);
            for (int i = 0; i < nStreams; ++i) {
                const size_t off = size_t(i) * chunk;
                if (off >= total) break;
                const size_t cnt = std::min(chunk, total - off);
                cudaStream_t st = p.streams[i];
                if (cudaMemcpyAsync(p.bufA + off, data + off, cnt * sizeof(float), cudaMemcpyHostToDevice, st) != cudaSuccess) return false;
                if (!kisGpuGmicLaunchColorSpaceSlice(p.bufA + off, nullptr, nullptr, cnt, op, useD65, st)) return false;
                if (cudaMemcpyAsync(data + off, p.bufA + off, cnt * sizeof(float), cudaMemcpyDeviceToHost, st) != cudaSuccess) return false;
            }
        } else {
            const size_t whdSz = size_t(whd);
            const size_t chunk = (whdSz + size_t(nStreams) - 1) / size_t(nStreams);
            for (int i = 0; i < nStreams; ++i) {
                const size_t off = size_t(i) * chunk;
                if (off >= whdSz) break;
                const size_t cnt = std::min(chunk, whdSz - off);
                const size_t cntBytes = cnt * sizeof(float);
                cudaStream_t st = p.streams[i];
                float *d1 = p.bufA + off;
                float *d2 = p.bufA + whdSz + off;
                float *d3 = p.bufA + 2 * whdSz + off;
                float *h1 = data + off;
                float *h2 = data + whdSz + off;
                float *h3 = data + 2 * whdSz + off;
                if (cudaMemcpyAsync(d1, h1, cntBytes, cudaMemcpyHostToDevice, st) != cudaSuccess) return false;
                if (cudaMemcpyAsync(d2, h2, cntBytes, cudaMemcpyHostToDevice, st) != cudaSuccess) return false;
                if (cudaMemcpyAsync(d3, h3, cntBytes, cudaMemcpyHostToDevice, st) != cudaSuccess) return false;
                if (!kisGpuGmicLaunchColorSpaceSlice(d1, d2, d3, cnt, op, useD65, st)) return false;
                if (cudaMemcpyAsync(h1, d1, cntBytes, cudaMemcpyDeviceToHost, st) != cudaSuccess) return false;
                if (cudaMemcpyAsync(h2, d2, cntBytes, cudaMemcpyDeviceToHost, st) != cudaSuccess) return false;
                if (cudaMemcpyAsync(h3, d3, cntBytes, cudaMemcpyDeviceToHost, st) != cudaSuccess) return false;
            }
        }
        const bool ok = p.syncStreams(nStreams);
        pin.finishAndUnpin();
        return ok;
    }

    cudaStream_t st = p.streams[0];
    if (cudaMemcpyAsync(p.bufA, data, bytes, cudaMemcpyHostToDevice, st) != cudaSuccess) return false;
    if (op == 0 || op == 1) {
        if (!kisGpuGmicLaunchColorSpaceSlice(p.bufA, nullptr, nullptr, total, op, useD65, st)) return false;
    } else {
        const size_t whdSz = size_t(whd);
        if (!kisGpuGmicLaunchColorSpaceSlice(p.bufA, p.bufA + whdSz, p.bufA + 2 * whdSz,
                                             whdSz, op, useD65, st)) {
            return false;
        }
    }
    if (cudaMemcpyAsync(data, p.bufA, bytes, cudaMemcpyDeviceToHost, st) != cudaSuccess) return false;
    return cudaStreamSynchronize(st) == cudaSuccess;
}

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
                                                  int br)
{
    if (!data || !guide || width <= 0 || height <= 0 || spectrum <= 0 || guideSpectrum <= 0) return false;
    if (bx <= 0 || by <= 0 || br <= 0 || edgeDelta <= 0.0f) return false;

    const size_t planeSz = size_t(width) * size_t(height);
    const size_t total = planeSz * size_t(spectrum);
    if (!canUseGpu(total)) return false;

    const size_t gridTotal = size_t(bx) * size_t(by) * size_t(br) * 2;
    if (gridTotal == 0 || gridTotal > (64ULL * 1024ULL * 1024ULL)) return false;

    const bool doX = (bx > 1 && derivedSigmaX >= 0.1f);
    const bool doY = (by > 1 && derivedSigmaY >= 0.1f);
    const bool doZ = (br > 1 && derivedSigmaR >= 0.1f);
    const bool xVV = (derivedSigmaX >= 0.5f);
    const bool yVV = (derivedSigmaY >= 0.5f);
    const bool zVV = (derivedSigmaR >= 0.5f);
    const bool needDeriche = (doX && !xVV) || (doY && !yVV) || (doZ && !zVV);

    const bool selfGuide = (data == guide);
    const size_t bytes = total * sizeof(float);
    const size_t guideTotal = planeSz * size_t(guideSpectrum);

    // Parallelize channels across up to 4 streams when each grid slice fits cleanly (< 16M floats)
    const int nStreams = (spectrum >= 2 && gridTotal <= (16ULL * 1024ULL * 1024ULL))
                             ? std::min(spectrum, kMaxStreams)
                             : 1;

    ThreadLocalGpuPool &p = pool();
    if (!p.ensureStreams(nStreams)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufA, p.capA, total + (selfGuide ? 0 : guideTotal))) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufB, p.capB, gridTotal * 2 * size_t(nStreams))) return false;
    if (needDeriche) {
        if (!ThreadLocalGpuPool::ensureBuf(p.bufC, p.capC, gridTotal * size_t(nStreams))) return false;
    }

    float *dData = p.bufA;
    float *dGuide = selfGuide ? p.bufA : (p.bufA + total);
    const int slices2D = br * 2;
    const size_t planeBytes = planeSz * sizeof(float);

    const bool canPinPipe = (selfGuide && bytes >= kMinPinBytes && nStreams >= 2);
    ScopedHostPin pin(canPinPipe ? data : nullptr, bytes, p, nStreams);

    if (!canPinPipe || !pin.pinned()) {
        cudaStream_t st0 = p.streams[0];
        if (cudaMemcpyAsync(dData, data, bytes, cudaMemcpyHostToDevice, st0) != cudaSuccess) return false;
        if (!selfGuide) {
            if (cudaMemcpyAsync(dGuide, guide, guideTotal * sizeof(float), cudaMemcpyHostToDevice, st0) != cudaSuccess) {
                return false;
            }
        }
        if (nStreams > 1) {
            // Ensure H2D completes before worker streams read dData/dGuide
            if (cudaStreamSynchronize(st0) != cudaSuccess) return false;
        }
    }

    for (int c = 0; c < spectrum; ++c) {
        const int slot = c % nStreams;
        cudaStream_t st = p.streams[slot];
        float *hPlane = data + size_t(c) * planeSz;
        float *dSrcPlane = dData + size_t(c) * planeSz;
        const float *dGuidePlane = dGuide + size_t(c % guideSpectrum) * planeSz;
        float *dGridA = p.bufB + size_t(slot) * gridTotal * 2;
        float *dGridB = dGridA + gridTotal;
        float *dTmp = needDeriche ? (p.bufC + size_t(slot) * gridTotal) : nullptr;

        if (canPinPipe && pin.pinned()) {
            if (cudaMemcpyAsync(dSrcPlane, hPlane, planeBytes, cudaMemcpyHostToDevice, st) != cudaSuccess) return false;
        }

        if (cudaMemsetAsync(dGridA, 0, gridTotal * sizeof(float), st) != cudaSuccess) return false;
        if (!kisGpuGmicLaunchBilateralScatter(dSrcPlane, dGuidePlane, dGridA, width, height,
                                              edgeMin, samplingX, samplingY, samplingR,
                                              padX, padY, padR, bx, by, br, st)) {
            return false;
        }

        float *cur = dGridA;
        float *alt = dGridB;
        if (doX) {
            if (!kisGpuGmicLaunchTransposeF32(cur, alt, bx, by, slices2D, st)) return false;
            std::swap(cur, alt);
            if (xVV) {
                if (!kisGpuGmicLaunchVanVlietY(cur, by, bx, slices2D, derivedSigmaX, 0, true, st)) return false;
            } else {
                if (!kisGpuGmicLaunchDericheY(cur, alt, dTmp, by, bx, slices2D, derivedSigmaX, 0, true, st)) return false;
                std::swap(cur, alt);
            }
            if (!kisGpuGmicLaunchTransposeF32(cur, alt, by, bx, slices2D, st)) return false;
            std::swap(cur, alt);
        }
        if (doY) {
            if (yVV) {
                if (!kisGpuGmicLaunchVanVlietY(cur, bx, by, slices2D, derivedSigmaY, 0, true, st)) return false;
            } else {
                if (!kisGpuGmicLaunchDericheY(cur, alt, dTmp, bx, by, slices2D, derivedSigmaY, 0, true, st)) return false;
                std::swap(cur, alt);
            }
        }
        if (doZ) {
            if (zVV) {
                if (!kisGpuGmicLaunchVanVlietZ(cur, bx, by, br, 2, derivedSigmaR, false, st)) return false;
            } else {
                if (!kisGpuGmicLaunchDericheZ(cur, alt, dTmp, bx, by, br, 2, derivedSigmaR, false, st)) return false;
                std::swap(cur, alt);
            }
        }

        if (!kisGpuGmicLaunchBilateralGather(dSrcPlane, dGuidePlane, cur, width, height,
                                             edgeMin, samplingX, samplingY, samplingR,
                                             padX, padY, padR, bx, by, br, st)) {
            return false;
        }

        if (canPinPipe && pin.pinned()) {
            if (cudaMemcpyAsync(hPlane, dSrcPlane, planeBytes, cudaMemcpyDeviceToHost, st) != cudaSuccess) return false;
        }
    }

    if (canPinPipe && pin.pinned()) {
        const bool ok = p.syncStreams(nStreams);
        pin.finishAndUnpin();
        return ok;
    }

    if (!p.syncStreams(nStreams)) return false;
    if (cudaMemcpyAsync(data, dData, bytes, cudaMemcpyDeviceToHost, p.streams[0]) != cudaSuccess) return false;
    return cudaStreamSynchronize(p.streams[0]) == cudaSuccess;
}

KRITAGPU_EXPORT bool kritaGmicCudaDistance2D(float *data,
                                             int width,
                                             int height,
                                             int spectrum,
                                             float value,
                                             int metric)
{
    if (!data || width <= 0 || height <= 0 || spectrum <= 0) return false;
    const size_t total = size_t(width) * size_t(height) * size_t(spectrum);
    if (!canUseGpu(total)) return false;

    ThreadLocalGpuPool &p = pool();
    if (!p.ensureStreams(1)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufA, p.capA, total + 4)) return false;
    // 4 * total int64_t = 8 * total floats: dG, dTmp, dS, dT
    if (!ThreadLocalGpuPool::ensureBuf(p.bufB, p.capB, total * 8)) return false;

    cudaStream_t st = p.streams[0];
    int *dFound = reinterpret_cast<int *>(p.bufA + total);
    if (cudaMemsetAsync(dFound, 0, sizeof(int), st) != cudaSuccess) return false;
    if (cudaMemcpyAsync(p.bufA, data, total * sizeof(float), cudaMemcpyHostToDevice, st) != cudaSuccess) {
        return false;
    }

    auto *dG   = reinterpret_cast<int64_t *>(p.bufB);
    auto *dTmp = dG + total;
    auto *dS   = dG + total * 2;
    auto *dT   = dG + total * 3;

    if (!kisGpuGmicLaunchDistanceInit(p.bufA, dG, dFound, total, value, st)) return false;

    int hFound = 0;
    if (cudaMemcpyAsync(&hFound, dFound, sizeof(int), cudaMemcpyDeviceToHost, st) != cudaSuccess) return false;
    if (cudaStreamSynchronize(st) != cudaSuccess) return false;
    if (!hFound) {
        std::fill(data, data + total, FLT_MAX);
        return true;
    }

    if (!kisGpuGmicLaunchTransposeI64(dG, dTmp, width, height, spectrum, st)) return false;
    if (!kisGpuGmicLaunchDistanceColI64(dTmp, dG, dS, dT, height, width, spectrum, metric, st)) return false;
    if (!kisGpuGmicLaunchTransposeI64(dG, dTmp, height, width, spectrum, st)) return false;
    if (!kisGpuGmicLaunchDistanceColToFloat(dTmp, p.bufA, dS, dT, width, height, spectrum, metric, st)) {
        return false;
    }

    if (cudaMemcpyAsync(data, p.bufA, total * sizeof(float), cudaMemcpyDeviceToHost, st) != cudaSuccess) {
        return false;
    }
    return cudaStreamSynchronize(st) == cudaSuccess;
}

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
                                         int boundaryConditions)
{
    if (!src || !warpField || !dst || srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0 || spectrum <= 0) {
        return false;
    }
    if (mode != 0 && mode != 1) return false;
    if (interpolation != 0 && interpolation != 1) return false;
    if (boundaryConditions < 0 || boundaryConditions > 3) return false;

    const size_t srcTotal = size_t(srcW) * size_t(srcH) * size_t(spectrum);
    const size_t dstTotal = size_t(dstW) * size_t(dstH) * size_t(spectrum);
    const size_t warpTotal = size_t(dstW) * size_t(dstH) * 2;
    if (!canUseGpu(dstTotal)) return false;

    ThreadLocalGpuPool &p = pool();
    if (!p.ensureStreams(1)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufA, p.capA, srcTotal)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufB, p.capB, dstTotal)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufC, p.capC, warpTotal)) return false;

    cudaStream_t st = p.streams[0];
    if (cudaMemcpyAsync(p.bufA, src, srcTotal * sizeof(float), cudaMemcpyHostToDevice, st) != cudaSuccess) {
        return false;
    }
    if (cudaMemcpyAsync(p.bufC, warpField, warpTotal * sizeof(float), cudaMemcpyHostToDevice, st) != cudaSuccess) {
        return false;
    }
    if (!kisGpuGmicLaunchWarp2D(p.bufA, srcW, srcH, spectrum,
                                p.bufC, dstW, dstH, p.bufB,
                                mode, interpolation, boundaryConditions, st)) {
        return false;
    }
    if (cudaMemcpyAsync(dst, p.bufB, dstTotal * sizeof(float), cudaMemcpyDeviceToHost, st) != cudaSuccess) {
        return false;
    }
    return cudaStreamSynchronize(st) == cudaSuccess;
}

KRITAGPU_EXPORT bool kritaGmicCudaResize2D(const float *src,
                                           int srcW,
                                           int srcH,
                                           int spectrum,
                                           float *dst,
                                           int dstW,
                                           int dstH,
                                           int interpolation,
                                           int boundaryConditions)
{
    if (!src || !dst || srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0 || spectrum <= 0) {
        return false;
    }
    if ((interpolation < 1 || interpolation > 3) && interpolation != 5) return false;
    if (srcW == dstW && srcH == dstH) return false;

    const size_t srcTotal = size_t(srcW) * size_t(srcH) * size_t(spectrum);
    const size_t dstTotal = size_t(dstW) * size_t(dstH) * size_t(spectrum);
    const size_t minThresh = (interpolation == 1) ? kMinGpuFloatsLight : kMinGpuFloats;
    if (!canUseGpu(std::max(srcTotal, dstTotal), minThresh)) return false;

    ThreadLocalGpuPool &p = pool();
    if (!p.ensureStreams(1)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufA, p.capA, srcTotal)) return false;
    if (!ThreadLocalGpuPool::ensureBuf(p.bufB, p.capB, dstTotal)) return false;

    cudaStream_t st = p.streams[0];
    if (cudaMemcpyAsync(p.bufA, src, srcTotal * sizeof(float), cudaMemcpyHostToDevice, st) != cudaSuccess) {
        return false;
    }

    if (interpolation == 1) {
        if (!kisGpuGmicLaunchResizeNearest2D(p.bufA, srcW, srcH, spectrum, p.bufB, dstW, dstH, st)) {
            return false;
        }
    } else {
        const int modeX = (interpolation == 3 && dstW < srcW) ? 2 : interpolation;
        const int modeY = (interpolation == 3 && dstH < srcH) ? 2 : interpolation;
        if (srcW != dstW && srcH != dstH) {
            const size_t midTotal = size_t(dstW) * size_t(srcH) * size_t(spectrum);
            const size_t scratch = std::max(srcTotal, midTotal);
            if (!ThreadLocalGpuPool::ensureBuf(p.bufC, p.capC, scratch * 2)) return false;
            float *dT1 = p.bufC;
            float *dT2 = p.bufC + scratch;
            if (!kisGpuGmicLaunchTransposeF32(p.bufA, dT1, srcW, srcH, spectrum, st)) return false;
            if (!kisGpuGmicLaunchResizeAxisY(dT1, srcH, srcW, spectrum, dT2, dstW, modeX, boundaryConditions, st)) {
                return false;
            }
            if (!kisGpuGmicLaunchTransposeF32(dT2, dT1, srcH, dstW, spectrum, st)) return false;
            if (!kisGpuGmicLaunchResizeAxisY(dT1, dstW, srcH, spectrum, p.bufB, dstH, modeY, boundaryConditions, st)) {
                return false;
            }
        } else if (srcW != dstW) {
            const size_t scratch = std::max(srcTotal, dstTotal);
            if (!ThreadLocalGpuPool::ensureBuf(p.bufC, p.capC, scratch * 2)) return false;
            float *dT1 = p.bufC;
            float *dT2 = p.bufC + scratch;
            if (!kisGpuGmicLaunchTransposeF32(p.bufA, dT1, srcW, srcH, spectrum, st)) return false;
            if (!kisGpuGmicLaunchResizeAxisY(dT1, srcH, srcW, spectrum, dT2, dstW, modeX, boundaryConditions, st)) {
                return false;
            }
            if (!kisGpuGmicLaunchTransposeF32(dT2, p.bufB, srcH, dstW, spectrum, st)) return false;
        } else {
            if (!kisGpuGmicLaunchResizeAxisY(p.bufA, srcW, srcH, spectrum, p.bufB, dstH, modeY, boundaryConditions, st)) {
                return false;
            }
        }
    }

    if (cudaMemcpyAsync(dst, p.bufB, dstTotal * sizeof(float), cudaMemcpyDeviceToHost, st) != cudaSuccess) {
        return false;
    }
    return cudaStreamSynchronize(st) == cudaSuccess;
}

} // extern "C"
