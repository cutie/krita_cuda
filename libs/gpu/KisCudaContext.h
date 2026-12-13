/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_CUDA_CONTEXT_H
#define KIS_CUDA_CONTEXT_H

#include "kritagpu_export.h"

#include <QString>
#include <QVector>
#include <cstddef>
#include <cstdint>
#include <cuda_runtime.h>
#include <mutex>

class QMutex;

struct cudaGraphicsResource;

struct KRITAGPU_EXPORT KisCudaDeviceInfo {
    int deviceId = 0;
    QString name;
    int major = 0;
    int minor = 0;
    int smCount = 0;
    size_t totalVramBytes = 0;
};

/**
 * Manages CUDA devices, bidirectional NVLink P2P access, prioritized async streams,
 * reusable pinned host staging memory, and zero-copy OpenGL texture interop.
 */
class KRITAGPU_EXPORT KisCudaContext
{
public:
    static KisCudaContext *instance();

    bool isAvailable() const;
    int deviceCount() const;
    int primaryDevice() const;
    bool hasNvLinkPeerAccess() const;
    size_t totalPooledVramBytes() const;
    const QVector<KisCudaDeviceInfo> &devices() const;

    cudaStream_t computeStream() const;
    cudaStream_t uploadStream() const;
    cudaStream_t readbackStream() const;
    cudaStream_t peerComputeStream() const;

    void synchronizeCompute();
    void synchronizeAll();

    // Reusable pinned host staging buffer (grows monotonically on demand, zero runtime churn)
    uint8_t *acquireStagingBuffer(size_t minBytes);
    QMutex *stagingUsageMutex();

    // Dedicated reusable pinned readback buffer for async projection flushes (zero page-faults/memcpy)
    uint8_t *acquireAsyncReadbackBuffer(size_t minBytes);
    std::mutex *asyncReadbackUsageMutex();

    // Reusable device job buffer for kernel dispatch metadata
    void *acquireDeviceScratch(size_t minBytes);

private:
    KisCudaContext();
    ~KisCudaContext();
    KisCudaContext(const KisCudaContext &) = delete;
    KisCudaContext &operator=(const KisCudaContext &) = delete;

    struct Private;
    Private *const m_d;
};

/**
 * RAII zero-copy OpenGL texture <-> CUDA surface interop wrapper.
 * Maps a GL_TEXTURE_2D directly into CUDA address space without PCIe round-trips.
 */
class KRITAGPU_EXPORT KisCudaGLTextureInterop
{
public:
    KisCudaGLTextureInterop();
    ~KisCudaGLTextureInterop();

    KisCudaGLTextureInterop(const KisCudaGLTextureInterop &) = delete;
    KisCudaGLTextureInterop &operator=(const KisCudaGLTextureInterop &) = delete;

    bool registerGLTexture2D(unsigned int glTextureId, bool writeDiscard = false);
    void unregister();
    bool isRegistered() const;

    cudaSurfaceObject_t mapSurface(cudaStream_t stream);
    void unmapSurface(cudaStream_t stream);

private:
    cudaGraphicsResource *m_resource = nullptr;
    cudaSurfaceObject_t m_surface = 0;
    bool m_mapped = false;
};

#endif // KIS_CUDA_CONTEXT_H
