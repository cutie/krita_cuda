/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisGpuCanvasPresenter.h"
#include "KisProofingConfiguration.h"
#include <QtConcurrent>
#include <KoColor.h>
#include <QScopedPointer>
#include "KisCudaContext.h"
#include "KisCudaKernels.h"
#include "KisGpuProfiler.h"
#include "KisGpuTileCache.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <QHash>
#include <QOpenGLContext>
#include <QtGui/qopengl.h>
#include <cuda_gl_interop.h>

#include <KoColorModelStandardIds.h>
#include <KoColorProfile.h>
#include <KoColorSpace.h>
#include <KoColorSpaceRegistry.h>
#include <kis_debug.h>

#include <algorithm>
#include <cstring>
#include <vector>

#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif
#ifndef GL_RGBA16
#define GL_RGBA16 0x805B
#endif
#ifndef GL_RGBA16F
#define GL_RGBA16F 0x881A
#endif
#ifndef GL_RGBA32F
#define GL_RGBA32F 0x8814
#endif

namespace {

constexpr int MAX_LEVELS = 12;
constexpr int LUT_SIZE = 65;
constexpr int PROOF_LUT_SIZE = 65;   // the CPU path's own 8-bit LCMS transform is the ±5-level limit, not the grid

struct TextureEntry {
    cudaGraphicsResource *resource = nullptr;
    cudaArray_t arrays[MAX_LEVELS] = {};
    cudaSurfaceObject_t surfaces[MAX_LEVELS] = {};
};

float halfToFloat(uint16_t h)
{
    const uint32_t sign = uint32_t(h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x3FFu;
    uint32_t bits;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            exp = 127 - 15 + 1;
            while (!(mant & 0x400u)) {
                mant <<= 1;
                --exp;
            }
            mant &= 0x3FFu;
            bits = sign | (exp << 23) | (mant << 13);
        }
    } else if (exp == 0x1F) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 127 - 15) << 23) | (mant << 13);
    }
    float f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

int srcFormatFor(KisGpuPixelFormat fmt)
{
    switch (fmt) {
    case KisGpuPixelFormat::RGBA8:   return KisCuda::PresentSrcBGRA8;
    case KisGpuPixelFormat::RGBA16:  return KisCuda::PresentSrcBGRA16;
    case KisGpuPixelFormat::RGBA16F: return KisCuda::PresentSrcRGBA16F;
    case KisGpuPixelFormat::RGBA32F: return KisCuda::PresentSrcRGBA32F;
    default: return -1;
    }
}

int dstFormatFor(int glInternalFormat)
{
    switch (glInternalFormat) {
    case GL_RGBA8:   return KisCuda::PresentDstRGBA8;
    case GL_RGBA16:  return KisCuda::PresentDstRGBA16;
    case GL_RGBA16F: return KisCuda::PresentDstRGBA16F;
    case GL_RGBA32F: return KisCuda::PresentDstRGBA32F;
    default: return -1;
    }
}

void decodePixel(int srcFormat, const quint8 *px, float out[4])
{
    switch (srcFormat) {
    case KisCuda::PresentSrcBGRA8:
        out[0] = px[2] / 255.0f; out[1] = px[1] / 255.0f; out[2] = px[0] / 255.0f; out[3] = px[3] / 255.0f;
        break;
    case KisCuda::PresentSrcBGRA16: {
        const uint16_t *p = reinterpret_cast<const uint16_t *>(px);
        out[0] = p[2] / 65535.0f; out[1] = p[1] / 65535.0f; out[2] = p[0] / 65535.0f; out[3] = p[3] / 65535.0f;
        break;
    }
    case KisCuda::PresentSrcRGBA16F: {
        const uint16_t *p = reinterpret_cast<const uint16_t *>(px);
        for (int i = 0; i < 4; ++i) out[i] = halfToFloat(p[i]);
        break;
    }
    case KisCuda::PresentSrcRGBA32F:
        std::memcpy(out, px, 4 * sizeof(float));
        break;
    default:
        out[0] = out[1] = out[2] = out[3] = 0.0f;
    }
}

size_t align16(size_t v) { return (v + 15) & ~size_t(15); }

} // namespace

struct KisGpuCanvasPresenter::Private {
    bool configured = false;
    int srcFormat = -1;
    int dstFormat = -1;
    int texW = 0;
    int texH = 0;
    int numMipmapLevels = 0;

    cudaArray_t lutArray = nullptr;
    bool proofing = false;
    int lutSize = LUT_SIZE;
    QString cachedProofKey;
    bool gamutWarningEnabled = false;
    float gamutWarningColor[3] = {0, 0, 0};
    bool cachedGamutWarning = false;
    float cachedWarningColor[3] = {0, 0, 0};
    std::vector<float4> cachedProofLut;
    cudaTextureObject_t lutTexture = 0;

    QHash<unsigned int, TextureEntry> textures;

    uint8_t *hostStaging = nullptr;
    void *deviceStaging = nullptr;
    size_t stagingCapacity = 0;
    cudaEvent_t stagingFree = nullptr;
    bool stagingPending = false;

    ~Private()
    {
        releaseAll();
        destroyLut();
        if (stagingPending && stagingFree) cudaEventSynchronize(stagingFree);
        if (stagingFree) cudaEventDestroy(stagingFree);
        if (hostStaging) cudaFreeHost(hostStaging);
        if (deviceStaging) cudaFree(deviceStaging);
    }

    void destroyLut()
    {
        if (lutTexture) {
            cudaDestroyTextureObject(lutTexture);
            lutTexture = 0;
        }
        if (lutArray) {
            cudaFreeArray(lutArray);
            lutArray = nullptr;
        }
    }

    static void destroyEntry(TextureEntry &e)
    {
        for (int i = 0; i < MAX_LEVELS; ++i) {
            if (e.surfaces[i]) {
                cudaDestroySurfaceObject(e.surfaces[i]);
                e.surfaces[i] = 0;
            }
            e.arrays[i] = nullptr;
        }
        if (e.resource) {
            // Never call cudaGraphicsUnregisterResource without a live, current GL context
            // (NVIDIA libcuda crashes if the owning GL context was already destroyed).
            if (QOpenGLContext::currentContext()) {
                cudaGraphicsUnregisterResource(e.resource);
            }
            e.resource = nullptr;
        }
    }

    void releaseAll()
    {
        if (textures.isEmpty()) return;
        // Pending kernels may still reference the surfaces
        KisCudaContext::instance()->synchronizeCompute();
        for (auto it = textures.begin(); it != textures.end(); ++it) {
            destroyEntry(it.value());
        }
        textures.clear();
    }

    bool ensureStaging(size_t bytes)
    {
        if (stagingPending) {
            cudaEventSynchronize(stagingFree);
            stagingPending = false;
        }
        if (bytes <= stagingCapacity) return true;
        const size_t cap = std::max<size_t>(bytes * 2, 1 << 20);
        if (hostStaging) cudaFreeHost(hostStaging);
        if (deviceStaging) cudaFree(deviceStaging);
        hostStaging = nullptr;
        deviceStaging = nullptr;
        stagingCapacity = 0;
        if (cudaHostAlloc(reinterpret_cast<void **>(&hostStaging), cap, cudaHostAllocDefault) != cudaSuccess) {
            hostStaging = nullptr;
            return false;
        }
        if (cudaMalloc(&deviceStaging, cap) != cudaSuccess) {
            cudaFreeHost(hostStaging);
            hostStaging = nullptr;
            deviceStaging = nullptr;
            return false;
        }
        stagingCapacity = cap;
        return true;
    }

    bool buildLut(const KoColorSpace *projectionCs,
                  const KoColorSpace *textureCs,
                  KoColorConversionTransformation::Intent intent,
                  KoColorConversionTransformation::ConversionFlags flags,
                  const KisProofingConfiguration *proofing = nullptr)
    {
        destroyLut();
        KoColorSpaceRegistry *reg = KoColorSpaceRegistry::instance();
        const KoColorSpace *src16 = reg->colorSpace(RGBAColorModelID.id(), Integer16BitsColorDepthID.id(), projectionCs->profile());
        const KoColorSpace *dst16 = reg->colorSpace(RGBAColorModelID.id(), Integer16BitsColorDepthID.id(), textureCs->profile());
        if (!src16 || !dst16) return false;

        const int n = proofing ? PROOF_LUT_SIZE : LUT_SIZE;
        lutSize = n;
        const int count = n * n * n;
        const size_t nCount = static_cast<size_t>(count);
        std::vector<uint8_t> outOfGamut;
        gamutWarningEnabled = false;

        // Creating a proofing transform (e.g. through CMYK) is the expensive
        // part: keep the last proofing table, so toggling soft proofing off
        // and on again (or a canvas reconfigure) reuses it.
        QString key;
        if (proofing) {
            QDebug(&key) << projectionCs->profile()->name() << textureCs->profile()->name() << int(intent)
                         << int(flags) << proofing->proofingModel << proofing->proofingDepth
                         << proofing->proofingProfile << int(proofing->conversionIntent)
                         << int(proofing->displayFlags) << proofing->useBlackPointCompensationFirstTransform
                         << proofing->warningColor.toQColor().name(QColor::HexArgb) << n;
            if (key == cachedProofKey && cachedProofLut.size() == nCount) {
                gamutWarningEnabled = cachedGamutWarning;
                std::copy(cachedWarningColor, cachedWarningColor + 3, gamutWarningColor);
                return uploadLut(cachedProofLut, n);
            }
        }
        std::vector<uint16_t> src(nCount * 4);
        std::vector<uint16_t> dst(nCount * 4);
        for (int b = 0, i = 0; b < n; ++b) {
            for (int g = 0; g < n; ++g) {
                for (int r = 0; r < n; ++r, ++i) {
                    uint16_t *p = &src[size_t(i) * 4];
                    p[0] = uint16_t((b * 65535 + (n - 1) / 2) / (n - 1)); // Krita BGRA16
                    p[1] = uint16_t((g * 65535 + (n - 1) / 2) / (n - 1));
                    p[2] = uint16_t((r * 65535 + (n - 1) / 2) / (n - 1));
                    p[3] = 65535;
                }
            }
        }
        if (proofing) {
            // The same proofing transform the CPU texture path builds
            // (KisOpenGLUpdateInfoBuilder / KisTextureTileUpdateInfo), sampled
            // on the LUT grid instead of run per tile.
            const KoColorSpace *proofingSpace = reg->colorSpace(proofing->proofingModel, proofing->proofingDepth,
                                                                proofing->proofingProfile);
            if (!proofingSpace) return false;
            KisProofingConfiguration cfg = *proofing;      // determine*() are non-const
            // IccColorSpaceEngine reads the warning as 8-bit BGR bytes (the
            // alarm codes), whatever the transform's depth: give it 8-bit.
            const KoColorSpace *dst8 = reg->colorSpace(RGBAColorModelID.id(), Integer8BitsColorDepthID.id(),
                                                       textureCs->profile());
            if (!dst8) return false;
            KoColor warning = cfg.warningColor.convertedTo(dst8);
            KoColorConversionTransformation::ConversionFlags displayFlags = cfg.determineDisplayFlags(flags);
            // Colour from the transform WITHOUT the gamut check (it
            // interpolates cleanly); the check, a yes/no decision, goes into
            // the LUT's w and is thresholded in the kernel.
            const bool gamutCheck = displayFlags.testFlag(KoColorConversionTransformation::GamutCheck);
            displayFlags.setFlag(KoColorConversionTransformation::GamutCheck, false);
            QScopedPointer<KoColorConversionTransformation> t(src16->createProofingTransform(
                dst16, proofingSpace, cfg.conversionIntent, cfg.determineDisplayIntent(intent),
                cfg.useBlackPointCompensationFirstTransform, warning.data(), displayFlags));
            if (!t) return false;
            QScopedPointer<KoColorConversionTransformation> check;
            if (gamutCheck) {
                // an alarm colour no proofed colour can produce, to tell
                // "out of gamut" apart reliably
                quint8 alarm8[4] = {1, 2, 3, 255};               // BGRA 8-bit, see IccColorSpaceEngine
                check.reset(src16->createProofingTransform(
                    dst16, proofingSpace, cfg.conversionIntent, cfg.determineDisplayIntent(intent),
                    cfg.useBlackPointCompensationFirstTransform, alarm8,
                    displayFlags | KoColorConversionTransformation::GamutCheck));
                if (!check) return false;
                const quint8 *w = warning.data();
                gamutWarningColor[0] = w[2] / 255.0f;            // texture order R, G, B
                gamutWarningColor[1] = w[1] / 255.0f;
                gamutWarningColor[2] = w[0] / 255.0f;
            }
            gamutWarningEnabled = gamutCheck;
            // LCMS transforms are reentrant: convert the grid in parallel chunks
            const int chunk = 16384;
            QVector<int> starts;
            for (int i = 0; i < count; i += chunk) starts << i;
            if (gamutCheck) outOfGamut.assign(nCount, 0);
            QtConcurrent::blockingMap(starts, [&](int i0) {
                const int len = std::min(chunk, count - i0);
                t->transform(reinterpret_cast<const quint8 *>(src.data() + size_t(i0) * 4),
                             reinterpret_cast<quint8 *>(dst.data() + size_t(i0) * 4), qint32(len));
                if (check) {
                    std::vector<uint16_t> probe(size_t(len) * 4);
                    check->transform(reinterpret_cast<const quint8 *>(src.data() + size_t(i0) * 4),
                                     reinterpret_cast<quint8 *>(probe.data()), qint32(len));
                    for (int k = 0; k < len; ++k) {
                        // the alarm lands in output order: BGRA16 = {1,2,3} * 256
                        const uint16_t *q = &probe[size_t(k) * 4];
                        outOfGamut[size_t(i0 + k)] = (q[0] == 1 * 256 && q[1] == 2 * 256 && q[2] == 3 * 256);
                    }
                }
            });
            if (check) {
                // LCMS alarm codes are global: put the configured warning colour
                // back for everything else (the CPU path's proofing transforms)
                QScopedPointer<KoColorConversionTransformation> restore(src16->createProofingTransform(
                    dst16, proofingSpace, cfg.conversionIntent, cfg.determineDisplayIntent(intent),
                    cfg.useBlackPointCompensationFirstTransform, warning.data(),
                    displayFlags | KoColorConversionTransformation::GamutCheck));
            }
        } else {
            src16->convertPixelsTo(reinterpret_cast<const quint8 *>(src.data()),
                                   reinterpret_cast<quint8 *>(dst.data()),
                                   dst16, quint32(count), intent, flags);
        }

        std::vector<float4> lut(nCount);
        for (int i = 0; i < count; ++i) {
            const uint16_t *p = &dst[size_t(i) * 4];
            lut[size_t(i)] = make_float4(p[2] / 65535.0f, p[1] / 65535.0f, p[0] / 65535.0f,
                                         outOfGamut.empty() ? 0.0f : float(outOfGamut[size_t(i)]));
        }
        if (proofing) {
            cachedProofKey = key;
            cachedProofLut = lut;
            cachedGamutWarning = gamutWarningEnabled;
            std::copy(gamutWarningColor, gamutWarningColor + 3, cachedWarningColor);
        }
        return uploadLut(lut, n);
    }

    bool uploadLut(const std::vector<float4> &lut, int n)
    {

        const cudaChannelFormatDesc desc = cudaCreateChannelDesc<float4>();
        const cudaExtent extent = make_cudaExtent(n, n, n);
        if (cudaMalloc3DArray(&lutArray, &desc, extent) != cudaSuccess) {
            lutArray = nullptr;
            return false;
        }
        cudaMemcpy3DParms copy{};
        copy.srcPtr = make_cudaPitchedPtr(const_cast<float4 *>(lut.data()), size_t(n) * sizeof(float4), n, n);
        copy.dstArray = lutArray;
        copy.extent = extent;
        copy.kind = cudaMemcpyHostToDevice;
        if (cudaMemcpy3D(&copy) != cudaSuccess) {
            destroyLut();
            return false;
        }
        cudaResourceDesc res{};
        res.resType = cudaResourceTypeArray;
        res.res.array.array = lutArray;
        cudaTextureDesc tex{};
        tex.addressMode[0] = tex.addressMode[1] = tex.addressMode[2] = cudaAddressModeClamp;
        tex.filterMode = cudaFilterModeLinear;
        tex.readMode = cudaReadModeElementType;
        tex.normalizedCoords = 1;
        if (cudaCreateTextureObject(&lutTexture, &res, &tex, nullptr) != cudaSuccess) {
            lutTexture = 0;
            destroyLut();
            return false;
        }
        return true;
    }
};

KisGpuCanvasPresenter::KisGpuCanvasPresenter()
    : m_d(new Private)
{
}

KisGpuCanvasPresenter::~KisGpuCanvasPresenter()
{
    delete m_d;
}

bool KisGpuCanvasPresenter::isAvailableForCurrentGLContext()
{
    if (!QOpenGLContext::currentContext()) return false;
    KisCudaContext *ctx = KisCudaContext::instance();
    if (!ctx->isAvailable()) return false;

    unsigned int count = 0;
    int devices[8] = {};
    if (cudaGLGetDevices(&count, devices, 8, cudaGLDeviceListAll) != cudaSuccess) {
        cudaGetLastError();
        return false;
    }
    for (unsigned int i = 0; i < count; ++i) {
        if (devices[i] == ctx->primaryDevice()) return true;
    }
    return false;
}

bool KisGpuCanvasPresenter::configure(const KoColorSpace *projectionCs,
                                      const KoColorSpace *textureCs,
                                      KoColorConversionTransformation::Intent renderingIntent,
                                      KoColorConversionTransformation::ConversionFlags conversionFlags,
                                      int glInternalFormat,
                                      int textureWidth,
                                      int textureHeight,
                                      int numMipmapLevels,
                                      const KisProofingConfiguration *proofing)
{
    m_d->configured = false;
    m_d->releaseAll();
    m_d->destroyLut();

    if (!projectionCs || !textureCs || !KisCudaContext::instance()->isAvailable()) return false;
    if (numMipmapLevels < 0 || numMipmapLevels + 1 > MAX_LEVELS) return false;

    m_d->srcFormat = srcFormatFor(kisGpuFormatFromColorSpace(projectionCs));
    m_d->dstFormat = dstFormatFor(glInternalFormat);
    if (m_d->srcFormat < 0 || m_d->dstFormat < 0) return false;
    if (textureCs->colorModelId() != RGBAColorModelID) return false;

    const bool proof = proofing && proofing->displayFlags.testFlag(KoColorConversionTransformation::SoftProofing);
    m_d->proofing = proof;
    const bool sameProfile = (*projectionCs->profile() == *textureCs->profile());
    m_d->destroyLut();
    if (!sameProfile || proof) {
        // Display-referred LUT domain is [0,1]; unbounded float data keeps the exact CPU path.
        if (m_d->srcFormat == KisCuda::PresentSrcRGBA16F || m_d->srcFormat == KisCuda::PresentSrcRGBA32F) {
            return false;
        }
        cudaSetDevice(KisCudaContext::instance()->primaryDevice());
        if (!m_d->buildLut(projectionCs, textureCs, renderingIntent, conversionFlags,
                           proof ? proofing : nullptr)) return false;
    }

    if (!m_d->stagingFree) {
        if (cudaEventCreateWithFlags(&m_d->stagingFree, cudaEventDisableTiming) != cudaSuccess) {
            m_d->stagingFree = nullptr;
            return false;
        }
    }

    m_d->texW = textureWidth;
    m_d->texH = textureHeight;
    m_d->numMipmapLevels = numMipmapLevels;
    m_d->configured = true;
    return true;
}

bool KisGpuCanvasPresenter::isConfigured() const
{
    return m_d->configured;
}

bool KisGpuCanvasPresenter::updateProofing(const KoColorSpace *projectionCs,
                                           const KoColorSpace *textureCs,
                                           KoColorConversionTransformation::Intent renderingIntent,
                                           KoColorConversionTransformation::ConversionFlags conversionFlags,
                                           const KisProofingConfiguration *proofing)
{
    if (!m_d->configured || !projectionCs || !textureCs) return false;
    if (m_d->srcFormat == KisCuda::PresentSrcRGBA16F || m_d->srcFormat == KisCuda::PresentSrcRGBA32F) return false;
    const bool proof = proofing && proofing->displayFlags.testFlag(KoColorConversionTransformation::SoftProofing);
    const bool sameProfile = (*projectionCs->profile() == *textureCs->profile());
    cudaSetDevice(KisCudaContext::instance()->primaryDevice());
    KisCudaContext::instance()->synchronizeCompute();      // no present may be reading the old LUT
    m_d->destroyLut();
    m_d->proofing = proof;
    if (!sameProfile || proof) {
        if (!m_d->buildLut(projectionCs, textureCs, renderingIntent, conversionFlags, proof ? proofing : nullptr)) {
            m_d->configured = false;
            return false;
        }
    }
    return true;
}

bool KisGpuCanvasPresenter::isProofing() const
{
    return m_d->proofing;
}

bool KisGpuCanvasPresenter::usesColorLut() const
{
    return m_d->lutTexture != 0;
}

bool KisGpuCanvasPresenter::preRegisterTexture(unsigned int textureId)
{
    if (!m_d->configured || textureId == 0 || !QOpenGLContext::currentContext()) return false;
    if (m_d->textures.contains(textureId)) return true;
    cudaSetDevice(KisCudaContext::instance()->primaryDevice());
    TextureEntry e;
    if (cudaGraphicsGLRegisterImage(&e.resource, textureId, GL_TEXTURE_2D,
                                    cudaGraphicsRegisterFlagsSurfaceLoadStore) != cudaSuccess) {
        cudaGetLastError();
        return false;
    }
    m_d->textures.insert(textureId, e);
    return true;
}

void KisGpuCanvasPresenter::releaseTexture(unsigned int textureId)
{
    auto it = m_d->textures.find(textureId);
    if (it == m_d->textures.end()) return;
    KisCudaContext::instance()->synchronizeCompute();
    Private::destroyEntry(it.value());
    m_d->textures.erase(it);
}

void KisGpuCanvasPresenter::releaseAllTextures()
{
    m_d->releaseAll();
}

bool KisGpuCanvasPresenter::present(const KisGpuLayerMirror &projection,
                                    const QRect &imageBounds,
                                    const QVector<KisGpuGLTileTarget> &targets,
                                    const quint8 *defaultPixel,
                                    bool generateMips)
{
    if (!m_d->configured || imageBounds.isEmpty() || !QOpenGLContext::currentContext()) return false;
    if (srcFormatFor(projection.format()) != m_d->srcFormat) return false;
    if (targets.isEmpty()) return true;

    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    cudaStream_t stream = ctx->computeStream();

    const int levels = generateMips ? (m_d->numMipmapLevels + 1) : 1;

    // 1. Register any unseen GL textures first (before taking pointers into QHash!)
    QRect neededImageRect;
    for (const KisGpuGLTileTarget &t : targets) {
        if (!m_d->textures.contains(t.textureId)) {
            TextureEntry e;
            if (cudaGraphicsGLRegisterImage(&e.resource, t.textureId, GL_TEXTURE_2D,
                                            cudaGraphicsRegisterFlagsSurfaceLoadStore) != cudaSuccess) {
                cudaGetLastError();
                warnKrita << "KisGpuCanvasPresenter: failed to register GL texture" << t.textureId;
                return false;
            }
            m_d->textures.insert(t.textureId, e);
        }

        // Border texels outside the image replicate edge pixels, so clamp each corner
        const QRect img = t.texelRect.translated(t.textureRectInImagePixels.topLeft());
        const int x0 = std::clamp(img.left(), imageBounds.left(), imageBounds.right());
        const int x1 = std::clamp(img.right(), imageBounds.left(), imageBounds.right());
        const int y0 = std::clamp(img.top(), imageBounds.top(), imageBounds.bottom());
        const int y1 = std::clamp(img.bottom(), imageBounds.top(), imageBounds.bottom());
        neededImageRect |= QRect(QPoint(x0, y0), QPoint(x1, y1));
    }

    std::vector<cudaGraphicsResource *> resources;
    std::vector<TextureEntry *> entries;
    resources.reserve(static_cast<size_t>(targets.size()));
    entries.reserve(static_cast<size_t>(targets.size()));
    for (const KisGpuGLTileTarget &t : targets) {
        auto it = m_d->textures.find(t.textureId);
        resources.push_back(it->resource);
        entries.push_back(&it.value());
    }

    const bool prof = KisGpuProfiler::enabled();
    QElapsedTimer tTotal, tStage;
    static QElapsedTimer s_lastPresent;
    double dtMs = 0.0;
    if (prof) {
        dtMs = s_lastPresent.isValid() ? s_lastPresent.nsecsElapsed() * 1e-6 : 0.0;
        s_lastPresent.restart();
        tTotal.start();
        tStage.start();
    }

    // 2. Map all in one call, refresh surface objects only when the backing array moved
    if (cudaGraphicsMapResources(int(resources.size()), resources.data(), stream) != cudaSuccess) {
        cudaGetLastError();
        return false;
    }
    const double mapMs = prof ? tStage.nsecsElapsed() * 1e-6 : 0.0;
    if (prof) tStage.restart();
    bool ok = true;
    for (TextureEntry *e : entries) {
        for (int l = 0; l < levels && ok; ++l) {
            cudaArray_t arr = nullptr;
            if (cudaGraphicsSubResourceGetMappedArray(&arr, e->resource, 0, unsigned(l)) != cudaSuccess || !arr) {
                cudaGetLastError();
                ok = false;
                break;
            }
            if (arr != e->arrays[l] || !e->surfaces[l]) {
                if (e->surfaces[l]) cudaDestroySurfaceObject(e->surfaces[l]);
                cudaResourceDesc rd{};
                rd.resType = cudaResourceTypeArray;
                rd.res.array.array = arr;
                if (cudaCreateSurfaceObject(&e->surfaces[l], &rd) != cudaSuccess) {
                    e->surfaces[l] = 0;
                    ok = false;
                    break;
                }
                e->arrays[l] = arr;
            }
        }
        if (!ok) break;
    }
    if (!ok) {
        cudaGraphicsUnmapResources(int(resources.size()), resources.data(), stream);
        return false;
    }

    const double surfMs = prof ? tStage.nsecsElapsed() * 1e-6 : 0.0;
    if (prof) tStage.restart();

    // 3. Build dense macro-tile table + jobs into one pinned staging block
    const int c0 = KisGpuLayerMirror::pixelToMacroCoord(neededImageRect.left());
    const int r0 = KisGpuLayerMirror::pixelToMacroCoord(neededImageRect.top());
    const int c1 = KisGpuLayerMirror::pixelToMacroCoord(neededImageRect.right());
    const int r1 = KisGpuLayerMirror::pixelToMacroCoord(neededImageRect.bottom());
    const int cols = c1 - c0 + 1;
    const int rows = r1 - r0 + 1;

    const size_t tableBytes = align16(size_t(cols) * size_t(rows) * sizeof(uint8_t *));
    const size_t jobsBytes = align16(size_t(targets.size()) * sizeof(KisCuda::PresentJob));
    const size_t mipBytesPerLevel = align16(size_t(targets.size()) * sizeof(KisCuda::MipJob));
    const size_t total = tableBytes + jobsBytes + mipBytesPerLevel * size_t(std::max(0, levels - 1));

    if (!m_d->ensureStaging(total)) {
        cudaGraphicsUnmapResources(int(resources.size()), resources.data(), stream);
        return false;
    }

    uint8_t *h = m_d->hostStaging;
    uint8_t *d = static_cast<uint8_t *>(m_d->deviceStaging);

    uint8_t **hTable = reinterpret_cast<uint8_t **>(h);
    projection.fillTilePtrGrid(c0, r0, cols, rows, hTable);

    KisCuda::PresentJob *hJobs = reinterpret_cast<KisCuda::PresentJob *>(h + tableBytes);
    int maxW = 0, maxH = 0;
    for (int i = 0; i < targets.size(); ++i) {
        const KisGpuGLTileTarget &t = targets[i];
        KisCuda::PresentJob &j = hJobs[i];
        j.surface = entries[size_t(i)]->surfaces[0];
        j.texOriginX = t.textureRectInImagePixels.x();
        j.texOriginY = t.textureRectInImagePixels.y();
        j.x0 = t.texelRect.x();
        j.y0 = t.texelRect.y();
        j.w = t.texelRect.width();
        j.h = t.texelRect.height();
        maxW = std::max(maxW, j.w);
        maxH = std::max(maxH, j.h);
    }

    std::vector<int> mipMaxW(size_t(levels), 0), mipMaxH(size_t(levels), 0);
    for (int l = 1; l < levels; ++l) {
        KisCuda::MipJob *hMip = reinterpret_cast<KisCuda::MipJob *>(h + tableBytes + jobsBytes + mipBytesPerLevel * size_t(l - 1));
        const int lw = std::max(1, m_d->texW >> l);
        const int lh = std::max(1, m_d->texH >> l);
        for (int i = 0; i < targets.size(); ++i) {
            const QRect &tr = targets[i].texelRect;
            KisCuda::MipJob &m = hMip[i];
            m.src = entries[size_t(i)]->surfaces[l - 1];
            m.dst = entries[size_t(i)]->surfaces[l];
            m.srcW = std::max(1, m_d->texW >> (l - 1));
            m.srcH = std::max(1, m_d->texH >> (l - 1));
            const int x0 = std::clamp(tr.left() >> l, 0, lw - 1);
            const int y0 = std::clamp(tr.top() >> l, 0, lh - 1);
            const int x1 = std::clamp(tr.right() >> l, 0, lw - 1);
            const int y1 = std::clamp(tr.bottom() >> l, 0, lh - 1);
            m.x0 = x0;
            m.y0 = y0;
            m.w = x1 - x0 + 1;
            m.h = y1 - y0 + 1;
            mipMaxW[size_t(l)] = std::max(mipMaxW[size_t(l)], m.w);
            mipMaxH[size_t(l)] = std::max(mipMaxH[size_t(l)], m.h);
        }
    }

    cudaMemcpyAsync(d, h, total, cudaMemcpyHostToDevice, stream);
    cudaEventRecord(m_d->stagingFree, stream);
    m_d->stagingPending = true;

    KisCuda::PresentTileTable table;
    table.d_tiles = reinterpret_cast<const uint8_t *const *>(d);
    table.originCol = c0;
    table.originRow = r0;
    table.cols = cols;
    table.rows = rows;

    KisCuda::PresentParams params{};
    params.srcFormat = m_d->srcFormat;
    params.dstFormat = m_d->dstFormat;
    params.clampX0 = imageBounds.left();
    params.clampY0 = imageBounds.top();
    params.clampX1 = imageBounds.right();
    params.clampY1 = imageBounds.bottom();
    if (defaultPixel) {
        decodePixel(m_d->srcFormat, defaultPixel, params.defaultPixel);
    }
    params.lut = m_d->lutTexture;
    params.lutSize = m_d->lutSize;
    params.gamutWarning = (m_d->lutTexture && m_d->gamutWarningEnabled) ? 1 : 0;
    std::copy(m_d->gamutWarningColor, m_d->gamutWarningColor + 3, params.warningColor);

    // 4. Level 0 present, then GPU mip pyramid (replaces GUI-thread glGenerateMipmap)
    KisCuda::launchPresentToGLSurfaces(reinterpret_cast<const KisCuda::PresentJob *>(d + tableBytes),
                                       targets.size(), maxW, maxH, table, params, stream);
    for (int l = 1; l < levels; ++l) {
        KisCuda::launchDownsampleMipLevel(
            reinterpret_cast<const KisCuda::MipJob *>(d + tableBytes + jobsBytes + mipBytesPerLevel * size_t(l - 1)),
            targets.size(), mipMaxW[size_t(l)], mipMaxH[size_t(l)], m_d->dstFormat, stream);
    }

    const double launchMs = prof ? tStage.nsecsElapsed() * 1e-6 : 0.0;
    if (prof) tStage.restart();

    const cudaError_t launchErr = cudaGetLastError();
    cudaGraphicsUnmapResources(int(resources.size()), resources.data(), stream);
    cudaStreamSynchronize(stream);
    if (prof) {
        const double unmapMs = tStage.nsecsElapsed() * 1e-6;
        const double totalMs = tTotal.nsecsElapsed() * 1e-6;
        KisGpuProfiler::log("GL_PRESENT targets=%d rect=%dx%d dt=%.1fms map=%.2fms surf=%.2fms prep+launch=%.2fms unmap=%.2fms total=%.2fms",
                            targets.size(), neededImageRect.width(), neededImageRect.height(),
                            dtMs, mapMs, surfMs, launchMs, unmapMs, totalMs);
    }
    if (launchErr != cudaSuccess) {
        warnKrita << "KisGpuCanvasPresenter: kernel launch failed:" << cudaGetErrorString(launchErr);
        return false;
    }
    return true;
}
