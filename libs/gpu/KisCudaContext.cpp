/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisCudaContext.h"
#include "KisGpuBlendKernels.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <QDebug>
#include <QMutex>
#include <QMutexLocker>
#include <QOpenGLContext>
#include <QtGui/qopengl.h>
#include <cuda_gl_interop.h>
#include <cstring>

struct KisCudaContext::Private {
    bool available = false;
    int primaryDev = 0;
    bool nvlinkP2P = false;
    size_t totalVram = 0;
    QVector<KisCudaDeviceInfo> devices;

    cudaStream_t computeStream = nullptr;
    cudaStream_t uploadStream = nullptr;
    cudaStream_t readbackStream = nullptr;
    cudaStream_t peerComputeStream = nullptr;

    QMutex stagingMutex;
    QMutex stagingUsageMutex;
    uint8_t *stagingBuffer = nullptr;
    size_t stagingCapacity = 0;

    std::mutex asyncReadbackUsageMutex;
    uint8_t *asyncReadbackBuffer = nullptr;
    size_t asyncReadbackCapacity = 0;

    QMutex scratchMutex;
    void *deviceScratch = nullptr;
    size_t scratchCapacity = 0;
};

KisCudaContext *KisCudaContext::instance()
{
    static KisCudaContext s_instance;
    return &s_instance;
}

KisCudaContext::KisCudaContext()
    : m_d(new Private)
{
    int count = 0;
    if (cudaGetDeviceCount(&count) != cudaSuccess || count <= 0) {
        return;
    }

    for (int i = 0; i < count; ++i) {
        cudaDeviceProp prop{};
        if (cudaGetDeviceProperties(&prop, i) == cudaSuccess) {
            KisCudaDeviceInfo info;
            info.deviceId = i;
            info.name = QString::fromLatin1(prop.name);
            info.major = prop.major;
            info.minor = prop.minor;
            info.smCount = prop.multiProcessorCount;
            info.totalVramBytes = prop.totalGlobalMem;
            m_d->devices.append(info);
            m_d->totalVram += prop.totalGlobalMem;
        }
    }

    if (m_d->devices.isEmpty()) {
        return;
    }

    m_d->primaryDev = 0;
    cudaSetDevice(m_d->primaryDev);
    // Avoid busy-spin polling in cuda-EvtHandlr when syncing streams/events
    if (cudaSetDeviceFlags(cudaDeviceScheduleBlockingSync) != cudaSuccess) {
        cudaGetLastError();
    }

    int leastPriority = 0;
    int greatestPriority = 0;
    cudaDeviceGetStreamPriorityRange(&leastPriority, &greatestPriority);

    cudaStreamCreateWithPriority(&m_d->computeStream, cudaStreamNonBlocking, greatestPriority);
    cudaStreamCreateWithPriority(&m_d->uploadStream, cudaStreamNonBlocking, greatestPriority);
    cudaStreamCreateWithPriority(&m_d->readbackStream, cudaStreamNonBlocking, leastPriority);

    // Enable bidirectional NVLink / P2P across GPU0 <-> GPU1 when available
    if (m_d->devices.size() >= 2) {
        int can01 = 0, can10 = 0;
        cudaDeviceCanAccessPeer(&can01, 0, 1);
        cudaDeviceCanAccessPeer(&can10, 1, 0);
        if (can01 && can10) {
            cudaSetDevice(0);
            cudaError_t e0 = cudaDeviceEnablePeerAccess(1, 0);
            if (e0 == cudaErrorPeerAccessAlreadyEnabled) {
                cudaGetLastError();
                e0 = cudaSuccess;
            }
            cudaSetDevice(1);
            if (cudaSetDeviceFlags(cudaDeviceScheduleBlockingSync) != cudaSuccess) {
                cudaGetLastError();
            }
            cudaError_t e1 = cudaDeviceEnablePeerAccess(0, 0);
            if (e1 == cudaErrorPeerAccessAlreadyEnabled) {
                cudaGetLastError();
                e1 = cudaSuccess;
            }
            cudaStreamCreateWithPriority(&m_d->peerComputeStream, cudaStreamNonBlocking, greatestPriority);
            cudaSetDevice(m_d->primaryDev);
            m_d->nvlinkP2P = (e0 == cudaSuccess && e1 == cudaSuccess);
        }
    }

    // Verify that our compiled CUDA kernels can actually launch on this GPU + driver
    // (catches cudaErrorNoKernelImageForDevice / cudaErrorUnsupportedPtxVersion on GPUs
    // whose SM architecture isn't in the binary or whose driver is older than the PTX
    // version). Without this check, isAvailable() would return true while every Pixel,
    // Color Smudge, and Filter kernel launch silently failed with no effect on canvas.
    int probeErr = 0;
    if (!KisCuda::probeKernelLaunch(m_d->computeStream, &probeErr)) {
        int driverVer = 0, runtimeVer = 0;
        cudaDriverGetVersion(&driverVer);
        cudaRuntimeGetVersion(&runtimeVer);
        const KisCudaDeviceInfo &dev0 = m_d->devices.first();
        qWarning("KisCudaContext: CUDA kernel self-test failed on '%s' (sm_%d%d, driver=%d, runtime=%d): %s (%d). "
                 "Disabling CUDA GPU canvas and falling back to CPU rendering.",
                 qPrintable(dev0.name),
                 dev0.major,
                 dev0.minor,
                 driverVer,
                 runtimeVer,
                 cudaGetErrorString(static_cast<cudaError_t>(probeErr)),
                 probeErr);
        if (m_d->computeStream) {
            cudaStreamDestroy(m_d->computeStream);
            m_d->computeStream = nullptr;
        }
        if (m_d->uploadStream) {
            cudaStreamDestroy(m_d->uploadStream);
            m_d->uploadStream = nullptr;
        }
        if (m_d->readbackStream) {
            cudaStreamDestroy(m_d->readbackStream);
            m_d->readbackStream = nullptr;
        }
        if (m_d->peerComputeStream) {
            cudaSetDevice(1);
            cudaStreamDestroy(m_d->peerComputeStream);
            m_d->peerComputeStream = nullptr;
            cudaSetDevice(m_d->primaryDev);
        }
        m_d->devices.clear();
        m_d->totalVram = 0;
        m_d->nvlinkP2P = false;
        return;
    }

    // Pre-warm an 8 MiB pinned staging buffer at startup so the first brush dab never stalls on cudaHostAlloc
    const size_t initStaging = 8ull * 1024 * 1024;
    if (cudaHostAlloc(reinterpret_cast<void **>(&m_d->stagingBuffer), initStaging, cudaHostAllocPortable) == cudaSuccess) {
        m_d->stagingCapacity = initStaging;
    }

    m_d->available = true;
}

KisCudaContext::~KisCudaContext()
{
    if (m_d->available) {
        cudaSetDevice(m_d->primaryDev);
        if (m_d->stagingBuffer) {
            cudaFreeHost(m_d->stagingBuffer);
        }
        if (m_d->asyncReadbackBuffer) {
            cudaFreeHost(m_d->asyncReadbackBuffer);
        }
        if (m_d->deviceScratch) {
            cudaFree(m_d->deviceScratch);
        }
        if (m_d->computeStream) {
            cudaStreamDestroy(m_d->computeStream);
        }
        if (m_d->uploadStream) {
            cudaStreamDestroy(m_d->uploadStream);
        }
        if (m_d->readbackStream) {
            cudaStreamDestroy(m_d->readbackStream);
        }
        if (m_d->peerComputeStream) {
            cudaSetDevice(1);
            if (cudaSetDeviceFlags(cudaDeviceScheduleBlockingSync) != cudaSuccess) {
                cudaGetLastError();
            }
            cudaStreamDestroy(m_d->peerComputeStream);
            cudaSetDevice(m_d->primaryDev);
        }
    }
    delete m_d;
}

bool KisCudaContext::isAvailable() const { return m_d->available; }
int KisCudaContext::deviceCount() const { return m_d->devices.size(); }
int KisCudaContext::primaryDevice() const { return m_d->primaryDev; }
bool KisCudaContext::hasNvLinkPeerAccess() const { return m_d->nvlinkP2P; }
size_t KisCudaContext::totalPooledVramBytes() const { return m_d->totalVram; }
const QVector<KisCudaDeviceInfo> &KisCudaContext::devices() const { return m_d->devices; }

cudaStream_t KisCudaContext::computeStream() const { return m_d->computeStream; }
cudaStream_t KisCudaContext::uploadStream() const { return m_d->uploadStream; }
cudaStream_t KisCudaContext::readbackStream() const { return m_d->readbackStream; }
cudaStream_t KisCudaContext::peerComputeStream() const { return m_d->peerComputeStream; }

void KisCudaContext::synchronizeCompute()
{
    if (m_d->available && m_d->computeStream) {
        cudaStreamSynchronize(m_d->computeStream);
    }
}

void KisCudaContext::synchronizeAll()
{
    if (m_d->available) {
        cudaSetDevice(m_d->primaryDev);
        cudaDeviceSynchronize();
    }
}

QMutex *KisCudaContext::stagingUsageMutex()
{
    return &m_d->stagingUsageMutex;
}

uint8_t *KisCudaContext::acquireStagingBuffer(size_t minBytes)
{
    QMutexLocker lock(&m_d->stagingMutex);
    if (minBytes <= m_d->stagingCapacity && m_d->stagingBuffer) {
        return m_d->stagingBuffer;
    }
    const size_t allocBytes = std::max<size_t>(minBytes, std::max<size_t>(m_d->stagingCapacity * 2, 16ull * 1024 * 1024));
    cudaSetDevice(m_d->primaryDev);
    if (m_d->stagingBuffer) {
        if (m_d->uploadStream) cudaStreamSynchronize(m_d->uploadStream);
        if (m_d->readbackStream) cudaStreamSynchronize(m_d->readbackStream);
        if (m_d->computeStream) cudaStreamSynchronize(m_d->computeStream);
        cudaFreeHost(m_d->stagingBuffer);
        m_d->stagingBuffer = nullptr;
        m_d->stagingCapacity = 0;
    }
    if (cudaHostAlloc(reinterpret_cast<void **>(&m_d->stagingBuffer), allocBytes, cudaHostAllocPortable) == cudaSuccess) {
        m_d->stagingCapacity = allocBytes;
    }
    return m_d->stagingBuffer;
}

std::mutex *KisCudaContext::asyncReadbackUsageMutex()
{
    return &m_d->asyncReadbackUsageMutex;
}

uint8_t *KisCudaContext::acquireAsyncReadbackBuffer(size_t minBytes)
{
    // Caller must hold asyncReadbackUsageMutex()
    if (minBytes <= m_d->asyncReadbackCapacity && m_d->asyncReadbackBuffer) {
        return m_d->asyncReadbackBuffer;
    }
    const size_t allocBytes = std::max<size_t>(minBytes, std::max<size_t>(m_d->asyncReadbackCapacity * 2, 16ull * 1024 * 1024));
    cudaSetDevice(m_d->primaryDev);
    if (m_d->asyncReadbackBuffer) {
        if (m_d->readbackStream) cudaStreamSynchronize(m_d->readbackStream);
        cudaFreeHost(m_d->asyncReadbackBuffer);
        m_d->asyncReadbackBuffer = nullptr;
        m_d->asyncReadbackCapacity = 0;
    }
    if (cudaHostAlloc(reinterpret_cast<void **>(&m_d->asyncReadbackBuffer), allocBytes, cudaHostAllocPortable) == cudaSuccess) {
        m_d->asyncReadbackCapacity = allocBytes;
    }
    return m_d->asyncReadbackBuffer;
}

void *KisCudaContext::acquireDeviceScratch(size_t minBytes)
{
    QMutexLocker lock(&m_d->scratchMutex);
    if (minBytes <= m_d->scratchCapacity && m_d->deviceScratch) {
        return m_d->deviceScratch;
    }
    const size_t allocBytes = std::max<size_t>(minBytes, 4ull * 1024 * 1024);
    cudaSetDevice(m_d->primaryDev);
    if (m_d->deviceScratch) {
        if (m_d->computeStream) cudaStreamSynchronize(m_d->computeStream);
        cudaFree(m_d->deviceScratch);
        m_d->deviceScratch = nullptr;
        m_d->scratchCapacity = 0;
    }
    if (cudaMalloc(&m_d->deviceScratch, allocBytes) == cudaSuccess) {
        m_d->scratchCapacity = allocBytes;
    }
    return m_d->deviceScratch;
}

// -- KisCudaGLTextureInterop -------------------------------------------------

KisCudaGLTextureInterop::KisCudaGLTextureInterop() = default;

KisCudaGLTextureInterop::~KisCudaGLTextureInterop()
{
    unregister();
}

bool KisCudaGLTextureInterop::registerGLTexture2D(unsigned int glTextureId, bool writeDiscard)
{
    unregister();
    if (glTextureId == 0 || !KisCudaContext::instance()->isAvailable() || !QOpenGLContext::currentContext()) {
        return false;
    }
    cudaSetDevice(KisCudaContext::instance()->primaryDevice());
    const unsigned int flags = writeDiscard
        ? cudaGraphicsRegisterFlagsWriteDiscard
        : cudaGraphicsRegisterFlagsSurfaceLoadStore;
    const cudaError_t err = cudaGraphicsGLRegisterImage(
        &m_resource, glTextureId, GL_TEXTURE_2D, flags);
    if (err != cudaSuccess) {
        cudaGetLastError();
        m_resource = nullptr;
        return false;
    }
    return true;
}

void KisCudaGLTextureInterop::unregister()
{
    if (m_mapped) {
        unmapSurface(nullptr);
    }
    if (m_resource != nullptr) {
        if (QOpenGLContext::currentContext()) {
            cudaGraphicsUnregisterResource(m_resource);
        }
        m_resource = nullptr;
    }
}

bool KisCudaGLTextureInterop::isRegistered() const
{
    return m_resource != nullptr;
}

cudaSurfaceObject_t KisCudaGLTextureInterop::mapSurface(cudaStream_t stream)
{
    if (!m_resource || !QOpenGLContext::currentContext()) {
        return 0;
    }
    if (m_mapped && m_surface != 0) {
        return m_surface;
    }
    if (cudaGraphicsMapResources(1, &m_resource, stream) != cudaSuccess) {
        cudaGetLastError();
        return 0;
    }
    cudaArray_t array = nullptr;
    if (cudaGraphicsSubResourceGetMappedArray(&array, m_resource, 0, 0) != cudaSuccess || !array) {
        cudaGraphicsUnmapResources(1, &m_resource, stream);
        return 0;
    }
    cudaResourceDesc resDesc{};
    resDesc.resType = cudaResourceTypeArray;
    resDesc.res.array.array = array;
    if (cudaCreateSurfaceObject(&m_surface, &resDesc) != cudaSuccess) {
        m_surface = 0;
        cudaGraphicsUnmapResources(1, &m_resource, stream);
        return 0;
    }
    m_mapped = true;
    return m_surface;
}

void KisCudaGLTextureInterop::unmapSurface(cudaStream_t stream)
{
    if (!m_mapped || !m_resource) {
        return;
    }
    if (m_surface != 0) {
        cudaDestroySurfaceObject(m_surface);
        m_surface = 0;
    }
    if (QOpenGLContext::currentContext()) {
        cudaGraphicsUnmapResources(1, &m_resource, stream);
    }
    m_mapped = false;
}
