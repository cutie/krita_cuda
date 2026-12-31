/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisGpuStrokeSession.h"
#include "KisCudaContext.h"
#include "KisGpuImageOps.h"
#include "KisGpuImageOpsKernels.h"
#include "KisGpuProfiler.h"

#include <QHash>
#include <QImage>
#include <QMutex>
#include <QMutexLocker>
#include <QRegion>
#include <QSet>
#include <QtMath>

#include <KoAlphaDarkenParamsWrapper.h>
#include <KoColor.h>
#include <KoColorModelStandardIds.h>
#include <KoColorSpace.h>
#include <KoCompositeOpRegistry.h>
#include <kundo2command.h>

#include <KisGpuMergeHook.h>
#include <brushengine/kis_paint_information.h>
#include <filter/kis_filter_configuration.h>
#include <kis_abstract_projection_plane.h>
#include <kis_auto_brush.h>
#include <kis_base_mask_generator.h>
#include <kis_brush.h>
#include <kis_command_utils.h>
#include <kis_cubic_curve.h>
#include <kis_curve_circle_mask_generator.h>
#include <kis_dab_shape.h>
#include <kis_group_layer.h>
#include <kis_image.h>
#include <kis_image_animation_interface.h>
#include <kis_imagepipe_brush.h>
#include <kis_layer.h>
#include <kis_node.h>
#include <kis_paint_device.h>
#include <kis_paint_device_frames_interface.h>
#include <kis_paint_layer.h>
#include <KisLinkedPalette.h>
#include <KisSpriteLayer.h>
#include <kis_painter.h>
#include <kis_psd_layer_style.h>
#include <kis_projection_leaf.h>
#include <kis_selection.h>
#include <kis_transaction.h>
#include <kis_transparency_mask.h>
#include <kis_layer_style_projection_plane.h>
#include <kis_onion_skin_compositor.h>
#include <functional>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <vector>

namespace
{

float halfBitsToFloat(uint16_t h)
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
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

int toCudaColorFmt(KisGpuPixelFormat fmt)
{
    switch (fmt) {
    case KisGpuPixelFormat::RGBA8:   return KisCuda::FmtBGRA8;
    case KisGpuPixelFormat::RGBA16:  return KisCuda::FmtBGRA16;
    case KisGpuPixelFormat::RGBA16F: return KisCuda::FmtRGBA16F;
    case KisGpuPixelFormat::RGBA32F: return KisCuda::FmtRGBA32F;
    default: return -1;
    }
}

void decodeColorNormalized(int cudaColorFmt, const uint8_t *raw, float outRgba[4])
{
    switch (cudaColorFmt) {
    case KisCuda::FmtBGRA8:
        outRgba[0] = raw[2] / 255.0f;
        outRgba[1] = raw[1] / 255.0f;
        outRgba[2] = raw[0] / 255.0f;
        outRgba[3] = raw[3] / 255.0f;
        break;
    case KisCuda::FmtBGRA16: {
        const uint16_t *p = reinterpret_cast<const uint16_t *>(raw);
        outRgba[0] = p[2] / 65535.0f;
        outRgba[1] = p[1] / 65535.0f;
        outRgba[2] = p[0] / 65535.0f;
        outRgba[3] = p[3] / 65535.0f;
        break;
    }
    case KisCuda::FmtRGBA16F: {
        const uint16_t *p = reinterpret_cast<const uint16_t *>(raw);
        for (int i = 0; i < 4; ++i) outRgba[i] = halfBitsToFloat(p[i]);
        break;
    }
    case KisCuda::FmtRGBA32F:
        std::memcpy(outRgba, raw, 4 * sizeof(float));
        break;
    default:
        outRgba[0] = outRgba[1] = outRgba[2] = outRgba[3] = 0.0f;
        break;
    }
}

uint8_t channelMaskFromFlags(const QBitArray &flags, int cudaColorFmt, bool forceAlphaLock = false)
{
    uint8_t mask = KisCuda::CHANNEL_MASK_ALL;
    if (flags.size() == 4) {
        mask = 0;
        if (cudaColorFmt == KisCuda::FmtBGRA8 || cudaColorFmt == KisCuda::FmtBGRA16) {
            if (flags.testBit(2)) mask |= 1u; // Red
            if (flags.testBit(1)) mask |= 2u; // Green
            if (flags.testBit(0)) mask |= 4u; // Blue
            if (flags.testBit(3)) mask |= 8u; // Alpha
        } else {
            if (flags.testBit(0)) mask |= 1u; // Red
            if (flags.testBit(1)) mask |= 2u; // Green
            if (flags.testBit(2)) mask |= 4u; // Blue
            if (flags.testBit(3)) mask |= 8u; // Alpha
        }
    }
    if (forceAlphaLock) {
        mask &= ~uint8_t(8u);
    }
    return mask;
}

inline uint64_t packMacroKey(int col, int row)
{
    return (uint64_t(uint32_t(col)) << 32) | uint64_t(uint32_t(row));
}

KisTransparencyMaskSP findSingleTransparencyMask(KisLayer *layer, bool *hasUnsupportedMask)
{
    *hasUnsupportedMask = false;
    KisTransparencyMaskSP found;
    for (KisNodeSP child = layer->firstChild(); child; child = child->nextSibling()) {
        if (!child->visible()) continue;
        if (KisTransparencyMask *tm = qobject_cast<KisTransparencyMask *>(child.data())) {
            if (found) {
                *hasUnsupportedMask = true;
                return nullptr;
            }
            found = tm;
        } else if (child->inherits("KisEffectMask")) {
            *hasUnsupportedMask = true;
            return nullptr;
        }
    }
    return found;
}

// Cached CUDA brush tip texture (persists across strokes)
struct CachedBrushTipTexture {
    cudaArray_t array = nullptr;
    cudaTextureObject_t texObj = 0;
    int width = 0;
    int height = 0;
};

class BrushTipTextureCache
{
public:
    static BrushTipTextureCache *instance()
    {
        static BrushTipTextureCache s_cache;
        return &s_cache;
    }

    cudaTextureObject_t getOrUpload(const KisBrushSP &brush, int tipApp, int *outBaseW, int *outBaseH)
    {
        if (!brush) return 0;

        KisBrush *effectiveBrush = brush.data();
        const quint32 idx = brush->brushIndex();
        if (KisImagePipeBrush *pipe = dynamic_cast<KisImagePipeBrush *>(brush.data())) {
            const QVector<KisGbrBrushSP> subs = pipe->brushes();
            if (idx < quint32(subs.size()) && subs[int(idx)]) {
                effectiveBrush = subs[int(idx)].data();
            }
        }

        const QString key = QStringLiteral("%1|%2|%3|%4|%5x%6")
                                .arg(effectiveBrush->filename(),
                                     effectiveBrush->name())
                                .arg(idx)
                                .arg(tipApp)
                                .arg(effectiveBrush->width())
                                .arg(effectiveBrush->height());

        QMutexLocker lock(&m_mutex);
        auto it = m_entries.find(key);
        if (it != m_entries.end()) {
            *outBaseW = it->width;
            *outBaseH = it->height;
            return it->texObj;
        }

        QImage img = effectiveBrush->brushTipImage();
        if (img.isNull()) return 0;
        if (img.format() != QImage::Format_ARGB32 && img.format() != QImage::Format_ARGB32_Premultiplied) {
            img = img.convertToFormat(QImage::Format_ARGB32);
        } else if (img.format() == QImage::Format_ARGB32_Premultiplied) {
            img = img.convertToFormat(QImage::Format_ARGB32);
        }

        const int w = img.width();
        const int h = img.height();
        if (w <= 0 || h <= 0) return 0;

        std::vector<float4> texels(size_t(w) * size_t(h));
        for (int y = 0; y < h; ++y) {
            const QRgb *scan = reinterpret_cast<const QRgb *>(img.constScanLine(y));
            for (int x = 0; x < w; ++x) {
                const QRgb px = scan[x];
                const float r = qRed(px) * (1.0f / 255.0f);
                const float g = qGreen(px) * (1.0f / 255.0f);
                const float b = qBlue(px) * (1.0f / 255.0f);
                const float a = qAlpha(px) * (1.0f / 255.0f);
                float4 v;
                if (tipApp == 0) {
                    // ALPHAMASK: Krita uses (1 - qRed) * qAlpha as mask opacity
                    v = make_float4(1.0f, 1.0f, 1.0f, (1.0f - r) * a);
                } else if (tipApp == 1) {
                    // LIGHTNESSMAP: inverted gray lightness + alpha
                    const float invGray = 1.0f - r;
                    v = make_float4(invGray, invGray, invGray, a);
                } else {
                    // IMAGESTAMP: direct RGBA
                    v = make_float4(r, g, b, a);
                }
                texels[size_t(y) * size_t(w) + size_t(x)] = v;
            }
        }

        cudaSetDevice(KisCudaContext::instance()->primaryDevice());
        CachedBrushTipTexture entry;
        entry.width = w;
        entry.height = h;
        const cudaChannelFormatDesc desc = cudaCreateChannelDesc<float4>();
        if (cudaMallocArray(&entry.array, &desc, size_t(w), size_t(h)) != cudaSuccess) {
            return 0;
        }
        if (cudaMemcpy2DToArray(entry.array, 0, 0,
                                texels.data(), size_t(w) * sizeof(float4),
                                size_t(w) * sizeof(float4), size_t(h),
                                cudaMemcpyHostToDevice) != cudaSuccess) {
            cudaFreeArray(entry.array);
            return 0;
        }

        cudaResourceDesc rd{};
        rd.resType = cudaResourceTypeArray;
        rd.res.array.array = entry.array;

        cudaTextureDesc td{};
        // Border mode returns (0,0,0,0) outside [0,1], giving smooth anti-aliased rotated edges automatically!
        td.addressMode[0] = cudaAddressModeBorder;
        td.addressMode[1] = cudaAddressModeBorder;
        td.filterMode = cudaFilterModeLinear;
        td.readMode = cudaReadModeElementType;
        td.normalizedCoords = 1;

        if (cudaCreateTextureObject(&entry.texObj, &rd, &td, nullptr) != cudaSuccess) {
            cudaFreeArray(entry.array);
            return 0;
        }

        m_entries.insert(key, entry);
        *outBaseW = w;
        *outBaseH = h;
        return entry.texObj;
    }

private:
    QMutex m_mutex;
    QHash<QString, CachedBrushTipTexture> m_entries;
};

// Persistent per-KisImage VRAM state (keeps layer mirrors hot in VRAM across strokes!)
static std::atomic<uint64_t> s_gpuMirrorLruClock{0};

struct GpuImageResidency;

static QMutex &gpuDeviceIndexMutex()
{
    static QMutex s_m;
    return s_m;
}

static QHash<const KisPaintDevice *, QVector<std::weak_ptr<GpuImageResidency>>> &gpuDeviceToImages()
{
    static QHash<const KisPaintDevice *, QVector<std::weak_ptr<GpuImageResidency>>> s_map;
    return s_map;
}

static inline int backdropDeviceFrameId(const KisPaintDevice *dev)
{
    KisPaintDevice *d = const_cast<KisPaintDevice *>(dev);
    return (d && d->framesInterface()) ? d->framesInterface()->currentFrameId() : -1;
}

struct BackdropLayerKey {
    const KisPaintDevice *dev = nullptr;
    int seqNo = 0;
    int frameId = -1;
    int offX = 0;
    int offY = 0;
    const KisPaintDevice *tmDev = nullptr;
    int tmSeqNo = 0;
    int tmFrameId = -1;
    int tmOffX = 0;
    int tmOffY = 0;
    int blendMode = 0;
    float opacity = 1.0f;
    uint8_t channelMask = 0;

    bool operator==(const BackdropLayerKey &o) const
    {
        return dev == o.dev && seqNo == o.seqNo && frameId == o.frameId && offX == o.offX && offY == o.offY &&
               tmDev == o.tmDev && tmSeqNo == o.tmSeqNo && tmFrameId == o.tmFrameId && tmOffX == o.tmOffX && tmOffY == o.tmOffY &&
               blendMode == o.blendMode && opacity == o.opacity && channelMask == o.channelMask;
    }
};

struct GpuImageResidency : public std::enable_shared_from_this<GpuImageResidency> {
    QMutex mutex;
    const KoColorSpace *colorSpace = nullptr;
    std::unique_ptr<KisGpuLayerMirror> projectionMirror;
    QHash<const KisPaintDevice *, std::shared_ptr<KisGpuLayerMirror>> deviceMirrors;
    std::shared_ptr<KisGpuLayerMirror> cachedBackdropMirror;
    QVector<BackdropLayerKey> cachedBackdropKey;
    QByteArray cachedBackdropBg;
    QSet<uint64_t> cachedBakedBackdropTiles;
    std::weak_ptr<KisGpuStrokeSession> activeSession;
    QRegion validGpuProjectionRegion;
    QRegion dirtyGpuToCpuRegion;
    std::future<void> pendingProjFlush;
    QMutex pendingDestroyedMutex; // leaf lock only: never held across any other lock
    QVector<const KisPaintDevice *> pendingDestroyedDevices;
    std::atomic<bool> hasPendingDestroyed{false};

    void drainPendingDestroyedLocked(QVector<std::shared_ptr<KisGpuLayerMirror>> *outDropped = nullptr)
    {
        if (!hasPendingDestroyed.load(std::memory_order_acquire)) return;
        QVector<const KisPaintDevice *> pending;
        {
            QMutexLocker pl(&pendingDestroyedMutex);
            pending.swap(pendingDestroyedDevices);
            hasPendingDestroyed.store(false, std::memory_order_release);
        }
        for (const KisPaintDevice *dev : pending) {
            auto m = deviceMirrors.take(dev);
            if (m && outDropped) {
                outDropped->append(std::move(m));
            }
            for (const BackdropLayerKey &bk : cachedBackdropKey) {
                if (bk.dev == dev || bk.tmDev == dev) {
                    clearBackdropCache();
                    break;
                }
            }
        }
    }

    void clearBackdropCache()
    {
        cachedBackdropKey.clear();
        cachedBackdropBg.clear();
        cachedBakedBackdropTiles.clear();
        if (cachedBackdropMirror) {
            cachedBackdropMirror->releaseAllTiles();
        }
    }

    static bool regionContainsRect(const QRegion &region, const QRect &rect)
    {
        return !rect.isEmpty() && !region.isEmpty() && (QRegion(rect) - region).isEmpty();
    }

    void waitPendingProjFlush()
    {
        std::future<void> f;
        {
            QMutexLocker l(&mutex);
            if (pendingProjFlush.valid()) {
                f = std::move(pendingProjFlush);
            }
        }
        if (f.valid()) {
            f.wait();
        }
    }

    ~GpuImageResidency()
    {
        waitPendingProjFlush();
    }

    std::shared_ptr<KisGpuLayerMirror> mirrorForDevice(KisPaintDeviceSP dev)
    {
        if (!dev) return nullptr;
        drainPendingDestroyedLocked();
        auto it = deviceMirrors.find(dev.data());
        if (it == deviceMirrors.end() || (*it)->format() != kisGpuFormatFromColorSpace(dev->colorSpace())) {
            auto m = std::make_shared<KisGpuLayerMirror>(dev->colorSpace());
            if (!m->isSupported()) return nullptr;
            it = deviceMirrors.insert(dev.data(), m);
            dev->markGpuTracked();
            std::weak_ptr<GpuImageResidency> self = weak_from_this();
            if (!self.expired()) {
                QMutexLocker dl(&gpuDeviceIndexMutex());
                auto &vec = gpuDeviceToImages()[dev.data()];
                bool already = false;
                for (const auto &w : vec) {
                    if (!w.owner_before(self) && !self.owner_before(w)) {
                        already = true;
                        break;
                    }
                }
                if (!already) {
                    vec.append(std::move(self));
                }
            }
        }
        (*it)->touch(s_gpuMirrorLruClock.fetch_add(1, std::memory_order_relaxed) + 1);
        (*it)->syncSequenceNumber(dev);
        return *it;
    }
};

class GpuSessionRegistry
{
public:
    static GpuSessionRegistry *instance()
    {
        static GpuSessionRegistry s_reg;
        return &s_reg;
    }

    GpuSessionRegistry()
    {
        KisGpuMergeCallbacks cb;
        cb.tryFastMerge = &GpuSessionRegistry::hookTryFastMerge;
        cb.flushImageBarrier = &GpuSessionRegistry::hookFlushBarrier;
        cb.invalidateProjectionRect = &GpuSessionRegistry::hookInvalidateProjectionRect;
        cb.notifyImageDestroyed = &GpuSessionRegistry::hookImageDestroyed;
        cb.notifyDeviceDestroyed = &GpuSessionRegistry::hookDeviceDestroyed;
        cb.isGpuStrokeActive = &GpuSessionRegistry::hookIsGpuStrokeActive;
        cb.isGpuTargetDevice = &GpuSessionRegistry::hookIsGpuTargetDevice;
        cb.tryStampDab = &GpuSessionRegistry::hookTryStampDab;
        cb.tryApplyGaussianBlur = &GpuSessionRegistry::hookTryApplyGaussianBlur;
        cb.tryApplyDilateOrErodeU8 = &GpuSessionRegistry::hookTryApplyDilateOrErodeU8;
        cb.tryApplyColorFilter = &GpuSessionRegistry::hookTryApplyColorFilter;
        cb.tryApplyMotionBlur = &GpuSessionRegistry::hookTryApplyMotionBlur;
        cb.tryApplyConvolution2D = &GpuSessionRegistry::hookTryApplyConvolution2D;
        cb.tryApplyPixelize = &GpuSessionRegistry::hookTryApplyPixelize;
        cb.tryApplyGradientMap = &GpuSessionRegistry::hookTryApplyGradientMap;
        cb.tryApplyGradientFill = &GpuSessionRegistry::hookTryApplyGradientFill;
        cb.tryTransformDeviceProjective = &GpuSessionRegistry::hookTryTransformDeviceProjective;
        cb.tryApplyRandomNoise = &GpuSessionRegistry::hookTryApplyRandomNoise;
        cb.tryApplyWave = &GpuSessionRegistry::hookTryApplyWave;
        cb.tryApplyOilPaint = &GpuSessionRegistry::hookTryApplyOilPaint;
        cb.tryComputeHistogram = &GpuSessionRegistry::hookTryComputeHistogram;
        cb.isFloodSourceCached = &GpuSessionRegistry::hookIsFloodSourceCached;
        cb.tryFloodFill = &GpuSessionRegistry::hookTryFloodFill;
        KisGpuMergeHook::registerCallbacks(cb);
    }

    std::atomic<int> activeCount{0};
    std::atomic<bool> forceDisabled{false};
    QMutex mutex;
    QHash<const KisImage *, std::shared_ptr<GpuImageResidency>> images;
    QHash<const KisPaintDevice *, KisGpuStrokeSession *> targetDevices;
    QHash<const KisPaintDevice *, KisGpuStrokeSession *> maskTargetDevices;

    std::shared_ptr<GpuImageResidency> getOrCreateImage(KisImage *image)
    {
        QMutexLocker l(&mutex);
        auto it = images.find(image);
        if (it == images.end()) {
            auto res = std::make_shared<GpuImageResidency>();
            res->colorSpace = image->colorSpace();
            res->projectionMirror = std::make_unique<KisGpuLayerMirror>(image->colorSpace());
            it = images.insert(image, res);
        } else if ((*it)->colorSpace != image->colorSpace()) {
            (*it)->colorSpace = image->colorSpace();
            (*it)->projectionMirror = std::make_unique<KisGpuLayerMirror>(image->colorSpace());
            (*it)->deviceMirrors.clear();
            (*it)->clearBackdropCache();
            (*it)->cachedBackdropMirror.reset();
            (*it)->validGpuProjectionRegion = QRegion();
            (*it)->dirtyGpuToCpuRegion = QRegion();
        }
        return *it;
    }

    static bool tryFastStackMerge(KisImage *image, KisNode *startNode, const QRect &changeRect)
    {
        GpuSessionRegistry *reg = instance();
        if (reg->forceDisabled.load(std::memory_order_relaxed)) return false;
        if (!KisCudaContext::instance()->isAvailable() || !image || !startNode || !image->rootLayer()) return false;
        if (image->isolationRootNode() || image->wrapAroundModePermitted()) return false;
        if (image->animationInterface() && image->animationInterface()->hasAnimation()) return false;
        if (!image->projection() || image->projection()->defaultPixel().opacityU8() != 0) return false;

        const QRect clipped = changeRect & image->bounds();
        if (clipped.isEmpty()) return false;
        bool hasHotResidency = false;
        {
            QMutexLocker l(&reg->mutex);
            hasHotResidency = reg->images.contains(image);
        }
        const int64_t imageArea = int64_t(image->width()) * int64_t(image->height());
        const int64_t minArea = (hasHotResidency && imageArea >= 1048576) ? 65536 : 1048576;
        if (int64_t(clipped.width()) * int64_t(clipped.height()) < minArea) return false;

        const int cudaFmt = toCudaColorFmt(kisGpuFormatFromColorSpace(image->colorSpace()));
        if (cudaFmt < 0) return false;

        KisGroupLayer *root = image->rootLayer().data();
        if (startNode != root && startNode->parent().data() != root) return false;

        std::shared_ptr<GpuImageResidency> imgRes = reg->getOrCreateImage(image);
        imgRes->waitPendingProjFlush();

        struct StackItem {
            KisPaintDeviceSP device;
            std::shared_ptr<KisGpuLayerMirror> mirror;
            KisPaintDeviceSP transMaskDev;
            std::shared_ptr<KisGpuLayerMirror> transMaskMirror;
            KisCuda::GpuBlendMode blendMode = KisCuda::BlendOver;
            float opacity = 1.0f;
            uint8_t channelMask = KisCuda::CHANNEL_MASK_ALL;
            QRect extent;
        };
        QVector<StackItem> stack;

        // One layer as the merge walker composites it; false = not fast-mergeable.
        std::function<bool(KisLayer *)> addLayer = [&](KisLayer *layer) -> bool {
            if (layer->isFakeNode()) return true;
            KisGroupLayer *group = qobject_cast<KisGroupLayer *>(layer);
            if (group && group->passThroughMode()) {
                // stock: a pass-through group's projection is unused; its children
                // composite here (projectionLeaf folds in the group's opacity)
                if (!group->visible()) return true;
                for (KisNodeSP child = group->firstChild(); child; child = child->nextSibling()) {
                    if (KisLayer *cl = qobject_cast<KisLayer *>(child.data())) {
                        if (!addLayer(cl)) return false;
                    }
                }
                return true;
            }
            // projectionLeaf: also honours "hidden from rendering" (transform previews)
            if (!layer->projectionLeaf()->visible()) return true;
            if (layer->projectionLeaf()->dependsOnLowerNodes()) return false;
            if ((layer->layerStyle() && layer->layerStyle()->isEnabled()) || layer->hasClones()) return false;

            bool badMask = false;
            KisTransparencyMaskSP tm = findSingleTransparencyMask(layer, &badMask);
            if (badMask) return false;

            // projection() is only current when the walker isn't needed for it:
            // the dirty node with masks / onion skins, or any layer with a live
            // wash stroke (its projection is the walker-filled safe projection).
            if (KisPaintLayer *pl = qobject_cast<KisPaintLayer *>(layer)) {
                if (pl->hasTemporaryTarget()) return false;
            }
            if (layer == startNode) {
                KisPaintLayer *pl = qobject_cast<KisPaintLayer *>(layer);
                if (!pl || qobject_cast<KisSpriteLayer *>(layer) || tm || (pl->isAnimated() && pl->onionSkinEnabled())) {
                    return false;
                }
            }

            // For every other layer projection() already has its transparency
            // mask applied (KisLayer::projection() returns the masked result),
            // so the mask must not be applied again here.
            KisPaintDeviceSP ldev = layer->projection();
            if (!ldev || *ldev->colorSpace() != *image->colorSpace()) return false;

            const KisCuda::GpuBlendMode bm = KisGpuStrokeSession::mapBlendMode(layer->compositeOpId());
            if (bm == KisCuda::BlendUnsupported) return false;

            StackItem item;
            item.device = ldev;
            item.mirror = imgRes->mirrorForDevice(ldev);
            if (!item.mirror) return false;
            item.blendMode = bm;
            item.opacity = layer->projectionLeaf()->opacity() / 255.0f;
            item.channelMask = channelMaskFromFlags(layer->projectionLeaf()->channelFlags(), cudaFmt, false);
            item.extent = ldev->extent();
            stack.append(std::move(item));
            return true;
        };

        QMutexLocker rl(&imgRes->mutex);

        for (KisNodeSP node = root->firstChild(); node; node = node->nextSibling()) {
            if (KisLayer *layer = qobject_cast<KisLayer *>(node.data())) {
                if (!addLayer(layer)) return false;
            }
        }

        if (stack.size() < 2) return false;

        const bool prof = KisGpuProfiler::enabled();
        QElapsedTimer tMerge;
        if (prof) tMerge.start();

        KisCudaContext *ctx = KisCudaContext::instance();
        cudaSetDevice(ctx->primaryDevice());
        cudaStream_t st = ctx->computeStream();

        const int c0 = KisGpuLayerMirror::pixelToMacroCoord(clipped.left());
        const int c1 = KisGpuLayerMirror::pixelToMacroCoord(clipped.right());
        const int r0 = KisGpuLayerMirror::pixelToMacroCoord(clipped.top());
        const int r1 = KisGpuLayerMirror::pixelToMacroCoord(clipped.bottom());
        const int cols = c1 - c0 + 1;
        const int rows = r1 - r0 + 1;
        const int gridCount = cols * rows;
        const QRect macroUnion(c0 * KisCuda::MACRO_TILE_DIM,
                               r0 * KisCuda::MACRO_TILE_DIM,
                               cols * KisCuda::MACRO_TILE_DIM,
                               rows * KisCuda::MACRO_TILE_DIM);

        // Validate and upload all source layers BEFORE clearing projectionMirror so
        // an upload failure leaves existing projection state untouched.
        for (StackItem &item : stack) {
            if (!item.mirror->ensureGpuValid(item.device, macroUnion, st)) return false;
            if (item.transMaskDev && item.transMaskMirror) {
                if (!item.transMaskMirror->ensureGpuValid(item.transMaskDev, macroUnion, st)) return false;
            }
        }

        imgRes->projectionMirror->ensureAllocated(macroUnion, nullptr, st);
        std::vector<uint8_t *> projGrid(static_cast<size_t>(gridCount), nullptr);
        imgRes->projectionMirror->fillTilePtrGrid(c0, r0, cols, rows, projGrid.data());
        const size_t tileBytes = size_t(KisCuda::MACRO_TILE_PIXELS) * size_t(imgRes->projectionMirror->bytesPerPixel());
        for (int i = 0; i < gridCount; ++i) {
            if (projGrid[size_t(i)]) {
                cudaMemsetAsync(projGrid[size_t(i)], 0, tileBytes, st);
            }
        }

        QVector<KisCuda::GpuBackdropComposeJob> jobs;
        jobs.reserve(gridCount);
        std::vector<uint8_t *> srcGrid(static_cast<size_t>(gridCount), nullptr);
        std::vector<uint8_t *> tmGrid(static_cast<size_t>(gridCount), nullptr);

        for (StackItem &item : stack) {
            item.mirror->fillTilePtrGrid(c0, r0, cols, rows, srcGrid.data());
            if (item.transMaskDev && item.transMaskMirror) {
                item.transMaskMirror->fillTilePtrGrid(c0, r0, cols, rows, tmGrid.data());
            }
            jobs.clear();
            for (int gr = 0; gr < rows; ++gr) {
                for (int gc = 0; gc < cols; ++gc) {
                    const size_t gi = size_t(gr * cols + gc);
                    const QRect tileRect((c0 + gc) * KisCuda::MACRO_TILE_DIM,
                                         (r0 + gr) * KisCuda::MACRO_TILE_DIM,
                                         KisCuda::MACRO_TILE_DIM,
                                         KisCuda::MACRO_TILE_DIM);
                    // empty source leaves dst alone, except these modes
                    if (!item.extent.isEmpty() && !item.extent.intersects(tileRect) &&
                        item.blendMode != KisCuda::BlendCopy &&
                        item.blendMode != KisCuda::BlendDestinationIn &&
                        item.blendMode != KisCuda::BlendDestinationAtop) {
                        continue;
                    }
                    if (projGrid[gi] && srcGrid[gi]) {
                        KisCuda::GpuBackdropComposeJob j{};
                        j.dstTile = projGrid[gi];
                        j.srcTile = srcGrid[gi];
                        j.srcTransMask = item.transMaskMirror ? tmGrid[gi] : nullptr;
                        jobs.append(j);
                    }
                }
            }
            if (!jobs.isEmpty()) {
                const size_t jb = size_t(jobs.size()) * sizeof(KisCuda::GpuBackdropComposeJob);
                void *d_jobs = ctx->acquireDeviceScratch(jb);
                cudaMemcpyAsync(d_jobs, jobs.constData(), jb, cudaMemcpyHostToDevice, st);
                KisCuda::launchComposeLayerIntoBackdrop(
                    reinterpret_cast<const KisCuda::GpuBackdropComposeJob *>(d_jobs),
                    jobs.size(), cudaFmt, item.blendMode, item.opacity, item.channelMask, st);
            }
        }

        imgRes->projectionMirror->markGpuDirty(clipped);
        imgRes->validGpuProjectionRegion += clipped;
        imgRes->dirtyGpuToCpuRegion += clipped;

        // Keep projection resident in VRAM: presentFromGpuProjection displays directly
        // from projectionMirror, and any CPU consumer flushes on demand via flushImageBarrier().

        if (prof) {
            KisGpuProfiler::log("STACK_MERGE_GPU layers=%d rect=%dx%d ms=%.2fms",
                                stack.size(), clipped.width(), clipped.height(),
                                tMerge.nsecsElapsed() * 1e-6);
        }
        rl.unlock();
        reg->enforceVramBudget();
        return true;
    }

    static bool hookTryFastMerge(KisImage *image, KisNode *startNode, const QRect &changeRect, int lod)
    {
        if (lod != 0) return false;
        GpuSessionRegistry *reg = instance();

        std::shared_ptr<KisGpuStrokeSession> session;
        if (reg->activeCount.load(std::memory_order_acquire) > 0) {
            QMutexLocker l(&reg->mutex);
            auto it = reg->images.find(image);
            if (it != reg->images.end()) {
                session = (*it)->activeSession.lock();
            }
        }
        if (session) {
            if (!session->matchesTargetNode(startNode)) return false;
            return session->ensureProjectionComposited(changeRect);
        }
        return tryFastStackMerge(image, startNode, changeRect);
    }

    static bool hookIsGpuStrokeActive()
    {
        return instance()->activeCount.load(std::memory_order_acquire) > 0;
    }

    static void hookFlushBarrier(KisImage *image, bool invalidateGpu)
    {
        GpuSessionRegistry *reg = instance();
        std::shared_ptr<GpuImageResidency> res;
        {
            QMutexLocker l(&reg->mutex);
            auto it = reg->images.find(image);
            if (it != reg->images.end()) {
                res = *it;
            }
        }
        if (!res) return;
        res->waitPendingProjFlush();
        QRegion toFlush;
        KisGpuLayerMirror *projMirror = nullptr;
        {
            QMutexLocker rl(&res->mutex);
            if (!res->dirtyGpuToCpuRegion.isEmpty() && res->projectionMirror) {
                toFlush = res->dirtyGpuToCpuRegion;
                projMirror = res->projectionMirror.get();
                res->dirtyGpuToCpuRegion = QRegion();
            }
            if (invalidateGpu) {
                res->validGpuProjectionRegion = QRegion();
            }
        }
        if (!toFlush.isEmpty() && projMirror) {
            const QRect bounds = image->bounds();
            KisPaintDeviceSP imgProj = image->projection();
            std::vector<std::future<void>> futures;
            futures.reserve(size_t(toFlush.rectCount()));
            for (const QRect &r : toFlush) {
                const QRect clipped = r & bounds;
                if (!clipped.isEmpty()) {
                    std::future<void> f = projMirror->flushToCpuAsync(imgProj, clipped);
                    if (f.valid()) {
                        futures.push_back(std::move(f));
                    }
                }
            }
            for (auto &f : futures) {
                f.wait();
            }
        }
    }

    static void hookInvalidateProjectionRect(KisImage *image, const QRect &rect)
    {
        GpuSessionRegistry *reg = instance();
        std::shared_ptr<GpuImageResidency> res;
        {
            QMutexLocker l(&reg->mutex);
            auto it = reg->images.find(image);
            if (it != reg->images.end()) {
                res = *it;
            }
        }
        if (!res) return;
        const QRect clipped = rect & image->bounds();
        if (clipped.isEmpty()) return;
        res->waitPendingProjFlush();
        QMutexLocker rl(&res->mutex);
        res->validGpuProjectionRegion -= clipped;
        res->dirtyGpuToCpuRegion -= clipped;
    }

    static void hookImageDestroyed(KisImage *image)
    {
        GpuSessionRegistry *reg = instance();
        std::shared_ptr<GpuImageResidency> res;
        {
            QMutexLocker l(&reg->mutex);
            res = reg->images.take(image);
        }
        if (res) {
            res->waitPendingProjFlush();
            QVector<const KisPaintDevice *> devs;
            {
                QMutexLocker rl(&res->mutex);
                devs.reserve(res->deviceMirrors.size());
                for (auto it = res->deviceMirrors.constBegin(); it != res->deviceMirrors.constEnd(); ++it) {
                    devs.append(it.key());
                }
            }
            if (!devs.isEmpty()) {
                QMutexLocker dl(&gpuDeviceIndexMutex());
                auto &idxMap = gpuDeviceToImages();
                for (const KisPaintDevice *dev : devs) {
                    auto it = idxMap.find(dev);
                    if (it != idxMap.end()) {
                        auto &vec = it.value();
                        vec.erase(std::remove_if(vec.begin(), vec.end(),
                                                 [&](const std::weak_ptr<GpuImageResidency> &w) {
                                                     auto sp = w.lock();
                                                     return !sp || sp.get() == res.get();
                                                 }),
                                  vec.end());
                        if (vec.isEmpty()) {
                            idxMap.erase(it);
                        }
                    }
                }
            }
            res.reset();
            KisGpuSlabPool::instance()->trimUnusedSlabs();
        }
    }

    static void hookDeviceDestroyed(const KisPaintDevice *device)
    {
        if (!device) return;
        QVector<std::weak_ptr<GpuImageResidency>> refs;
        {
            QMutexLocker dl(&gpuDeviceIndexMutex());
            refs = gpuDeviceToImages().take(device);
        }
        QVector<std::shared_ptr<KisGpuLayerMirror>> dropped;
        dropped.reserve(refs.size());
        for (const auto &w : refs) {
            if (auto res = w.lock()) {
                // Called from ~KisPaintDevice() on arbitrary threads: never block on res->mutex
                // (avoids self-deadlock / AB-BA deadlock if res->mutex is already held).
                if (res->mutex.tryLock()) {
                    res->drainPendingDestroyedLocked(&dropped);
                    auto m = res->deviceMirrors.take(device);
                    if (m) {
                        dropped.append(std::move(m));
                    }
                    for (const BackdropLayerKey &bk : res->cachedBackdropKey) {
                        if (bk.dev == device || bk.tmDev == device) {
                            res->clearBackdropCache();
                            break;
                        }
                    }
                    res->mutex.unlock();
                } else {
                    QMutexLocker pl(&res->pendingDestroyedMutex);
                    res->pendingDestroyedDevices.append(device);
                    res->hasPendingDestroyed.store(true, std::memory_order_release);
                }
            }
        }
        dropped.clear(); // frees tiles outside res->mutex
        KisGpuImageOps::notifyDeviceDestroyed(device);
    }

    void enforceVramBudget()
    {
        if (activeCount.load(std::memory_order_acquire) > 0) return;
        KisCudaContext *ctx = KisCudaContext::instance();
        if (!ctx->isAvailable() || ctx->devices().isEmpty()) return;

        const size_t primaryTotal = ctx->devices().first().totalVramBytes;
        const size_t softBudget = std::min<size_t>(
            primaryTotal / 2,
            primaryTotal > (8ull << 30) ? (primaryTotal - (8ull << 30)) : (primaryTotal / 2));
        KisGpuSlabPool *pool = KisGpuSlabPool::instance();
        const size_t poolAlloc = pool->allocatedBytes();

        bool underPressure = (poolAlloc > softBudget);
        if (!underPressure && poolAlloc > (2ull << 30)) {
            static std::atomic<uint32_t> s_checkTick{0};
            if ((s_checkTick.fetch_add(1, std::memory_order_relaxed) & 15u) == 0u) {
                cudaSetDevice(ctx->primaryDevice());
                size_t freeMem = 0, totalMem = 0;
                if (cudaMemGetInfo(&freeMem, &totalMem) == cudaSuccess && freeMem < (4ull << 30)) {
                    underPressure = true;
                }
            }
        }
        if (!underPressure) return;

        QVector<std::shared_ptr<GpuImageResidency>> allRes;
        {
            QMutexLocker l(&mutex);
            allRes.reserve(images.size());
            for (auto it = images.constBegin(); it != images.constEnd(); ++it) {
                allRes.append(it.value());
            }
        }

        struct Candidate {
            uint64_t stamp;
            std::shared_ptr<KisGpuLayerMirror> mirror;
        };
        QVector<Candidate> candidates;
        for (const auto &res : allRes) {
            QMutexLocker rl(&res->mutex);
            res->drainPendingDestroyedLocked();
            if (!res->activeSession.expired()) continue;
            if (res->cachedBackdropMirror && res->cachedBackdropMirror->residentTileCount() > 0) {
                res->clearBackdropCache();
            }
            for (auto it = res->deviceMirrors.constBegin(); it != res->deviceMirrors.constEnd(); ++it) {
                if (it.value() && it.value()->residentTileCount() > 0) {
                    candidates.append({it.value()->lastUsedStamp(), it.value()});
                }
            }
        }

        std::sort(candidates.begin(), candidates.end(),
                  [](const Candidate &a, const Candidate &b) { return a.stamp < b.stamp; });

        const size_t targetBytes = (softBudget * 3) / 4;
        for (const Candidate &c : candidates) {
            if (activeCount.load(std::memory_order_acquire) > 0) break;
            if (pool->allocatedBytes() <= targetBytes) break;
            c.mirror->releaseCleanTiles();
        }
        pool->trimUnusedSlabs();
    }

    static bool hookIsGpuTargetDevice(const KisPaintDevice *targetDevice)
    {
        if (!targetDevice) return false;
        GpuSessionRegistry *reg = instance();
        if (reg->activeCount.load(std::memory_order_relaxed) <= 0) return false;
        QMutexLocker l(&reg->mutex);
        return reg->targetDevices.contains(targetDevice);
    }

    static bool hookTryStampDab(KisPaintDevice *targetDevice,
                                const KoColorSpace *srcColorSpace,
                                const uint8_t *hostPixels,
                                int rowStrideBytes,
                                const uint8_t *hostMaskU8,
                                int maskRowStrideBytes,
                                const QRect &dstRect,
                                float opacity,
                                float flow,
                                float averageOpacity,
                                const QString &compositeOpId)
    {
        KisGpuStrokeSession *session = KisGpuStrokeSession::forTargetDevice(targetDevice);
        if (!session) return false;
        return session->stampUploadedDab(srcColorSpace,
                                         hostPixels,
                                         rowStrideBytes,
                                         hostMaskU8,
                                         maskRowStrideBytes,
                                         dstRect,
                                         opacity,
                                         flow,
                                         averageOpacity,
                                         compositeOpId);
    }

    static bool hookTryApplyGaussianBlur(KisPaintDevice *device,
                                         const QRect &rect,
                                         qreal xRadius,
                                         qreal yRadius,
                                         const QBitArray &channelFlags)
    {
        if (!device) return false;
        return KisGpuImageOps::applyGaussianBlur(KisPaintDeviceSP(device), rect, xRadius, yRadius, channelFlags);
    }

    static bool hookTryApplyDilateOrErodeU8(KisPaintDevice *device,
                                            const QRect &rect,
                                            qreal radius,
                                            bool erode)
    {
        if (!device) return false;
        return KisGpuImageOps::applyDilateOrErodeU8(KisPaintDeviceSP(device), rect, radius, erode);
    }

    static bool hookTryApplyColorFilter(KisPaintDevice *device,
                                        const QRect &rect,
                                        const QString &filterId,
                                        const KisFilterConfiguration *config)
    {
        if (!device) return false;
        return KisGpuImageOps::applyColorFilter(
            KisPaintDeviceSP(device),
            rect,
            filterId,
            KisFilterConfigurationSP(const_cast<KisFilterConfiguration *>(config)));
    }

    static bool hookTryApplyMotionBlur(KisPaintDevice *device,
                                       const QRect &rect,
                                       qreal angleDegrees,
                                       qreal lengthPx,
                                       const QBitArray &channelFlags)
    {
        if (!device) return false;
        return KisGpuImageOps::applyMotionBlur(KisPaintDeviceSP(device), rect, angleDegrees, lengthPx, channelFlags);
    }

    static bool hookTryApplyConvolution2D(KisPaintDevice *src,
                                          KisPaintDevice *dst,
                                          const QPoint &srcPos,
                                          const QPoint &dstPos,
                                          const QSize &areaSize,
                                          const KisConvolutionKernel *kernel,
                                          const QBitArray &channelFlags)
    {
        if (!src || !dst || !kernel) return false;
        return KisGpuImageOps::applyConvolution2D(KisPaintDeviceSP(src), KisPaintDeviceSP(dst),
                                                  srcPos, dstPos, areaSize, kernel, channelFlags);
    }

    static bool hookTryApplyPixelize(KisPaintDevice *device,
                                     const QRect &applyRect,
                                     int cellW,
                                     int cellH)
    {
        if (!device) return false;
        return KisGpuImageOps::applyPixelize(KisPaintDeviceSP(device), applyRect, cellW, cellH);
    }

    static bool hookTryApplyGradientMap(KisPaintDevice *device,
                                        const QRect &applyRect,
                                        const float *rgbaLut256x4,
                                        bool nearest)
    {
        if (!device) return false;
        return KisGpuImageOps::applyGradientMap(KisPaintDeviceSP(device), applyRect, rgbaLut256x4, nearest);
    }

    static bool hookTryApplyGradientFill(KisPaintDevice *device,
                                         const QRect &applyRect,
                                         const QPointF &start,
                                         const QPointF &end,
                                         int shape,
                                         int repeat,
                                         bool reverse,
                                         bool copyMode,
                                         float opacity,
                                         const float *rgbaLut1024x4)
    {
        if (!device) return false;
        return KisGpuImageOps::applyGradientFill(KisPaintDeviceSP(device), applyRect, start, end,
                                                 shape, repeat, reverse, copyMode, opacity, rgbaLut1024x4);
    }

    static bool hookTryTransformDeviceProjective(KisPaintDevice *srcDevice,
                                                 KisPaintDevice *dstDevice,
                                                 const QTransform &forwardTransform,
                                                 const QRect &cropBounds,
                                                 bool nearestNeighbor)
    {
        if (!srcDevice || !dstDevice) return false;
        return KisGpuImageOps::transformDeviceProjective(KisPaintDeviceSP(srcDevice), KisPaintDeviceSP(dstDevice),
                                                         forwardTransform, cropBounds, nearestNeighbor);
    }

    static bool hookTryApplyRandomNoise(KisPaintDevice *device,
                                        const QRect &applyRect,
                                        int level,
                                        int opacity,
                                        bool grayscale,
                                        uint64_t seedThreshold,
                                        uint64_t seedRed,
                                        uint64_t seedGreen,
                                        uint64_t seedBlue)
    {
        if (!device) return false;
        return KisGpuImageOps::applyRandomNoise(KisPaintDeviceSP(device), applyRect, level, opacity, grayscale,
                                                seedThreshold, seedRed, seedGreen, seedBlue);
    }

    static bool hookTryApplyWave(KisPaintDevice *device,
                                 const QRect &applyRect,
                                 int hWavelength,
                                 int hShift,
                                 int hAmplitude,
                                 int hShape,
                                 int vWavelength,
                                 int vShift,
                                 int vAmplitude,
                                 int vShape)
    {
        if (!device) return false;
        return KisGpuImageOps::applyWave(KisPaintDeviceSP(device), applyRect,
                                         hWavelength, hShift, hAmplitude, hShape,
                                         vWavelength, vShift, vAmplitude, vShape);
    }

    static bool hookTryApplyOilPaint(KisPaintDevice *device,
                                     const QRect &applyRect,
                                     int brushSize,
                                     int smoothness)
    {
        if (!device) return false;
        return KisGpuImageOps::applyOilPaint(KisPaintDeviceSP(device), applyRect, brushSize, smoothness);
    }

    static bool hookTryComputeHistogram(KisPaintDevice *device,
                                        const QRect &bounds,
                                        int mode,
                                        bool skipTransparent,
                                        float viewFrom,
                                        float viewWidth,
                                        uint32_t *outBins,
                                        uint32_t *outLeft,
                                        uint32_t *outRight,
                                        int32_t *outTotalCount)
    {
        if (!device) return false;
        return KisGpuImageOps::computeHistogram(KisPaintDeviceSP(device), bounds, mode, skipTransparent,
                                                viewFrom, viewWidth, outBins, outLeft, outRight, outTotalCount);
    }

    static bool hookIsFloodSourceCached(KisPaintDevice *srcDevice, const QRect &boundingRect)
    {
        if (!srcDevice || instance()->forceDisabled.load(std::memory_order_relaxed)) return false;
        return KisGpuImageOps::isFloodSourceCached(KisPaintDeviceSP(srcDevice), boundingRect);
    }

    static bool hookTryFloodFill(KisPaintDevice *srcDevice,
                                 KisPaintDevice *outSelection,
                                 KisPaintDevice *dstFillDevice,
                                 const QPoint &startPoint,
                                 const QRect &boundingRect,
                                 int threshold,
                                 int softness,
                                 bool untilColor,
                                 const float refRgba4[4],
                                 const float fillRgba4[4],
                                 float opacity,
                                 bool copyMode,
                                 QRect *outFillExtent,
                                 const QBitArray *channelFlags,
                                 const quint8 *refPixel,
                                 int growPx,
                                 int featherPx)
    {
        if (!srcDevice || instance()->forceDisabled.load(std::memory_order_relaxed)) return false;
        int channelMask = KisCuda::CHANNEL_MASK_ALL;
        if (dstFillDevice && channelFlags && !channelFlags->isEmpty()) {
            const int fmt = toCudaColorFmt(kisGpuFormatFromColorSpace(dstFillDevice->colorSpace()));
            if (fmt < 0) return false;
            channelMask = channelMaskFromFlags(*channelFlags, fmt, false);
        }
        return KisGpuImageOps::floodFill(KisPaintDeviceSP(srcDevice),
                                         outSelection ? KisPaintDeviceSP(outSelection) : KisPaintDeviceSP(),
                                         dstFillDevice ? KisPaintDeviceSP(dstFillDevice) : KisPaintDeviceSP(),
                                         startPoint, boundingRect, threshold, softness, untilColor,
                                         refRgba4, fillRgba4, opacity, copyMode, outFillExtent, channelMask,
                                         refPixel, growPx, featherPx);
    }
};

struct GpuHookAutoRegistrar {
    GpuHookAutoRegistrar() { GpuSessionRegistry::instance(); }
};
static GpuHookAutoRegistrar s_gpuHookAutoRegistrar;

struct LayerStackEntry {
    KisPaintDeviceSP device;
    std::shared_ptr<KisGpuLayerMirror> mirror;
    KisPaintDeviceSP transMaskDev;
    std::shared_ptr<KisGpuLayerMirror> transMaskMirror;
    KisCuda::GpuBlendMode blendMode = KisCuda::BlendOver;
    float opacity = 1.0f;
    uint8_t channelMask = KisCuda::CHANNEL_MASK_ALL;
    QRect extent;
    bool isPop = false;     // closes an isolated group level (see GpuAboveLayerRef::isPop)

    /// Whether a tile outside this entry's extent can be skipped: only when
    /// an empty source leaves the destination untouched.
    bool skippableOutside(const QRect &tile) const
    {
        return !isPop && !extent.isEmpty() && !extent.intersects(tile) &&
               blendMode != KisCuda::BlendCopy &&
               blendMode != KisCuda::BlendDestinationIn &&
               blendMode != KisCuda::BlendDestinationAtop;
    }
};

} // namespace

struct KisGpuStrokeSession::Private {
    QMutex strokeMutex;
    bool active = false;
    KisImageSP image;
    KisPaintLayerSP paintLayer;
    KisPaintDevice *registeredTargetKey = nullptr;
    KisPaintDevice *registeredMaskTargetKey = nullptr;
    std::shared_ptr<GpuImageResidency> imgRes;

    int cudaColorFmt = -1;
    int bpp = 0;
    QRect imageBounds;
    float defaultBgRgba[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    bool creamyAlphaDarken = true;

    bool hasIndirect = false;
    bool hasActiveLayerStyle = false;
    KisCuda::GpuBlendMode indirectBlendMode = KisCuda::BlendAlphaDarken;
    KisCuda::GpuBlendMode strokeBlendMode = KisCuda::BlendOver;
    float strokeOpacity = 1.0f;
    uint8_t strokeChannelMask = KisCuda::CHANNEL_MASK_ALL;

    KisCuda::GpuBlendMode layerBlendMode = KisCuda::BlendOver;
    float layerOpacity = 1.0f;
    uint8_t layerChannelMask = KisCuda::CHANNEL_MASK_ALL;

    std::shared_ptr<KisGpuLayerMirror> activeMirror;
    std::unique_ptr<KisGpuLayerMirror> indirectMirror;
    std::unique_ptr<KisGpuLayerMirror> maskingBrushMirror;
    int maskingBrushOp = KisCuda::MaskingNone;
    std::shared_ptr<KisGpuLayerMirror> backdropMirror;                       // level 0 (shared with GpuImageResidency when cached)
    QVector<BackdropLayerKey> backdropCacheKey;
    QByteArray backdropCacheBg;
    bool usesCachedBackdrop = false;
    std::vector<std::unique_ptr<KisGpuLayerMirror>> groupBackdropMirrors;     // levels 1..N (transparent base)
    KisPaintDeviceSP onionDev;
    std::shared_ptr<KisGpuLayerMirror> onionMirror;

    KisPaintDeviceSP selectionDev;
    std::shared_ptr<KisGpuLayerMirror> selectionMirror;
    KisPaintDeviceSP activeTransMaskDev;
    std::shared_ptr<KisGpuLayerMirror> activeTransMaskMirror;

    QVector<LayerStackEntry> belowLayers;                    // level 0 (image)
    QVector<QVector<LayerStackEntry>> groupBelowLayers;     // levels 1..N, outermost first
    QVector<LayerStackEntry> aboveLayers;                    // innermost first, with isPop entries
    QVector<KisGroupLayerSP> ancestorGroups;
    QSet<uint64_t> bakedBackdropTiles;
    QSet<uint64_t> compositedProjTiles;

    QRect strokeDirtyRect;
    float rollingAvgOpacity = 1.0f;
    uint32_t dabCounter = 1;

    // Live zero-readback GPU Transform Preview state
    bool isTransformPreview = false;
    KisPaintDeviceSP transformSrcDevice;
    quint64 transformSrcTex = 0;
    QRect transformSrcBounds;
    QRect transformActiveRect;
    QRect prevTransformDirtyRect;

    // Reusable device buffers for soft-curve LUT, uploaded dabs, and Color Smudge carry state
    float *d_curveLut = nullptr;
    QString cachedCurveKey;

    void *d_uploadBuf = nullptr;
    size_t uploadBufCap = 0;

    float4 *d_smudgeCarry = nullptr;
    size_t smudgeCarryPixelsCap = 0;
    int smudgeCarryW = 0;
    int smudgeCarryH = 0;
    bool smudgeInitialized = false;

    void persistBakedBackdropTiles()
    {
        if (usesCachedBackdrop && imgRes) {
            QMutexLocker rl(&imgRes->mutex);
            if (imgRes->cachedBackdropKey == backdropCacheKey &&
                imgRes->cachedBackdropBg == backdropCacheBg) {
                imgRes->cachedBakedBackdropTiles = bakedBackdropTiles;
            }
        }
    }

    ~Private()
    {
        if (KisCudaContext::instance()->isAvailable()) {
            KisCudaContext::instance()->synchronizeCompute();
            if (d_curveLut) cudaFree(d_curveLut);
            if (d_uploadBuf) cudaFree(d_uploadBuf);
            if (d_smudgeCarry) cudaFree(d_smudgeCarry);
        }
    }

    void *acquireUploadBuf(size_t bytes)
    {
        if (bytes <= uploadBufCap) return d_uploadBuf;
        if (d_uploadBuf) {
            KisCudaContext::instance()->synchronizeCompute();
            cudaFree(d_uploadBuf);
        }
        d_uploadBuf = nullptr;
        uploadBufCap = 0;
        const size_t cap = std::max<size_t>(bytes, 16ull * 1024 * 1024);
        if (cudaMalloc(&d_uploadBuf, cap) == cudaSuccess) {
            uploadBufCap = cap;
        }
        return d_uploadBuf;
    }

    // Ensure backdropBelow macro-tiles intersecting rect are baked on GPU
    bool prepareBackdropAndStackForRect(const QRect &rect, cudaStream_t st)
    {
        QRect clipped = rect & imageBounds;
        if (clipped.isEmpty()) return true;

        // When a giant brush covers >= 40% of a <= 64M-pixel canvas (e.g. 4000px brush on 5000x5000),
        // pre-warm the full imageBounds on first touch so dragging across the canvas never stalls
        // mid-stroke to upload fresh macro-tile strips from CPU.
        const int64_t imgPixels = int64_t(imageBounds.width()) * int64_t(imageBounds.height());
        const int64_t dabPixels = int64_t(clipped.width()) * int64_t(clipped.height());
        if (imgPixels <= 64LL * 1024LL * 1024LL && dabPixels * 5 >= imgPixels * 2) {
            clipped = imageBounds;
        }

        activeMirror->ensureGpuValid(paintLayer->paintDevice(), clipped, st);
        if (hasIndirect && !isTransformPreview) {
            indirectMirror->ensureAllocated(clipped, nullptr, st);
        }
        if (maskingBrushMirror) {
            maskingBrushMirror->ensureAllocated(clipped, nullptr, st);
        }
        if (selectionDev && selectionMirror) {
            selectionMirror->ensureGpuValid(selectionDev, clipped, st);
        }
        if (activeTransMaskDev && activeTransMaskMirror) {
            activeTransMaskMirror->ensureGpuValid(activeTransMaskDev, clipped, st);
        }
        for (LayerStackEntry &ab : aboveLayers) {
            if (ab.mirror) ab.mirror->ensureGpuValid(ab.device, clipped, st);
            if (ab.transMaskDev && ab.transMaskMirror) {
                ab.transMaskMirror->ensureGpuValid(ab.transMaskDev, clipped, st);
            }
        }
        if (onionDev && onionMirror) {
            onionMirror->ensureGpuValid(onionDev, clipped, st);
        }
        imgRes->projectionMirror->ensureAllocated(clipped, image->projection()->defaultPixel().data(), st);

        bool anyGroupBelow = false;
        for (const auto &lvl : groupBelowLayers) anyGroupBelow = anyGroupBelow || !lvl.isEmpty();
        if (belowLayers.isEmpty() && !anyGroupBelow) {
            return true;
        }

        // Fast single-layer backdrop shortcut when 1 opaque Normal layer without masks sits below
        if (!anyGroupBelow && belowLayers.size() == 1 &&
            belowLayers[0].blendMode == KisCuda::BlendOver &&
            belowLayers[0].opacity >= 0.9999f &&
            belowLayers[0].channelMask == KisCuda::CHANNEL_MASK_ALL &&
            !belowLayers[0].transMaskDev &&
            image->projection()->defaultPixel().opacityU8() == 0) {
            belowLayers[0].mirror->ensureGpuValid(belowLayers[0].device, clipped, st);
            return true;
        }

        // General N-layer GPU backdrop bake for newly touched macro-tiles
        const int c0 = KisGpuLayerMirror::pixelToMacroCoord(clipped.left());
        const int c1 = KisGpuLayerMirror::pixelToMacroCoord(clipped.right());
        const int r0 = KisGpuLayerMirror::pixelToMacroCoord(clipped.top());
        const int r1 = KisGpuLayerMirror::pixelToMacroCoord(clipped.bottom());

        QVector<QPair<int, int>> missing;
        for (int r = r0; r <= r1; ++r) {
            for (int c = c0; c <= c1; ++c) {
                const uint64_t k = packMacroKey(c, r);
                if (!bakedBackdropTiles.contains(k)) {
                    bakedBackdropTiles.insert(k);
                    missing.append({c, r});
                }
            }
        }
        if (missing.isEmpty()) return true;

        for (int level = 0; level <= groupBelowLayers.size(); ++level) {
        QVector<LayerStackEntry> &levelLayers = level == 0 ? belowLayers : groupBelowLayers[level - 1];
        if (levelLayers.isEmpty()) continue;
        KisGpuLayerMirror *dstMirror = level == 0 ? backdropMirror.get() : groupBackdropMirrors[size_t(level - 1)].get();
        dstMirror->ensureAllocated(clipped, level == 0 ? image->projection()->defaultPixel().data() : nullptr, st);
        for (LayerStackEntry &bl : levelLayers) {
            bl.mirror->ensureGpuValid(bl.device, clipped, st);
            if (bl.transMaskDev && bl.transMaskMirror) {
                bl.transMaskMirror->ensureGpuValid(bl.transMaskDev, clipped, st);
            }

            QVector<KisCuda::GpuBackdropComposeJob> jobs;
            jobs.reserve(missing.size());
            for (const auto &cr : missing) {
                KisCuda::GpuBackdropComposeJob j{};
                j.dstTile = dstMirror->tileDevicePtr(cr.first, cr.second);
                j.srcTile = bl.mirror->tileDevicePtr(cr.first, cr.second);
                j.srcTransMask = bl.transMaskMirror ? bl.transMaskMirror->tileDevicePtr(cr.first, cr.second) : nullptr;
                if (j.dstTile && j.srcTile) {
                    jobs.append(j);
                }
            }
            if (!jobs.isEmpty()) {
                const size_t jb = size_t(jobs.size()) * sizeof(KisCuda::GpuBackdropComposeJob);
                void *d_jobs = KisCudaContext::instance()->acquireDeviceScratch(jb);
                cudaMemcpyAsync(d_jobs, jobs.constData(), jb, cudaMemcpyHostToDevice, st);
                KisCuda::launchComposeLayerIntoBackdrop(
                    reinterpret_cast<const KisCuda::GpuBackdropComposeJob *>(d_jobs),
                    jobs.size(), cudaColorFmt, bl.blendMode, bl.opacity, bl.channelMask, st);
            }
        }
        }
        return true;
    }

    const KisGpuLayerMirror *effectiveBackdropMirror() const
    {
        if (belowLayers.isEmpty()) return nullptr;
        bool anyGroupBelow = false;
        for (const auto &lvl : groupBelowLayers) anyGroupBelow = anyGroupBelow || !lvl.isEmpty();
        if (!anyGroupBelow && belowLayers.size() == 1 &&
            belowLayers[0].blendMode == KisCuda::BlendOver &&
            belowLayers[0].opacity >= 0.9999f &&
            belowLayers[0].channelMask == KisCuda::CHANNEL_MASK_ALL &&
            !belowLayers[0].transMaskDev &&
            image->projection()->defaultPixel().opacityU8() == 0) {
            return belowLayers[0].mirror.get();
        }
        return backdropMirror.get();
    }

    bool dispatchMacroTileJobs(const QRect &rect, KisCuda::GpuDabParams &dp, cudaStream_t st)
    {
        const QRect clipped = rect & imageBounds;
        if (clipped.isEmpty()) return true;

        const bool prof = KisGpuProfiler::enabled();
        QElapsedTimer tTotal, tStage;
        if (prof) {
            tTotal.start();
            tStage.start();
        }

        prepareBackdropAndStackForRect(clipped, st);
        const double prepMs = prof ? tStage.nsecsElapsed() * 1e-6 : 0.0;
        if (prof) tStage.restart();

        const int c0 = KisGpuLayerMirror::pixelToMacroCoord(clipped.left());
        const int c1 = KisGpuLayerMirror::pixelToMacroCoord(clipped.right());
        const int r0 = KisGpuLayerMirror::pixelToMacroCoord(clipped.top());
        const int r1 = KisGpuLayerMirror::pixelToMacroCoord(clipped.bottom());
        const int cols = c1 - c0 + 1;
        const int rows = r1 - r0 + 1;
        const int gridCount = cols * rows;

        const KisGpuLayerMirror *bdMirror = effectiveBackdropMirror();

        // Batch-fetch macro-tile pointers once per mirror (1 read-lock instead of 1,700+)
        std::vector<uint8_t *> activeGrid(size_t(gridCount), nullptr);
        std::vector<uint8_t *> projGrid(size_t(gridCount), nullptr);
        std::vector<uint8_t *> indirectGrid;
        std::vector<uint8_t *> maskingBrushGrid;
        std::vector<uint8_t *> selGrid;
        std::vector<uint8_t *> activeTmGrid;
        std::vector<uint8_t *> belowGrid;

        activeMirror->fillTilePtrGrid(c0, r0, cols, rows, activeGrid.data());
        imgRes->projectionMirror->fillTilePtrGrid(c0, r0, cols, rows, projGrid.data());
        if (hasIndirect) {
            indirectGrid.resize(size_t(gridCount), nullptr);
            indirectMirror->fillTilePtrGrid(c0, r0, cols, rows, indirectGrid.data());
        }
        if (maskingBrushMirror) {
            maskingBrushGrid.resize(size_t(gridCount), nullptr);
            maskingBrushMirror->fillTilePtrGrid(c0, r0, cols, rows, maskingBrushGrid.data());
        }
        if (selectionMirror) {
            selGrid.resize(size_t(gridCount), nullptr);
            selectionMirror->fillTilePtrGrid(c0, r0, cols, rows, selGrid.data());
        }
        if (activeTransMaskMirror) {
            activeTmGrid.resize(size_t(gridCount), nullptr);
            activeTransMaskMirror->fillTilePtrGrid(c0, r0, cols, rows, activeTmGrid.data());
        }
        if (bdMirror) {
            belowGrid.resize(size_t(gridCount), nullptr);
            bdMirror->fillTilePtrGrid(c0, r0, cols, rows, belowGrid.data());
        }

        const int numAboveTotal = std::min<int>(aboveLayers.size(), KisCuda::MAX_ABOVE_LAYERS);
        std::vector<std::vector<uint8_t *>> aboveGrids{static_cast<size_t>(numAboveTotal)};
        std::vector<std::vector<uint8_t *>> aboveTmGrids{static_cast<size_t>(numAboveTotal)};
        for (int ai = 0; ai < numAboveTotal; ++ai) {
            aboveGrids[size_t(ai)].resize(size_t(gridCount), nullptr);
            if (aboveLayers[ai].mirror) {
                aboveLayers[ai].mirror->fillTilePtrGrid(c0, r0, cols, rows, aboveGrids[size_t(ai)].data());
            }
            if (aboveLayers[ai].transMaskMirror) {
                aboveTmGrids[size_t(ai)].resize(size_t(gridCount), nullptr);
                aboveLayers[ai].transMaskMirror->fillTilePtrGrid(c0, r0, cols, rows, aboveTmGrids[size_t(ai)].data());
            }
        }

        const int numLevels = groupBelowLayers.size();
        std::vector<std::vector<uint8_t *>> groupGrids{size_t(numLevels)};
        for (int l = 0; l < numLevels; ++l) {
            if (groupBelowLayers[l].isEmpty()) continue;
            groupGrids[size_t(l)].resize(size_t(gridCount), nullptr);
            groupBackdropMirrors[size_t(l)]->fillTilePtrGrid(c0, r0, cols, rows, groupGrids[size_t(l)].data());
        }
        std::vector<uint8_t *> onionGrid;
        if (onionMirror) {
            onionGrid.resize(size_t(gridCount), nullptr);
            onionMirror->fillTilePtrGrid(c0, r0, cols, rows, onionGrid.data());
        }

        QVector<KisCuda::GpuMacroTileStrokeJob> jobs;
        jobs.reserve(gridCount);

        for (int gr = 0; gr < rows; ++gr) {
            const int r = r0 + gr;
            for (int gc = 0; gc < cols; ++gc) {
                const int c = c0 + gc;
                const size_t gi = size_t(gr * cols + gc);
                uint8_t *actPtr = activeGrid[gi];
                uint8_t *projPtr = projGrid[gi];
                if (!actPtr || !projPtr) continue;

                KisCuda::GpuMacroTileStrokeJob j{};
                j.originX = c * KisCuda::MACRO_TILE_DIM;
                j.originY = r * KisCuda::MACRO_TILE_DIM;
                const QRect macroRect(j.originX, j.originY, KisCuda::MACRO_TILE_DIM, KisCuda::MACRO_TILE_DIM);
                j.activeTile = actPtr;
                j.indirectTile = (hasIndirect && (!isTransformPreview || transformActiveRect.intersects(macroRect)))
                                 ? indirectGrid[gi] : nullptr;
                j.maskingBrushTile = maskingBrushMirror ? maskingBrushGrid[gi] : nullptr;
                j.selectionTile = selectionMirror ? selGrid[gi] : nullptr;
                j.layerTransMask = activeTransMaskMirror ? activeTmGrid[gi] : nullptr;
                j.belowTile = bdMirror ? belowGrid[gi] : nullptr;
                j.projTile = projPtr;
                j.numGroupLevels = numLevels;
                for (int l = 0; l < numLevels; ++l) {
                    j.groupBelow[l] = groupGrids[size_t(l)].empty() ? nullptr : groupGrids[size_t(l)][gi];
                }
                j.onionTile = onionMirror ? onionGrid[gi] : nullptr;

                int nAbove = 0;
                for (int ai = 0; ai < numAboveTotal; ++ai) {
                    const LayerStackEntry &ab = aboveLayers[ai];
                    if (ab.skippableOutside(macroRect)) {
                        continue;
                    }
                    KisCuda::GpuAboveLayerRef &ref = j.above[nAbove++];
                    ref.isPop = ab.isPop ? 1 : 0;
                    ref.tile = aboveGrids[size_t(ai)][gi];
                    ref.transMask = aboveLayers[ai].transMaskMirror ? aboveTmGrids[size_t(ai)][gi] : nullptr;
                    ref.blendMode = ab.blendMode;
                    ref.opacity = ab.opacity;
                    ref.channelMask = ab.channelMask;
                }
                j.numAboveLayers = nAbove;
                jobs.append(j);
                compositedProjTiles.insert(packMacroKey(c, r));
            }
        }

        if (jobs.isEmpty()) return true;

        const double gridMs = prof ? tStage.nsecsElapsed() * 1e-6 : 0.0;
        if (prof) tStage.restart();

        cudaSetDevice(KisCudaContext::instance()->primaryDevice());
        const size_t jb = size_t(jobs.size()) * sizeof(KisCuda::GpuMacroTileStrokeJob);
        void *d_jobs = KisCudaContext::instance()->acquireDeviceScratch(jb);
        cudaMemcpyAsync(d_jobs, jobs.constData(), jb, cudaMemcpyHostToDevice, st);

        KisCuda::launchStampAndCompositeMacroTiles(
            reinterpret_cast<const KisCuda::GpuMacroTileStrokeJob *>(d_jobs),
            jobs.size(), dp, st);

        // If > MAX_ABOVE_LAYERS sit above the active layer, composite remaining above layers in GPU passes
        if (aboveLayers.size() > KisCuda::MAX_ABOVE_LAYERS) {
            QVector<KisCuda::GpuBackdropComposeJob> extraJobs;
            extraJobs.reserve(gridCount);
            for (int ai = KisCuda::MAX_ABOVE_LAYERS; ai < aboveLayers.size(); ++ai) {
                const LayerStackEntry &ab = aboveLayers[ai];
                std::vector<uint8_t *> abGrid(size_t(gridCount), nullptr);
                std::vector<uint8_t *> abTmGrid;
                ab.mirror->fillTilePtrGrid(c0, r0, cols, rows, abGrid.data());
                if (ab.transMaskMirror) {
                    abTmGrid.resize(size_t(gridCount), nullptr);
                    ab.transMaskMirror->fillTilePtrGrid(c0, r0, cols, rows, abTmGrid.data());
                }
                extraJobs.clear();
                for (int gr = 0; gr < rows; ++gr) {
                    for (int gc = 0; gc < cols; ++gc) {
                        const size_t gi = size_t(gr * cols + gc);
                        const QRect macroRect((c0 + gc) * KisCuda::MACRO_TILE_DIM,
                                              (r0 + gr) * KisCuda::MACRO_TILE_DIM,
                                              KisCuda::MACRO_TILE_DIM,
                                              KisCuda::MACRO_TILE_DIM);
                        if (ab.skippableOutside(macroRect)) {
                            continue;
                        }
                        if (projGrid[gi] && abGrid[gi]) {
                            KisCuda::GpuBackdropComposeJob ej{};
                            ej.dstTile = projGrid[gi];
                            ej.srcTile = abGrid[gi];
                            ej.srcTransMask = ab.transMaskMirror ? abTmGrid[gi] : nullptr;
                            extraJobs.append(ej);
                        }
                    }
                }
                if (!extraJobs.isEmpty()) {
                    const size_t ejb = size_t(extraJobs.size()) * sizeof(KisCuda::GpuBackdropComposeJob);
                    void *d_extra = KisCudaContext::instance()->acquireDeviceScratch(ejb);
                    cudaMemcpyAsync(d_extra, extraJobs.constData(), ejb, cudaMemcpyHostToDevice, st);
                    KisCuda::launchComposeLayerIntoBackdrop(
                        reinterpret_cast<const KisCuda::GpuBackdropComposeJob *>(d_extra),
                        extraJobs.size(), cudaColorFmt, ab.blendMode, ab.opacity, ab.channelMask, st);
                }
            }
        }

        if (dp.dabKind != KisCuda::DabNone) {
            if (hasIndirect) {
                indirectMirror->markGpuDirty(clipped);
            } else {
                activeMirror->markGpuDirty(clipped);
            }
            strokeDirtyRect |= clipped;
        }
        imgRes->projectionMirror->markGpuDirty(clipped);
        {
            QMutexLocker rl(&imgRes->mutex);
            imgRes->validGpuProjectionRegion += clipped;
            imgRes->dirtyGpuToCpuRegion += clipped;
        }
        if (prof) {
            const double launchMs = tStage.nsecsElapsed() * 1e-6;
            const double totMs = tTotal.nsecsElapsed() * 1e-6;
            if (dabCounter <= 5 || totMs >= 1.5 || (dabCounter % 20 == 0)) {
                KisGpuProfiler::log("DAB_GPU #%u kind=%d rect=%dx%d tiles=%d prep=%.2fms grid=%.2fms launch=%.2fms total=%.2fms",
                                    dabCounter, dp.dabKind, clipped.width(), clipped.height(), jobs.size(),
                                    prepMs, gridMs, launchMs, totMs);
            }
        }
        return true;
    }

    void fillCommonDabParams(KisCuda::GpuDabParams &dp, const KoColor &paintColor,
                             const QRect &dabBounds, qreal dabOp, qreal dabFlow)
    {
        dp = KisCuda::GpuDabParams{};
        dp.colorFmt = cudaColorFmt;
        dp.minX = dabBounds.left();
        dp.minY = dabBounds.top();
        dp.maxX = dabBounds.left() + dabBounds.width();
        dp.maxY = dabBounds.top() + dabBounds.height();

        KoColor converted = paintColor;
        if (*converted.colorSpace() != *paintLayer->colorSpace()) {
            converted.convertTo(paintLayer->colorSpace());
        }
        decodeColorNormalized(cudaColorFmt, converted.data(), dp.paintColor);
        std::memcpy(dp.defaultBgPixel, defaultBgRgba, sizeof(defaultBgRgba));

        dp.dabOpacity = float(dabOp);
        dp.dabFlow = float(dabFlow);
        rollingAvgOpacity = 0.9f * rollingAvgOpacity + 0.1f * float(dabOp);
        dp.averageOpacity = rollingAvgOpacity;
        dp.creamyAlphaDarken = creamyAlphaDarken ? 1 : 0;

        dp.hasIndirect = hasIndirect ? 1 : 0;
        dp.indirectBlendMode = indirectBlendMode;
        dp.strokeBlendMode = strokeBlendMode;
        dp.strokeOpacity = strokeOpacity;
        dp.strokeChannelMask = strokeChannelMask;
        dp.maskingBrushOp = maskingBrushOp;
        dp.stampToMaskingTile = 0;

        dp.layerBlendMode = layerBlendMode;
        dp.layerOpacity = layerOpacity;
        dp.layerChannelMask = layerChannelMask;
        dp.sharpnessThreshold = -1.0f;
        dp.density = 1.0f;
        dp.randomSeed = dabCounter++;
    }

    bool setupBrushShapeInParams(const KisBrushSP &brush,
                                 const QPointF &cursorPos,
                                 const KisDabShape &shape,
                                 const KisPaintInformation &info,
                                 qreal softnessFactor,
                                 qreal lightnessStrength,
                                 qreal sharpnessThreshold,
                                 bool flipH,
                                 bool flipV,
                                 KisCuda::GpuDabParams &dp,
                                 QRect *outDabRect)
    {
        if (const KisAutoBrush *autoBrush = dynamic_cast<const KisAutoBrush *>(brush.data())) {
            const KisMaskGenerator *mg = autoBrush->maskGenerator();
            if (!mg) return false;

            const int dstW = std::max(1, autoBrush->maskWidth(shape, 0.0, 0.0, info));
            const int dstH = std::max(1, autoBrush->maskHeight(shape, 0.0, 0.0, info));
            const QPointF hotSpot = autoBrush->hotSpot(shape, info);
            const QPointF topLeft = cursorPos - hotSpot;
            const QRect rawRect(int(std::floor(topLeft.x())) - 1,
                                int(std::floor(topLeft.y())) - 1,
                                dstW + 3, dstH + 3);
            *outDabRect = rawRect & imageBounds;

            double angle = shape.rotation() + brush->angle();
            if (flipH) angle = -angle;
            if (flipV) angle = -angle;

            const double effW = std::max(1.0, mg->width() * shape.scaleX() * brush->scale());
            const double effH = std::max(1.0, mg->height() * shape.scaleY() * brush->scale());
            const double safeSoft = 1.0 / std::max(0.01, double(softnessFactor));
            const double fh = mg->horizontalFade();
            const double fv = mg->verticalFade();
            const double xcoef = 2.0 / effW;
            const double ycoef = 2.0 / effH;
            const double xfadecoef = (fh <= 1e-6) ? 1.0 : (2.0 / (fh * effW));
            const double yfadecoef = (fv <= 1e-6) ? 1.0 : (2.0 / (fv * effH));

            dp.dabKind = KisCuda::DabAnalyticMask;
            dp.shapeType = (mg->type() == KisMaskGenerator::CIRCLE) ? 0 : 1;
            dp.spikes = mg->spikes();
            dp.antialiasEdges = mg->antialiasEdges() ? 1 : 0;
            dp.centerX = float(cursorPos.x() - 0.5);
            dp.centerY = float(cursorPos.y() - 0.5);
            dp.cosAngle = float(std::cos(angle));
            dp.sinAngle = float(std::sin(angle));
            if (dp.spikes > 2) {
                const double sec = 2.0 * M_PI / double(dp.spikes);
                dp.spikeCos = float(std::cos(sec));
                dp.spikeSin = float(std::sin(sec));
            }
            dp.xcoef = float(xcoef);
            dp.ycoef = float(ycoef);
            dp.transformedFadeX = float(xfadecoef * safeSoft);
            dp.transformedFadeY = float(yfadecoef * safeSoft);
            dp.softness = float(softnessFactor);
            dp.sharpnessThreshold = float(sharpnessThreshold);
            dp.density = float(autoBrush->density());
            dp.randomness = float(autoBrush->randomness());

            if (mg->id() == GaussId.id()) {
                dp.fadeMode = 1;
                double fade = 1.0 - 0.5 * (fh + fv);
                fade = std::clamp(fade, 1e-6, 1.0 - 1e-6);
                const double center = (2.5 * (6761.0 * fade - 10000.0)) / (1.4142135623730951 * 6761.0 * fade);
                dp.gaussCenter = float(center);
                dp.gaussAlphaFactor = float(1.0 / (2.0 * std::erf(center)));
                dp.gaussDistFactor = float(1.4142135623730951 * 12500.0 / (6761.0 * fade * effW * 0.5));
                dp.gaussYCoef = float(effW / std::max(1e-4, effH));
            } else if (mg->id() == SoftId.id()) {
                dp.fadeMode = 2;
                const QString cKey = QStringLiteral("%1|%2").arg(mg->curveString()).arg(softnessFactor, 0, 'f', 3);
                if (cKey != cachedCurveKey || !d_curveLut) {
                    KisCubicCurve curve(mg->curveString());
                    QVector<qreal> transfer;
                    KisCurveCircleMaskGenerator::transformCurveForSoftness(softnessFactor, curve.curvePoints(), 256, transfer);
                    std::vector<float> lut(256);
                    for (int i = 0; i < 256; ++i) {
                        lut[size_t(i)] = float(std::clamp(transfer.value(i, 0.0), 0.0, 1.0));
                    }
                    cudaSetDevice(KisCudaContext::instance()->primaryDevice());
                    if (!d_curveLut) {
                        cudaMalloc(reinterpret_cast<void **>(&d_curveLut), 256 * sizeof(float));
                    }
                    if (d_curveLut) {
                        cudaMemcpy(d_curveLut, lut.data(), 256 * sizeof(float), cudaMemcpyHostToDevice);
                        cachedCurveKey = cKey;
                    }
                }
                dp.d_softCurveLut = d_curveLut;
            } else {
                dp.fadeMode = 0;
            }
            return true;
        }

        // Predefined image/mask brush (.gbr, .png, .svg, .abr, .gih)
        const enumBrushApplication app = brush->brushApplication();
        if (app == GRADIENTMAP) {
            return false; // Gradient-mapped tips use CPU fallback via stampUploadedDab
        }
        const int tipApp = (app == IMAGESTAMP) ? 2 : (brush->preserveLightness() || app == LIGHTNESSMAP ? 1 : 0);
        int baseW = 0, baseH = 0;
        cudaTextureObject_t tex = BrushTipTextureCache::instance()->getOrUpload(brush, tipApp, &baseW, &baseH);
        if (!tex || baseW <= 0 || baseH <= 0) return false;

        const double sx = std::max(1e-4, double(baseW) * shape.scaleX() * brush->scale());
        const double sy = std::max(1e-4, double(baseH) * shape.scaleY() * brush->scale());
        double angle = -(shape.rotation() + brush->angle());
        const double ca = std::cos(angle);
        const double sa = std::sin(angle);

        const int dstW = std::max(1, brush->maskWidth(shape, 0.0, 0.0, info));
        const int dstH = std::max(1, brush->maskHeight(shape, 0.0, 0.0, info));
        const QPointF hotSpot = brush->hotSpot(shape, info);
        const QPointF topLeft = cursorPos - hotSpot;
        const QRect rawRect(int(std::floor(topLeft.x())) - 2,
                            int(std::floor(topLeft.y())) - 2,
                            dstW + 4, dstH + 4);
        *outDabRect = rawRect & imageBounds;

        const double flipSignX = flipH ? -1.0 : 1.0;
        const double flipSignY = flipV ? -1.0 : 1.0;

        dp.dabKind = KisCuda::DabTextureTip;
        dp.tipTex = tex;
        dp.tipApplication = tipApp;
        dp.tipInvCenterX = float(cursorPos.x());
        dp.tipInvCenterY = float(cursorPos.y());
        dp.tipDuDx = float(flipSignX * ca / sx);
        dp.tipDuDy = float(flipSignY * sa / sx);
        dp.tipDvDx = float(-flipSignX * sa / sy);
        dp.tipDvDy = float(flipSignY * ca / sy);
        dp.softness = float(softnessFactor);
        dp.lightnessStrength = float(lightnessStrength);
        dp.sharpnessThreshold = float(sharpnessThreshold);
        return true;
    }
};

KisGpuStrokeSession::KisGpuStrokeSession()
    : m_d(new Private)
{
}

KisGpuStrokeSession::~KisGpuStrokeSession()
{
    if (m_d->active) {
        if (m_d->isTransformPreview) {
            endTransformPreview(true);
        } else {
            cancelStroke();
        }
    }
    delete m_d;
}

bool KisGpuStrokeSession::hasActiveSessions()
{
    return GpuSessionRegistry::instance()->activeCount.load(std::memory_order_relaxed) > 0;
}

void KisGpuStrokeSession::setForceDisabledForTesting(bool disabled)
{
    GpuSessionRegistry::instance()->forceDisabled.store(disabled, std::memory_order_seq_cst);
}

bool KisGpuStrokeSession::isForceDisabledForTesting()
{
    return GpuSessionRegistry::instance()->forceDisabled.load(std::memory_order_relaxed);
}

KisGpuStrokeSession *KisGpuStrokeSession::forTargetDevice(const KisPaintDevice *targetDevice)
{
    if (!targetDevice || !hasActiveSessions()) return nullptr;
    GpuSessionRegistry *reg = GpuSessionRegistry::instance();
    QMutexLocker l(&reg->mutex);
    return reg->targetDevices.value(targetDevice, nullptr);
}

KisGpuStrokeSession *KisGpuStrokeSession::forMaskTargetDevice(const KisPaintDevice *maskDevice)
{
    if (!maskDevice || !hasActiveSessions()) return nullptr;
    GpuSessionRegistry *reg = GpuSessionRegistry::instance();
    QMutexLocker l(&reg->mutex);
    return reg->maskTargetDevices.value(maskDevice, nullptr);
}

const KisGpuLayerMirror *KisGpuStrokeSession::validProjectionMirror(KisImageSP image, const QRect &rect)
{
    if (!image || rect.isEmpty()) return nullptr;
    GpuSessionRegistry *reg = GpuSessionRegistry::instance();
    std::shared_ptr<GpuImageResidency> res;
    std::shared_ptr<KisGpuStrokeSession> activeSession;
    {
        QMutexLocker l(&reg->mutex);
        auto it = reg->images.find(image.data());
        if (it == reg->images.end()) return nullptr;
        res = *it;
        activeSession = res->activeSession.lock();
    }
    const QRect clipped = rect & image->bounds();
    if (clipped.isEmpty()) return nullptr;

    {
        QMutexLocker rl(&res->mutex);
        if (GpuImageResidency::regionContainsRect(res->validGpuProjectionRegion, clipped)) {
            return res->projectionMirror.get();
        }
    }

    if (activeSession && activeSession->isActive()) {
        if (activeSession->ensureProjectionComposited(clipped)) {
            QMutexLocker rl(&res->mutex);
            if (GpuImageResidency::regionContainsRect(res->validGpuProjectionRegion, clipped)) {
                return res->projectionMirror.get();
            }
        }
    }
    return nullptr;
}

bool KisGpuStrokeSession::withValidProjectionMirror(KisImageSP image,
                                                    const QRect &rect,
                                                    const std::function<bool(const KisGpuLayerMirror &)> &fn)
{
    if (!image || rect.isEmpty() || !fn) return false;
    GpuSessionRegistry *reg = GpuSessionRegistry::instance();
    std::shared_ptr<GpuImageResidency> res;
    std::shared_ptr<KisGpuStrokeSession> activeSession;
    {
        QMutexLocker l(&reg->mutex);
        auto it = reg->images.find(image.data());
        if (it == reg->images.end()) return false;
        res = *it;
        activeSession = res->activeSession.lock();
    }
    const QRect clipped = rect & image->bounds();
    if (clipped.isEmpty()) return false;

    {
        QMutexLocker rl(&res->mutex);
        if (res->projectionMirror && GpuImageResidency::regionContainsRect(res->validGpuProjectionRegion, clipped)) {
            return fn(*res->projectionMirror);
        }
    }

    if (activeSession && activeSession->isActive()) {
        if (activeSession->ensureProjectionComposited(clipped)) {
            QMutexLocker rl(&res->mutex);
            if (res->projectionMirror && GpuImageResidency::regionContainsRect(res->validGpuProjectionRegion, clipped)) {
                return fn(*res->projectionMirror);
            }
        }
    }
    return false;
}

KisCuda::GpuBlendMode KisGpuStrokeSession::mapBlendMode(const QString &id)
{
    if (id.isEmpty() || id == COMPOSITE_OVER) return KisCuda::BlendOver;
    if (id == COMPOSITE_ALPHA_DARKEN) return KisCuda::BlendAlphaDarken;
    if (id == COMPOSITE_ERASE) return KisCuda::BlendErase;
    if (id == COMPOSITE_GREATER) return KisCuda::BlendGreater;
    if (id == COMPOSITE_COPY) return KisCuda::BlendCopy;
    if (id == COMPOSITE_MULT) return KisCuda::BlendMultiply;
    if (id == COMPOSITE_SCREEN) return KisCuda::BlendScreen;
    if (id == COMPOSITE_OVERLAY) return KisCuda::BlendOverlay;
    if (id == COMPOSITE_HARD_LIGHT) return KisCuda::BlendHardLight;
    if (id == COMPOSITE_SOFT_LIGHT_PHOTOSHOP) return KisCuda::BlendSoftLight;
    if (id == COMPOSITE_SOFT_LIGHT_SVG) return KisCuda::BlendSoftLightSvg;
    if (id == COMPOSITE_VIVID_LIGHT) return KisCuda::BlendVividLight;
    if (id == COMPOSITE_LINEAR_LIGHT) return KisCuda::BlendLinearLight;
    if (id == COMPOSITE_PIN_LIGHT) return KisCuda::BlendPinLight;
    if (id == COMPOSITE_HARD_MIX_PHOTOSHOP) return KisCuda::BlendHardMix;
    if (id == COMPOSITE_HARD_MIX_SOFTER_PHOTOSHOP) return KisCuda::BlendHardMixSofter;
    if (id == COMPOSITE_ADD || id == COMPOSITE_LINEAR_DODGE) return KisCuda::BlendAdd;
    if (id == COMPOSITE_DODGE) return KisCuda::BlendColorDodge;
    if (id == COMPOSITE_DODGE_HDR) return KisCuda::BlendColorDodgeHDR;
    if (id == COMPOSITE_BURN) return KisCuda::BlendColorBurn;
    if (id == COMPOSITE_LINEAR_BURN) return KisCuda::BlendLinearBurn;
    if (id == COMPOSITE_DARKEN) return KisCuda::BlendDarken;
    if (id == COMPOSITE_LIGHTEN) return KisCuda::BlendLighten;
    if (id == COMPOSITE_DIFF) return KisCuda::BlendDifference;
    if (id == COMPOSITE_EXCLUSION) return KisCuda::BlendExclusion;
    if (id == COMPOSITE_SUBTRACT) return KisCuda::BlendSubtract;
    if (id == COMPOSITE_DIVIDE) return KisCuda::BlendDivide;
    if (id == COMPOSITE_GRAIN_MERGE) return KisCuda::BlendGrainMerge;
    if (id == COMPOSITE_GRAIN_EXTRACT) return KisCuda::BlendGrainExtract;
    if (id == COMPOSITE_COLOR) return KisCuda::BlendColor;
    if (id == COMPOSITE_HUE) return KisCuda::BlendHue;
    if (id == COMPOSITE_SATURATION) return KisCuda::BlendSaturation;
    if (id == COMPOSITE_LUMINIZE) return KisCuda::BlendLuminosity;
    if (id == COMPOSITE_COLOR_HSL) return KisCuda::BlendColorHSL;
    if (id == COMPOSITE_HUE_HSL) return KisCuda::BlendHueHSL;
    if (id == COMPOSITE_SATURATION_HSL) return KisCuda::BlendSaturationHSL;
    if (id == COMPOSITE_LIGHTNESS) return KisCuda::BlendLightnessHSL;
    if (id == COMPOSITE_COLOR_HSV) return KisCuda::BlendColorHSV;
    if (id == COMPOSITE_HUE_HSV) return KisCuda::BlendHueHSV;
    if (id == COMPOSITE_SATURATION_HSV) return KisCuda::BlendSaturationHSV;
    if (id == COMPOSITE_VALUE) return KisCuda::BlendValueHSV;
    if (id == COMPOSITE_LUM_TO_SATURATION) return KisCuda::BlendLumToSaturation;
    if (id == COMPOSITE_LUM_TO_SATURATION_HSL) return KisCuda::BlendLumToSaturationHSL;
    if (id == COMPOSITE_LUM_TO_SATURATION_HSV) return KisCuda::BlendLumToSaturationHSV;
    if (id == COMPOSITE_TINT) return KisCuda::BlendTint;
    if (id == COMPOSITE_DARKER_COLOR) return KisCuda::BlendDarkerColor;
    if (id == COMPOSITE_LIGHTER_COLOR) return KisCuda::BlendLighterColor;
    if (id == COMPOSITE_TANGENT_NORMALMAP) return KisCuda::BlendTangentNormalmap;
    if (id == COMPOSITE_BEHIND) return KisCuda::BlendBehind;
    if (id == COMPOSITE_DESTINATION_IN) return KisCuda::BlendDestinationIn;
    if (id == COMPOSITE_DESTINATION_ATOP) return KisCuda::BlendDestinationAtop;
    if (id == COMPOSITE_INVERSE_SUBTRACT) return KisCuda::BlendInverseSubtract;
    if (id == COMPOSITE_ALLANON) return KisCuda::BlendAllanon;
    if (id == COMPOSITE_GAMMA_DARK) return KisCuda::BlendGammaDark;
    if (id == COMPOSITE_GAMMA_LIGHT) return KisCuda::BlendGammaLight;
    if (id == COMPOSITE_GLOW) return KisCuda::BlendGlow;
    if (id == COMPOSITE_REFLECT) return KisCuda::BlendReflect;
    if (id == COMPOSITE_HARD_OVERLAY) return KisCuda::BlendHardOverlay;
    if (id == COMPOSITE_LUMINOSITY_SAI) return KisCuda::BlendLuminositySAI;
    return KisCuda::BlendUnsupported;
}

static bool canFlattenAncestorGroup(KisGroupLayer *group, const KoColorSpace *imageCs, bool *outHasUnsupportedMask)
{
    *outHasUnsupportedMask = false;
    if (!group || !group->visible() || group->hasClones() || group->layerStyle()) return false;
    if (group->colorSpace() && *group->colorSpace() != *imageCs) return false;
    findSingleTransparencyMask(group, outHasUnsupportedMask);
    if (*outHasUnsupportedMask) return false;
    // Isolated groups are composited as their own stack level; their mode,
    // opacity, channel flags and transparency mask apply when the level
    // closes (see tryBeginStroke), so nothing else needs rejecting here.
    return true;
}

static bool isGpuSupportedPaintOp(const QString &paintOpId)
{
    return paintOpId == QLatin1String("paintbrush") ||
           paintOpId == QLatin1String("colorsmudge") ||
           paintOpId == QLatin1String("roundmarker") ||
           paintOpId == QLatin1String("tangentnormal") ||
           paintOpId == QLatin1String("experimentbrush");
}

static const char *buildLayerStack(KisImageSP image, KisPaintLayer *paintLayer, bool isolatedSelf, int cudaFmt,
                                   const std::shared_ptr<GpuImageResidency> &imgRes,
                                   QVector<QVector<LayerStackEntry>> &belowByLevel,
                                   QVector<LayerStackEntry> &above,
                                   QVector<KisGroupLayerSP> &ancestorGroups);

bool KisGpuStrokeSession::canAccelerateStroke(KisImageSP image, KisNodeSP targetNode, const QString &paintOpId,
                                              const QString &strokeCompositeOp)
{
    if (isForceDisabledForTesting() || !KisCudaContext::instance()->isAvailable() || !image || !targetNode) {
        return false;
    }
    if (image->wrapAroundModePermitted()) {
        return false;
    }
    if (!isGpuSupportedPaintOp(paintOpId)) {
        return false;
    }
    KisPaintLayer *paintLayer = qobject_cast<KisPaintLayer *>(targetNode.data());
    if (!paintLayer || qobject_cast<KisSpriteLayer *>(targetNode.data()) || !paintLayer->visible() || paintLayer->hasClones()) {
        return false;
    }
    if (*paintLayer->colorSpace() != *image->colorSpace()) {
        return false;
    }
    const int cudaFmt = toCudaColorFmt(kisGpuFormatFromColorSpace(image->colorSpace()));
    if (cudaFmt < 0) {
        return false;
    }
    bool unsupportedMask = false;
    findSingleTransparencyMask(paintLayer, &unsupportedMask);
    if (unsupportedMask) return false;

    KisNode *isoRoot = image->isolationRootNode().data();
    const bool isolatedSelf = (isoRoot == paintLayer);
    if (isoRoot && !isolatedSelf) {
        bool isDesc = false;
        for (KisNode *p = paintLayer->parent().data(); p; p = p->parent().data()) {
            if (p == isoRoot) { isDesc = true; break; }
        }
        if (!isDesc) return false;
    }

    // The same checks tryBeginStroke makes, so Instant Preview is only
    // bypassed for strokes the GPU will actually take.
    if (!strokeCompositeOp.isEmpty() &&
        (mapBlendMode(strokeCompositeOp) == KisCuda::BlendUnsupported || strokeCompositeOp == COMPOSITE_COPY)) {
        return false;
    }
    if (!isolatedSelf && mapBlendMode(paintLayer->compositeOpId()) == KisCuda::BlendUnsupported) return false;
    QVector<QVector<LayerStackEntry>> belowByLevel;
    QVector<LayerStackEntry> above;
    QVector<KisGroupLayerSP> ancestorGroups;
    return buildLayerStack(image, paintLayer, isolatedSelf, cudaFmt, nullptr, belowByLevel, above, ancestorGroups) == nullptr;
}

static int mapMaskingBrushOp(const QString &id)
{
    if (id == COMPOSITE_MULT) return KisCuda::MaskingMult;
    if (id == COMPOSITE_DARKEN) return KisCuda::MaskingDarken;
    if (id == COMPOSITE_OVERLAY) return KisCuda::MaskingOverlay;
    if (id == COMPOSITE_DODGE) return KisCuda::MaskingDodge;
    if (id == COMPOSITE_BURN) return KisCuda::MaskingBurn;
    if (id == COMPOSITE_LINEAR_BURN) return KisCuda::MaskingLinearBurn;
    if (id == COMPOSITE_LINEAR_DODGE) return KisCuda::MaskingLinearDodge;
    if (id == COMPOSITE_HARD_MIX_PHOTOSHOP) return KisCuda::MaskingHardMix;
    if (id == COMPOSITE_HARD_MIX_SOFTER_PHOTOSHOP) return KisCuda::MaskingHardMixSofter;
    if (id == COMPOSITE_SUBTRACT) return KisCuda::MaskingSubtract;
    if (id == QLatin1String("height")) return KisCuda::MaskingHeight;
    if (id == QLatin1String("linear_height")) return KisCuda::MaskingLinearHeight;
    if (id == QLatin1String("height_photoshop")) return KisCuda::MaskingHeightPs;
    if (id == QLatin1String("linear_height_photoshop")) return KisCuda::MaskingLinearHeightPs;
    return KisCuda::MaskingMult;
}

class PatternTextureCache
{
public:
    static PatternTextureCache *instance()
    {
        static PatternTextureCache s_cache;
        return &s_cache;
    }

    cudaTextureObject_t getOrUpload(KisPaintDeviceSP maskDev, const QRect &bounds, int *outW, int *outH)
    {
        if (!maskDev || bounds.isEmpty()) return 0;
        const QString key = QStringLiteral("%1|%2|%3x%4@%5,%6")
                                .arg(reinterpret_cast<quintptr>(maskDev.data()))
                                .arg(maskDev->sequenceNumber())
                                .arg(bounds.width()).arg(bounds.height())
                                .arg(bounds.x()).arg(bounds.y());
        QMutexLocker lock(&m_mutex);
        auto it = m_entries.find(key);
        if (it != m_entries.end()) {
            *outW = it->width;
            *outH = it->height;
            return it->texObj;
        }

        const int w = bounds.width();
        const int h = bounds.height();
        const KoColorSpace *cs = maskDev->colorSpace();
        const int bpp = int(cs->pixelSize());
        std::vector<uint8_t> raw(size_t(w) * size_t(h) * size_t(bpp));
        maskDev->readBytes(raw.data(), bounds.x(), bounds.y(), w, h);

        std::vector<float> texels(size_t(w) * size_t(h));
        if (bpp == 1) {
            for (size_t i = 0; i < texels.size(); ++i) {
                texels[i] = float(raw[i]) * (1.0f / 255.0f);
            }
        } else if (bpp == 2) {
            for (size_t i = 0; i < texels.size(); ++i) {
                texels[i] = (float(raw[i * 2]) * (1.0f / 255.0f)) * (float(raw[i * 2 + 1]) * (1.0f / 255.0f));
            }
        } else {
            for (size_t i = 0; i < texels.size(); ++i) {
                texels[i] = float(cs->opacityU8(&raw[i * size_t(bpp)])) * (1.0f / 255.0f);
            }
        }

        cudaSetDevice(KisCudaContext::instance()->primaryDevice());
        const cudaChannelFormatDesc desc = cudaCreateChannelDesc<float>();
        cudaArray_t arr = nullptr;
        if (cudaMallocArray(&arr, &desc, size_t(w), size_t(h)) != cudaSuccess) {
            return 0;
        }
        if (cudaMemcpy2DToArray(arr, 0, 0, texels.data(), size_t(w) * sizeof(float),
                                size_t(w) * sizeof(float), size_t(h), cudaMemcpyHostToDevice) != cudaSuccess) {
            cudaFreeArray(arr);
            return 0;
        }
        cudaResourceDesc res{};
        res.resType = cudaResourceTypeArray;
        res.res.array.array = arr;
        cudaTextureDesc td{};
        td.addressMode[0] = cudaAddressModeWrap;
        td.addressMode[1] = cudaAddressModeWrap;
        td.filterMode = cudaFilterModePoint;
        td.readMode = cudaReadModeElementType;
        td.normalizedCoords = 1;
        cudaTextureObject_t texObj = 0;
        if (cudaCreateTextureObject(&texObj, &res, &td, nullptr) != cudaSuccess) {
            cudaFreeArray(arr);
            return 0;
        }

        if (m_entries.size() > 32) {
            KisCudaContext::instance()->synchronizeCompute();
            for (auto &e : m_entries) {
                if (e.texObj) cudaDestroyTextureObject(e.texObj);
                if (e.array) cudaFreeArray(e.array);
            }
            m_entries.clear();
        }
        CachedBrushTipTexture entry;
        entry.array = arr;
        entry.texObj = texObj;
        entry.width = w;
        entry.height = h;
        m_entries.insert(key, entry);
        *outW = w;
        *outH = h;
        return texObj;
    }

    ~PatternTextureCache()
    {
        if (KisCudaContext::instance()->isAvailable()) {
            for (auto &e : m_entries) {
                if (e.texObj) cudaDestroyTextureObject(e.texObj);
                if (e.array) cudaFreeArray(e.array);
            }
        }
    }

private:
    QMutex m_mutex;
    QHash<QString, CachedBrushTipTexture> m_entries;
};

// The GPU layer stack for painting on paintLayer: lower layers per level
// (level 0 = image, then one per isolated ancestor group) and the upper
// entries with group-closing pops. Returns a rejection reason, or nullptr.
// imgRes == nullptr is a dry run: same checks, no GPU mirrors allocated.
static const char *buildLayerStack(KisImageSP image, KisPaintLayer *paintLayer, bool isolatedSelf, int cudaFmt,
                                   const std::shared_ptr<GpuImageResidency> &imgRes,
                                   QVector<QVector<LayerStackEntry>> &belowByLevel,
                                   QVector<LayerStackEntry> &above,
                                   QVector<KisGroupLayerSP> &ancestorGroups)
{
    belowByLevel = QVector<QVector<LayerStackEntry>>(1);
    if (!isolatedSelf) {
        KisNode *topContainer = image->isolationRootNode()
            ? image->isolationRootNode().data()
            : image->rootLayer().data();
        // chain[0] = paintLayer, chain.last() = direct child of topContainer
        QVector<KisNode *> chain;
        chain.append(paintLayer);
        KisNode *curParent = paintLayer->parent().data();
        int isolatedLevels = 0;
        while (curParent && curParent != topContainer) {
            KisGroupLayer *g = qobject_cast<KisGroupLayer *>(curParent);
            bool badGroupMask = false;
            if (!canFlattenAncestorGroup(g, image->colorSpace(), &badGroupMask)) {
                return ("unsupported_ancestor_group");
            }
            if (!g->passThroughMode()) ++isolatedLevels;
            ancestorGroups.append(KisGroupLayerSP(g));
            chain.append(g);
            curParent = g->parent().data();
        }
        if (curParent != topContainer) {
            return ("detached_layer");
        }
        if (isolatedLevels > KisCuda::MAX_GROUP_DEPTH) {
            return ("ancestor_groups_too_deep");
        }
        belowByLevel.resize(isolatedLevels + 1);

        // Stack level that a container's children composite into
        auto levelOf = [&](KisNode *container) {
            int level = 0;
            for (int ci = chain.size() - 1; ci >= 1; --ci) {      // outermost ancestor first
                if (!static_cast<KisGroupLayer *>(chain[ci])->passThroughMode()) ++level;
                if (chain[ci] == container) return level;
            }
            return 0;
        };

        auto addDevice = [&](KisPaintDeviceSP dev, const QString &op, float opacity, const QBitArray &flags,
                             QVector<LayerStackEntry> *out) -> const char * {
            if (!dev) return nullptr;
            if (*dev->colorSpace() != *image->colorSpace()) return "other_layer_cs_mismatch";
            const KisCuda::GpuBlendMode bm = KisGpuStrokeSession::mapBlendMode(op);
            if (bm == KisCuda::BlendUnsupported) return "other_layer_unsupported_blend";
            LayerStackEntry e;
            e.device = dev;
            if (imgRes) {
                e.mirror = imgRes->mirrorForDevice(dev);
                if (!e.mirror) return "mirror_alloc_failed";
            }
            e.blendMode = bm;
            e.opacity = opacity;
            e.channelMask = channelMaskFromFlags(flags, cudaFmt, false);
            e.extent = dev->extent();
            out->append(e);
            return nullptr;
        };

        // One layer of a level, as the merge walker composites it.
        std::function<const char *(KisLayer *, bool, QVector<LayerStackEntry> *)> addLayer;
        addLayer = [&](KisLayer *layer, bool isAbove, QVector<LayerStackEntry> *out) -> const char * {
            if (layer->isFakeNode()) return nullptr;
            KisGroupLayer *group = qobject_cast<KisGroupLayer *>(layer);
            if (group && group->passThroughMode()) {
                // stock: a pass-through group's own projection is unused; its
                // children composite here (projectionLeaf folds in its opacity)
                if (!group->visible()) return nullptr;
                for (KisNodeSP child = group->firstChild(); child; child = child->nextSibling()) {
                    if (KisLayer *cl = qobject_cast<KisLayer *>(child.data())) {
                        if (const char *err = addLayer(cl, isAbove, out)) return err;
                    }
                }
                return nullptr;
            }
            if (!layer->projectionLeaf()->visible()) return nullptr;
            if (isAbove && layer->projectionLeaf()->dependsOnLowerNodes()) {
                return "adjustment_layer_above";
            }
            QVector<KisLayerStyleProjectionPlane::FlatPlane> styleBefore, styleAfter;
            if (layer->layerStyle() && layer->layerStyle()->isEnabled()) {
                auto *sp = dynamic_cast<KisLayerStyleProjectionPlane *>(layer->projectionPlane().data());
                if (!sp) return "layer_style_complex";
                if (!sp->flattenSimple(&styleBefore, &styleAfter)) {
                    // Complex sibling layer style (overlay / knockout): render it ONCE and cache
                    // by (layer, projSeq, stylePtr, bounds) so subsequent strokes pay 0.00ms!
                    if (imgRes) {
                        const KisPaintDeviceSP srcProj = layer->projection();
                        struct CachedStyledLayer {
                            int projSeq {-1};
                            const void *stylePtr {nullptr};
                            QRect bounds;
                            KisPaintDeviceSP flatDev;
                        };
                        static QHash<const KisLayer *, CachedStyledLayer> s_styledCache;
                        const int projSeq = srcProj ? srcProj->sequenceNumber() : -1;
                        const void *stylePtr = layer->layerStyle().data();
                        auto it = s_styledCache.find(layer);
                        KisPaintDeviceSP flatDev;
                        if (it != s_styledCache.end() && it->projSeq == projSeq &&
                            it->stylePtr == stylePtr && it->flatDev) {
                            // Fast cache hit: ZERO exactBounds() / changeRect() scans!
                            flatDev = it->flatDev;
                        } else {
                            const QRect styleBounds = sp->changeRect(srcProj ? srcProj->exactBounds() : QRect(),
                                                                     KisNode::N_FILTHY) & image->bounds();
                            if (styleBounds.isEmpty()) return nullptr;
                            flatDev = new KisPaintDevice(image->colorSpace());
                            KisPainter spPainter(flatDev);
                            sp->apply(&spPainter, styleBounds);
                            spPainter.end();
                            if (s_styledCache.size() > 64) s_styledCache.clear();
                            s_styledCache.insert(layer, {projSeq, stylePtr, styleBounds, flatDev});
                        }
                        if (const char *err = addDevice(flatDev, COMPOSITE_OVER, 1.0f,
                                                        layer->projectionLeaf()->channelFlags(), out)) {
                            return err;
                        }
                    }
                    return nullptr;
                }
            }
            for (const auto &pl : styleBefore) {
                if (const char *err = addDevice(pl.device, pl.compositeOpId, float(pl.opacity), pl.channelFlags, out)) return err;
            }
            if (const char *err = addDevice(layer->projection(), layer->compositeOpId(),
                                            layer->projectionLeaf()->opacity() / 255.0f,
                                            layer->projectionLeaf()->channelFlags(), out)) {
                return err;
            }
            for (const auto &pl : styleAfter) {
                if (const char *err = addDevice(pl.device, pl.compositeOpId, float(pl.opacity), pl.channelFlags, out)) return err;
            }
            return nullptr;
        };

        // Pass 1 (outermost -> innermost): lower siblings, into their level
        for (int ci = chain.size() - 1; ci >= 0; --ci) {
            KisNode *childOnPath = chain[ci];
            KisNode *container = childOnPath->parent().data();
            QVector<LayerStackEntry> &level = belowByLevel[levelOf(container)];
            for (KisNodeSP node = container->firstChild(); node; node = node->nextSibling()) {
                if (node.data() == childOnPath) break;
                if (KisLayer *layer = qobject_cast<KisLayer *>(node.data())) {
                    if (const char *err = addLayer(layer, false, &level)) return (err);
                }
            }
        }

        // Pass 2 (innermost -> outermost): upper siblings, then close the level
        for (int ci = 0; ci < chain.size(); ++ci) {
            KisNode *childOnPath = chain[ci];
            KisNode *container = childOnPath->parent().data();
            bool passed = false;
            for (KisNodeSP node = container->firstChild(); node; node = node->nextSibling()) {
                if (node.data() == childOnPath) {
                    passed = true;
                    continue;
                }
                if (!passed) continue;
                if (KisLayer *layer = qobject_cast<KisLayer *>(node.data())) {
                    if (const char *err = addLayer(layer, true, &above)) return (err);
                }
            }
            KisGroupLayer *g = qobject_cast<KisGroupLayer *>(container);
            if (g && container != image->rootLayer().data() && !g->passThroughMode()) {
                LayerStackEntry pop;
                pop.isPop = true;
                pop.blendMode = KisGpuStrokeSession::mapBlendMode(g->compositeOpId());
                if (pop.blendMode == KisCuda::BlendUnsupported) return ("ancestor_group_unsupported_blend");
                pop.opacity = g->projectionLeaf()->opacity() / 255.0f;
                pop.channelMask = channelMaskFromFlags(g->projectionLeaf()->channelFlags(), cudaFmt, false);
                bool badMask = false;
                if (KisTransparencyMaskSP gtm = findSingleTransparencyMask(g, &badMask)) {
                    if (gtm->selection()) {
                        pop.transMaskDev = gtm->selection()->projection();
                        if (imgRes) pop.transMaskMirror = imgRes->mirrorForDevice(pop.transMaskDev);
                    }
                }
                above.append(pop);
            }
        }

        // The kernel walks at most MAX_ABOVE_LAYERS entries per pixel; the
        // rest run as later passes onto the finished image level, so every
        // group level must close within the first MAX_ABOVE_LAYERS.
        for (int ai = KisCuda::MAX_ABOVE_LAYERS; ai < above.size(); ++ai) {
            if (above[ai].isPop) return ("too_many_layers_in_groups");
        }
    }

    return nullptr;
}

std::shared_ptr<KisGpuStrokeSession> KisGpuStrokeSession::tryBeginStroke(KisImageSP image,
                                                                         KisNodeSP targetNode,
                                                                         KisPaintDeviceSP targetDevice,
                                                                         KisSelectionSP activeSelection,
                                                                         bool hasIndirectPainting,
                                                                         const QString &indirectCompositeOp,
                                                                         const QString &strokeCompositeOp,
                                                                         qreal strokeOpacity,
                                                                         const QBitArray &channelLockFlags,
                                                                         const QString &paintOpId,
                                                                         KisPaintDeviceSP maskTargetDevice,
                                                                         const QString &maskingCompositeOp)
{
    auto reject = [&](const char *reason) -> std::shared_ptr<KisGpuStrokeSession> {
        if (KisGpuProfiler::enabled()) {
            KisGpuProfiler::log("STROKE_REJECT reason=%s paintOp=%s strokeOp=%s indOp=%s layerOp=%s layer=%s parent=%s lod=%d img=%dx%d cs=%s",
                                reason,
                                qPrintable(paintOpId),
                                qPrintable(strokeCompositeOp),
                                qPrintable(indirectCompositeOp),
                                targetNode ? qPrintable(targetNode->compositeOpId()) : "null",
                                targetNode ? qPrintable(targetNode->name()) : "null",
                                (targetNode && targetNode->parent()) ? targetNode->parent()->metaObject()->className() : "null",
                                image ? image->currentLevelOfDetail() : -1,
                                image ? image->width() : 0,
                                image ? image->height() : 0,
                                (image && image->colorSpace()) ? qPrintable(image->colorSpace()->id()) : "null");
        }
        return nullptr;
    };

    if (isForceDisabledForTesting() || !KisCudaContext::instance()->isAvailable() || !image || !targetNode || !targetDevice) {
        return reject("cuda_unavailable_or_null");
    }
    if (image->currentLevelOfDetail() != 0) {
        return reject("lod_nonzero_instant_preview");
    }
    if (image->wrapAroundModePermitted()) {
        return reject("wrap_around_mode");
    }

    // Explicit allowlist: only brush engines whose dabs route through GPU kernels
    // (excludes experimentbrush/Shape Fill, deformbrush, duplicate, filter, mypaintbrush, etc.)
    if (!isGpuSupportedPaintOp(paintOpId)) {
        return reject("unsupported_paintop");
    }

    KisPaintLayer *paintLayer = qobject_cast<KisPaintLayer *>(targetNode.data());
    if (!paintLayer) return reject("not_paint_layer");
    if (qobject_cast<KisSpriteLayer *>(targetNode.data())) return reject("sprite_layer");
    if (!paintLayer->visible()) return reject("layer_hidden");
    if (paintLayer->hasClones()) return reject("layer_has_clones");
    const bool activeLayerStyle = (paintLayer->layerStyle() && paintLayer->layerStyle()->isEnabled());
    KisNode *isoRoot = image->isolationRootNode().data();
    const bool isolatedSelf = (isoRoot == paintLayer);
    if (isoRoot && !isolatedSelf) {
        bool isDesc = false;
        for (KisNode *p = paintLayer->parent().data(); p; p = p->parent().data()) {
            if (p == isoRoot) { isDesc = true; break; }
        }
        if (!isDesc) return reject("isolation_other_node");
    }
    if (*paintLayer->colorSpace() != *image->colorSpace()) return reject("layer_cs_mismatch");

    const KisGpuPixelFormat gpuFmt = kisGpuFormatFromColorSpace(image->colorSpace());
    const int cudaFmt = toCudaColorFmt(gpuFmt);
    if (cudaFmt < 0) return reject("unsupported_colorspace");

    const KisCuda::GpuBlendMode indMode = mapBlendMode(indirectCompositeOp);
    const KisCuda::GpuBlendMode strMode = mapBlendMode(strokeCompositeOp);
    const KisCuda::GpuBlendMode layMode = isolatedSelf ? KisCuda::BlendOver : mapBlendMode(paintLayer->compositeOpId());
    // Copy as the brush's own blend mode: stock copies every dab's whole
    // bounding square (clearing its corners) in build-up and the merge's
    // dirty rects in wash; the stroke runs on the CPU to keep that exact.
    if (strokeCompositeOp == COMPOSITE_COPY) return reject("copy_stroke_cpu_exact");
    if ((hasIndirectPainting && indMode == KisCuda::BlendUnsupported) ||
        strMode == KisCuda::BlendUnsupported ||
        layMode == KisCuda::BlendUnsupported) {
        return reject("unsupported_blend_mode");
    }

    bool unsupportedMask = false;
    KisTransparencyMaskSP activeTM = findSingleTransparencyMask(paintLayer, &unsupportedMask);
    if (unsupportedMask) return reject("unsupported_mask_on_active");

    QElapsedTimer tBegin;
    const bool profBegin = KisGpuProfiler::enabled();
    if (profBegin) tBegin.start();
    GpuSessionRegistry *reg = GpuSessionRegistry::instance();
    std::shared_ptr<GpuImageResidency> imgRes = reg->getOrCreateImage(image.data());
    imgRes->waitPendingProjFlush();
    const double waitMs = profBegin ? (tBegin.nsecsElapsed() * 1e-6) : 0.0;

    QVector<QVector<LayerStackEntry>> belowByLevel(1);
    QVector<LayerStackEntry> above;
    QVector<KisGroupLayerSP> ancestorGroups;
    if (const char *err = buildLayerStack(image, paintLayer, isolatedSelf, cudaFmt, imgRes,
                                          belowByLevel, above, ancestorGroups)) {
        return reject(err);
    }
    const double buildMs = profBegin ? (tBegin.nsecsElapsed() * 1e-6 - waitMs) : 0.0;

    auto session = std::make_shared<KisGpuStrokeSession>();
    Private *d = session->m_d;
    d->image = image;
    d->paintLayer = paintLayer;
    d->registeredTargetKey = targetDevice.data();
    d->imgRes = imgRes;
    d->cudaColorFmt = cudaFmt;
    d->bpp = kisGpuBytesPerPixel(gpuFmt);
    d->imageBounds = image->bounds();
    decodeColorNormalized(cudaFmt, image->projection()->defaultPixel().data(), d->defaultBgRgba);
    d->creamyAlphaDarken = useCreamyAlphaDarken();

    d->hasIndirect = hasIndirectPainting;
    d->hasActiveLayerStyle = activeLayerStyle;
    d->indirectBlendMode = indMode;
    d->strokeBlendMode = strMode;
    d->strokeOpacity = float(strokeOpacity);
    d->strokeChannelMask = channelMaskFromFlags(channelLockFlags, cudaFmt, paintLayer->alphaLocked());

    d->layerBlendMode = layMode;
    d->layerOpacity = isolatedSelf ? 1.0f : (paintLayer->projectionLeaf()->opacity() / 255.0f);
    d->layerChannelMask = isolatedSelf ? KisCuda::CHANNEL_MASK_ALL
                                       : channelMaskFromFlags(paintLayer->projectionLeaf()->channelFlags(), cudaFmt, false);

    d->activeMirror = imgRes->mirrorForDevice(paintLayer->paintDevice());
    if (!d->activeMirror) return nullptr;

    if (hasIndirectPainting) {
        d->indirectMirror = std::make_unique<KisGpuLayerMirror>(image->colorSpace());
    }
    if (hasIndirectPainting && maskTargetDevice) {
        d->registeredMaskTargetKey = maskTargetDevice.data();
        d->maskingBrushMirror = std::make_unique<KisGpuLayerMirror>(KoColorSpaceRegistry::instance()->alpha8());
        d->maskingBrushOp = mapMaskingBrushOp(maskingCompositeOp);
    }
    if (!belowByLevel[0].isEmpty()) {
        const bool singleOpaqueBelowShortcut =
            (belowByLevel.size() == 1 &&
             belowByLevel[0].size() == 1 &&
             belowByLevel[0][0].blendMode == KisCuda::BlendOver &&
             belowByLevel[0][0].opacity >= 0.9999f &&
             belowByLevel[0][0].channelMask == KisCuda::CHANNEL_MASK_ALL &&
             !belowByLevel[0][0].transMaskDev &&
             image->projection()->defaultPixel().opacityU8() == 0);

        if (belowByLevel.size() == 1 && !singleOpaqueBelowShortcut) {
            QVector<BackdropLayerKey> key;
            key.reserve(belowByLevel[0].size());
            for (const LayerStackEntry &bl : belowByLevel[0]) {
                BackdropLayerKey k;
                k.dev = bl.device.data();
                k.seqNo = bl.device ? bl.device->sequenceNumber() : 0;
                k.frameId = backdropDeviceFrameId(bl.device.data());
                k.offX = bl.device ? bl.device->x() : 0;
                k.offY = bl.device ? bl.device->y() : 0;
                k.tmDev = bl.transMaskDev.data();
                k.tmSeqNo = bl.transMaskDev ? bl.transMaskDev->sequenceNumber() : 0;
                k.tmFrameId = backdropDeviceFrameId(bl.transMaskDev.data());
                k.tmOffX = bl.transMaskDev ? bl.transMaskDev->x() : 0;
                k.tmOffY = bl.transMaskDev ? bl.transMaskDev->y() : 0;
                k.blendMode = int(bl.blendMode);
                k.opacity = bl.opacity;
                k.channelMask = bl.channelMask;
                key.append(k);
            }
            const QByteArray bgBytes(reinterpret_cast<const char *>(image->projection()->defaultPixel().data()),
                                     int(image->colorSpace()->pixelSize()));
            QMutexLocker rl(&imgRes->mutex);
            imgRes->drainPendingDestroyedLocked();
            if (imgRes->cachedBackdropMirror &&
                imgRes->cachedBackdropMirror->format() == gpuFmt &&
                imgRes->cachedBackdropKey == key &&
                imgRes->cachedBackdropBg == bgBytes) {
                d->backdropMirror = imgRes->cachedBackdropMirror;
                d->bakedBackdropTiles = imgRes->cachedBakedBackdropTiles;
            } else {
                if (!imgRes->cachedBackdropMirror || imgRes->cachedBackdropMirror->format() != gpuFmt) {
                    imgRes->cachedBackdropMirror = std::make_shared<KisGpuLayerMirror>(image->colorSpace());
                } else {
                    imgRes->cachedBackdropMirror->releaseAllTiles();
                }
                imgRes->cachedBackdropKey = key;
                imgRes->cachedBackdropBg = bgBytes;
                imgRes->cachedBakedBackdropTiles.clear();
                d->backdropMirror = imgRes->cachedBackdropMirror;
            }
            d->backdropCacheKey = std::move(key);
            d->backdropCacheBg = bgBytes;
            d->usesCachedBackdrop = true;
        } else {
            d->backdropMirror = std::make_shared<KisGpuLayerMirror>(image->colorSpace());
        }
    }
    for (int l = 1; l < belowByLevel.size(); ++l) {
        d->groupBackdropMirrors.push_back(std::make_unique<KisGpuLayerMirror>(image->colorSpace()));
    }
    if (KisPaintDeviceSP onionDev = isolatedSelf ? KisPaintDeviceSP() : paintLayer->cachedOnionSkinProjection()) {
        if (*onionDev->colorSpace() == *image->colorSpace()) {
            d->onionDev = onionDev;
            d->onionMirror = imgRes->mirrorForDevice(onionDev);
        }
    }
    if (activeSelection) {
        d->selectionDev = activeSelection->projection();
        d->selectionMirror = imgRes->mirrorForDevice(d->selectionDev);
        if (!d->selectionMirror) {
            return reject("selection_mirror_failed");
        }
    }
    if (activeTM && activeTM->selection()) {
        d->activeTransMaskDev = activeTM->selection()->projection();
        d->activeTransMaskMirror = imgRes->mirrorForDevice(d->activeTransMaskDev);
    }

    d->belowLayers = belowByLevel[0];
    d->groupBelowLayers = belowByLevel.mid(1);
    d->aboveLayers = std::move(above);
    d->ancestorGroups = std::move(ancestorGroups);
    d->active = true;

    if (profBegin) {
        const double totalMs = tBegin.nsecsElapsed() * 1e-6;
        KisGpuProfiler::log("STROKE_BEGIN paintOp=%s layer=%s img=%dx%d cs=%s mode=%s below=%d above=%d sel=%d tm=%d wait=%.2fms build=%.2fms total=%.2fms",
                            qPrintable(paintOpId), qPrintable(paintLayer->name()),
                            image->width(), image->height(),
                            qPrintable(image->colorSpace()->id()),
                            hasIndirectPainting ? "wash" : "buildup",
                            d->belowLayers.size(), d->aboveLayers.size(),
                            d->selectionMirror ? 1 : 0, d->activeTransMaskMirror ? 1 : 0,
                            waitMs, buildMs, totalMs);
    }

    {
        QMutexLocker l(&reg->mutex);
        imgRes->activeSession = session;
        reg->targetDevices.insert(d->registeredTargetKey, session.get());
        if (d->registeredMaskTargetKey) {
            reg->maskTargetDevices.insert(d->registeredMaskTargetKey, session.get());
        }
        reg->activeCount.fetch_add(1, std::memory_order_release);
    }
    return session;
}

bool KisGpuStrokeSession::isActive() const
{
    return m_d->active;
}

KisImageSP KisGpuStrokeSession::image() const
{
    return m_d->image;
}

bool KisGpuStrokeSession::matchesTargetNode(const KisNode *node) const
{
    return m_d->active && node != nullptr && m_d->paintLayer.data() == node;
}

bool KisGpuStrokeSession::stampBrushDab(const KisBrushSP &brush,
                                        const KoColor &paintColor,
                                        const QPointF &cursorPos,
                                        const KisDabShape &shape,
                                        const KisPaintInformation &info,
                                        qreal softnessFactor,
                                        qreal lightnessStrength,
                                        qreal dabOpacity,
                                        qreal dabFlow,
                                        qreal sharpnessThreshold,
                                        bool mirrorHoriz,
                                        bool mirrorVert,
                                        const QPointF &axesCenter,
                                        QRect *outDirtyRect,
                                        bool isMaskingBrush,
                                        bool dabFlipH,
                                        bool dabFlipV,
                                        const GpuPatternTextureInput *patternTex)
{
    if (!m_d->active || !brush) return false;
    QMutexLocker lock(&m_d->strokeMutex);

    struct Instance {
        QPointF pos;
        bool flipH;
        bool flipV;
    };
    QVector<Instance> instances;
    instances.append({cursorPos, dabFlipH, dabFlipV});
    if (mirrorHoriz) {
        instances.append({QPointF(2.0 * axesCenter.x() - cursorPos.x(), cursorPos.y()), !dabFlipH, dabFlipV});
    }
    if (mirrorVert) {
        instances.append({QPointF(cursorPos.x(), 2.0 * axesCenter.y() - cursorPos.y()), dabFlipH, !dabFlipV});
    }
    if (mirrorHoriz && mirrorVert) {
        instances.append({QPointF(2.0 * axesCenter.x() - cursorPos.x(), 2.0 * axesCenter.y() - cursorPos.y()), !dabFlipH, !dabFlipV});
    }

    cudaTextureObject_t patTexObj = 0;
    int patW = 0, patH = 0;
    int patOp = KisCuda::MaskingNone;
    if (patternTex && patternTex->maskDev && !patternTex->maskBounds.isEmpty()) {
        patTexObj = PatternTextureCache::instance()->getOrUpload(patternTex->maskDev, patternTex->maskBounds, &patW, &patH);
        if (patTexObj && patW > 0 && patH > 0) {
            patOp = mapMaskingBrushOp(patternTex->modeId);
        }
    }

    cudaStream_t st = KisCudaContext::instance()->computeStream();
    QRect totalDirty;

    for (const Instance &inst : instances) {
        KisCuda::GpuDabParams dp{};
        QRect dabRect;
        m_d->fillCommonDabParams(dp, paintColor, m_d->imageBounds, dabOpacity, dabFlow);
        if (isMaskingBrush) {
            dp.stampToMaskingTile = 1;
        }
        if (patOp != KisCuda::MaskingNone && patTexObj != 0) {
            dp.patternTex = patTexObj;
            dp.patternOp = patOp;
            dp.patternW = patW;
            dp.patternH = patH;
            dp.patternOffX = patternTex->offsetX;
            dp.patternOffY = patternTex->offsetY;
            dp.patternStrength = patternTex->strength;
            dp.patternSoftTexturing = patternTex->softTexturing ? 1 : 0;
        }
        if (!m_d->setupBrushShapeInParams(brush, inst.pos, shape, info, softnessFactor,
                                          lightnessStrength, sharpnessThreshold,
                                          inst.flipH, inst.flipV, dp, &dabRect)) {
            return false;
        }
        if (dabRect.isEmpty()) continue;
        dp.minX = dabRect.left();
        dp.minY = dabRect.top();
        dp.maxX = dabRect.left() + dabRect.width();
        dp.maxY = dabRect.top() + dabRect.height();

        if (!m_d->dispatchMacroTileJobs(dabRect, dp, st)) {
            return false;
        }
        totalDirty |= dabRect;
    }

    if (outDirtyRect) {
        *outDirtyRect = totalDirty;
    }
    return true;
}

bool KisGpuStrokeSession::stampColorSmudgeDab(const KisBrushSP &brush,
                                              const QPointF &lastCenterPos,
                                              const QPointF &newCenterPos,
                                              const KisDabShape &shape,
                                              const KisPaintInformation &info,
                                              const KoColor &paintColor,
                                              qreal opacity,
                                              qreal smudgeRate,
                                              qreal colorRate,
                                              bool isDullingMode,
                                              bool smearAlpha,
                                              bool useOverlayMode,
                                              QRect *outDirtyRect,
                                              bool dabFlipH,
                                              bool dabFlipV,
                                              qreal smudgeRadiusPortion,
                                              bool crispEdge)
{
    if (!m_d->active || !brush) return false;
    QMutexLocker lock(&m_d->strokeMutex);

    KisCuda::GpuDabParams maskDp{};
    QRect dabRect;
    m_d->fillCommonDabParams(maskDp, paintColor, m_d->imageBounds, opacity, 1.0);
    QRect unclippedDabRect;
    {
        const int dstW = std::max(1, brush->maskWidth(shape, 0.0, 0.0, info));
        const int dstH = std::max(1, brush->maskHeight(shape, 0.0, 0.0, info));
        unclippedDabRect = QRect(int(std::round(newCenterPos.x() - dstW * 0.5)),
                                 int(std::round(newCenterPos.y() - dstH * 0.5)),
                                 dstW, dstH);
    }
    if (!m_d->setupBrushShapeInParams(brush, newCenterPos, shape, info, 1.0, 1.0, -1.0,
                                      dabFlipH, dabFlipV, maskDp, &dabRect)) {
        return false;
    }
    dabRect = unclippedDabRect & m_d->imageBounds;
    if (dabRect.isEmpty()) {
        if (outDirtyRect) *outDirtyRect = QRect();
        return true;
    }

    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    cudaStream_t st = ctx->computeStream();

    const QPoint srcDelta = (lastCenterPos - newCenterPos).toPoint();
    const QRect srcRect = (dabRect.translated(srcDelta)) & m_d->imageBounds;
    const float dullRadiusPx = (isDullingMode && smudgeRadiusPortion > 0.0)
        ? float(std::clamp(smudgeRadiusPortion, 0.0, 3.0) * 0.5 * std::min(unclippedDabRect.width(), unclippedDabRect.height()))
        : 0.0f;
    QRect dullSampleRect;
    {
        const QRect prevDab = dabRect.translated(srcDelta);
        const QPoint c = (srcRect.isEmpty() ? dabRect : prevDab).center();
        const int rPad = int(std::ceil(dullRadiusPx));
        dullSampleRect = QRect(c.x() - rPad, c.y() - rPad, rPad * 2 + 1, rPad * 2 + 1) & m_d->imageBounds;
    }
    m_d->prepareBackdropAndStackForRect(dabRect | srcRect | dullSampleRect, st);

    const int cw = dabRect.width();
    const int ch = dabRect.height();
    const size_t pixels = size_t(cw) * size_t(ch);
    if (pixels > m_d->smudgeCarryPixelsCap || !m_d->d_smudgeCarry) {
        if (m_d->d_smudgeCarry) {
            KisCudaContext::instance()->synchronizeCompute();
            cudaFree(m_d->d_smudgeCarry);
        }
        m_d->d_smudgeCarry = nullptr;
        const size_t cap = std::max<size_t>(pixels, 2048ull * 2048ull);
        if (cudaMalloc(reinterpret_cast<void **>(&m_d->d_smudgeCarry), cap * sizeof(float4)) != cudaSuccess) {
            return false;
        }
        cudaMemsetAsync(m_d->d_smudgeCarry, 0, cap * sizeof(float4), st);
        m_d->smudgeCarryPixelsCap = cap;
        m_d->smudgeInitialized = false;
    } else if (cw != m_d->smudgeCarryW || ch != m_d->smudgeCarryH) {
        cudaMemsetAsync(m_d->d_smudgeCarry, 0, pixels * sizeof(float4), st);
        m_d->smudgeInitialized = false;
    }
    m_d->smudgeCarryW = cw;
    m_d->smudgeCarryH = ch;

    const KisGpuLayerMirror *pickupMirror = useOverlayMode ? m_d->imgRes->projectionMirror.get() : m_d->activeMirror.get();
    // the blend reads the canvas under the dab, under the previous dab, and inside the dulling radius
    QRect lookupRect = srcRect.isEmpty() ? dabRect : (dabRect | srcRect);
    if (!dullSampleRect.isEmpty()) lookupRect |= dullSampleRect;
    const int tc0 = KisGpuLayerMirror::pixelToMacroCoord(lookupRect.left());
    const int tc1 = KisGpuLayerMirror::pixelToMacroCoord(lookupRect.right());
    const int tr0 = KisGpuLayerMirror::pixelToMacroCoord(lookupRect.top());
    const int tr1 = KisGpuLayerMirror::pixelToMacroCoord(lookupRect.bottom());
    const int tCols = tc1 - tc0 + 1;
    const int tRows = tr1 - tr0 + 1;

    const size_t tableBytes = ((size_t(tCols) * size_t(tRows) * sizeof(uint8_t *)) + 15u) & ~size_t(15u);
    const size_t dabBytes = ((pixels * size_t(m_d->bpp)) + 15u) & ~size_t(15u);
    const size_t maskBytes = (pixels + 15u) & ~size_t(15u);

    uint8_t *d_scratch = static_cast<uint8_t *>(m_d->acquireUploadBuf(tableBytes + dabBytes + maskBytes));
    if (!d_scratch) return false;

    std::vector<const uint8_t *> hTable(size_t(tCols) * size_t(tRows));
    for (int r = 0; r < tRows; ++r) {
        for (int c = 0; c < tCols; ++c) {
            hTable[size_t(r) * size_t(tCols) + size_t(c)] = pickupMirror->tileDevicePtr(tc0 + c, tr0 + r);
        }
    }
    cudaMemcpyAsync(d_scratch, hTable.data(), size_t(tCols) * size_t(tRows) * sizeof(uint8_t *), cudaMemcpyHostToDevice, st);

    uint8_t *d_dabPixels = d_scratch + tableBytes;
    uint8_t *d_dabMask = d_dabPixels + dabBytes;

    KisCuda::GpuSmudgeParams sp{};
    sp.colorFmt = m_d->cudaColorFmt;
    sp.isDulling = isDullingMode ? 1 : 0;
    sp.smearAlpha = smearAlpha ? 1 : 0;
    sp.crispEdge = crispEdge ? 1 : 0;
    sp.smudgeRate = float(std::clamp(smudgeRate, 0.0, 1.0));
    sp.colorRate = float(std::clamp(colorRate, 0.0, 1.0));
    sp.opacity = float(std::clamp(opacity, 0.0, 1.0));
    std::memcpy(sp.paintColor, maskDp.paintColor, sizeof(sp.paintColor));
    sp.srcOffsetX = srcDelta.x();
    sp.srcOffsetY = srcDelta.y();
    sp.carryWidth = cw;
    sp.carryHeight = ch;
    sp.dstRectX = dabRect.x();
    sp.dstRectY = dabRect.y();
    sp.colorRateMode = m_d->strokeBlendMode;
    {
        const QRect prevDab = dabRect.translated(srcDelta);
        const QPoint c = (srcRect.isEmpty() ? dabRect : prevDab).center();
        sp.dullX = qBound(lookupRect.left(), c.x(), lookupRect.right());
        sp.dullY = qBound(lookupRect.top(), c.y(), lookupRect.bottom());
        sp.dullRadiusPx = dullRadiusPx;
    }

    maskDp.minX = dabRect.left();
    maskDp.minY = dabRect.top();
    maskDp.maxX = dabRect.left() + dabRect.width();
    maskDp.maxY = dabRect.top() + dabRect.height();

    KisCuda::launchColorSmudgeCarryUpdate(
        m_d->d_smudgeCarry,
        reinterpret_cast<const uint8_t *const *>(d_scratch),
        tc0, tr0, tCols, tRows,
        sp, maskDp, d_dabPixels, d_dabMask, st);
    m_d->smudgeInitialized = true;

    KisCuda::GpuDabParams applyDp{};
    // stock: the final painter is COPY at full opacity, through the dab mask
    m_d->fillCommonDabParams(applyDp, paintColor, dabRect, 1.0, 1.0);
    if (!m_d->hasIndirect) applyDp.strokeBlendMode = KisCuda::BlendCopy;
    applyDp.dabKind = KisCuda::DabUploadedBuffer;
    applyDp.d_uploadedDab = d_dabPixels;
    applyDp.d_uploadedMaskU8 = d_dabMask;
    applyDp.uploadedX = dabRect.x();
    applyDp.uploadedY = dabRect.y();
    applyDp.uploadedW = cw;
    applyDp.uploadedH = ch;

    if (!m_d->dispatchMacroTileJobs(dabRect, applyDp, st)) {
        return false;
    }
    if (outDirtyRect) *outDirtyRect = dabRect;
    return true;
}

bool KisGpuStrokeSession::stampUploadedDab(const KoColorSpace *srcColorSpace,
                                           const uint8_t *hostPixels,
                                           int rowStrideBytes,
                                           const uint8_t *hostMaskU8,
                                           int maskRowStrideBytes,
                                           const QRect &dstRect,
                                           qreal dabOpacity,
                                           qreal dabFlow,
                                           qreal averageOpacity,
                                           const QString &compositeOpOverride)
{
    if (!m_d->active || !srcColorSpace || !hostPixels || dstRect.isEmpty()) return false;
    const QRect clipped = dstRect & m_d->imageBounds;
    if (clipped.isEmpty()) return true;

    KisCuda::GpuBlendMode overrideMode = KisCuda::BlendUnsupported;
    if (!compositeOpOverride.isEmpty()) {
        overrideMode = mapBlendMode(compositeOpOverride);
        if (overrideMode == KisCuda::BlendUnsupported) {
            return false;
        }
    }

    QMutexLocker lock(&m_d->strokeMutex);
    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    cudaStream_t st = ctx->computeStream();

    const int w = clipped.width();
    const int h = clipped.height();
    const int offX = clipped.x() - dstRect.x();
    const int offY = clipped.y() - dstRect.y();

    const size_t pixRowBytes = size_t(w) * size_t(m_d->bpp);
    const size_t pixTotal = ((pixRowBytes * size_t(h)) + 15u) & ~size_t(15u);
    const size_t maskTotal = hostMaskU8 ? ((size_t(w) * size_t(h) + 15u) & ~size_t(15u)) : 0u;

    QMutexLocker stagingLock(ctx->stagingUsageMutex());
    uint8_t *staging = ctx->acquireStagingBuffer(pixTotal + maskTotal);
    uint8_t *d_buf = static_cast<uint8_t *>(m_d->acquireUploadBuf(pixTotal + maskTotal));
    if (!staging || !d_buf) return false;

    const KoColorSpace *dstCs = m_d->paintLayer->colorSpace();
    const int srcBpp = int(srcColorSpace->pixelSize());
    const bool solidColorBroadcast = (rowStrideBytes == 0);
    const bool copyWithModulatedAlpha = solidColorBroadcast && hostMaskU8 && (overrideMode == KisCuda::BlendCopy);

    if (solidColorBroadcast) {
        uint8_t solidPx[16] = {0};
        if (*srcColorSpace == *dstCs) {
            std::memcpy(solidPx, hostPixels, size_t(m_d->bpp));
        } else {
            srcColorSpace->convertPixelsTo(hostPixels, solidPx, dstCs, 1,
                                           KoColorConversionTransformation::internalRenderingIntent(),
                                           KoColorConversionTransformation::internalConversionFlags());
        }
        if (copyWithModulatedAlpha && m_d->bpp == 4) {
            uint32_t basePx = 0;
            std::memcpy(&basePx, solidPx, 4);
            const uint32_t rgbMask = basePx & 0x00FFFFFFu;
            const uint32_t baseA = (basePx >> 24) & 0xFFu;
            for (int y = 0; y < h; ++y) {
                uint32_t *dstRow = reinterpret_cast<uint32_t *>(staging + size_t(y) * pixRowBytes);
                const uint8_t *mRow = hostMaskU8 + size_t(offY + y) * size_t(maskRowStrideBytes) + size_t(offX);
                for (int x = 0; x < w; ++x) {
                    const uint32_t a = (baseA * uint32_t(mRow[x]) + 127u) / 255u;
                    dstRow[x] = rgbMask | (a << 24);
                }
            }
        } else if (copyWithModulatedAlpha) {
            for (int y = 0; y < h; ++y) {
                uint8_t *dstRow = staging + size_t(y) * pixRowBytes;
                const uint8_t *mRow = hostMaskU8 + size_t(offY + y) * size_t(maskRowStrideBytes) + size_t(offX);
                for (int x = 0; x < w; ++x) {
                    uint8_t *px = dstRow + size_t(x) * size_t(m_d->bpp);
                    std::memcpy(px, solidPx, size_t(m_d->bpp));
                    dstCs->applyAlphaU8Mask(px, &mRow[x], 1);
                }
            }
        } else {
            for (int y = 0; y < h; ++y) {
                uint8_t *dstRow = staging + size_t(y) * pixRowBytes;
                for (int x = 0; x < w; ++x) {
                    std::memcpy(dstRow + size_t(x) * size_t(m_d->bpp), solidPx, size_t(m_d->bpp));
                }
            }
        }
    } else {
        const uint8_t *srcStart = hostPixels + size_t(offY) * size_t(rowStrideBytes) + size_t(offX) * size_t(srcBpp);

        if (*srcColorSpace == *dstCs) {
            if (rowStrideBytes == int(pixRowBytes)) {
                std::memcpy(staging, srcStart, pixRowBytes * size_t(h));
            } else {
                for (int y = 0; y < h; ++y) {
                    std::memcpy(staging + size_t(y) * pixRowBytes, srcStart + size_t(y) * size_t(rowStrideBytes), pixRowBytes);
                }
            }
        } else {
            for (int y = 0; y < h; ++y) {
                srcColorSpace->convertPixelsTo(srcStart + size_t(y) * size_t(rowStrideBytes),
                                               staging + size_t(y) * pixRowBytes,
                                               dstCs,
                                               quint32(w),
                                               KoColorConversionTransformation::internalRenderingIntent(),
                                               KoColorConversionTransformation::internalConversionFlags());
            }
        }
    }

    const bool passMaskToKernel = hostMaskU8 && !copyWithModulatedAlpha;
    if (passMaskToKernel) {
        uint8_t *maskDst = staging + pixTotal;
        const uint8_t *maskStart = hostMaskU8 + size_t(offY) * size_t(maskRowStrideBytes) + size_t(offX);
        if (maskRowStrideBytes == w) {
            std::memcpy(maskDst, maskStart, size_t(w) * size_t(h));
        } else {
            for (int y = 0; y < h; ++y) {
                std::memcpy(maskDst + size_t(y) * size_t(w), maskStart + size_t(y) * size_t(maskRowStrideBytes), size_t(w));
            }
        }
    }

    cudaMemcpyAsync(d_buf, staging, pixTotal + (passMaskToKernel ? maskTotal : 0u), cudaMemcpyHostToDevice, st);
    // Release the staging buffer before dispatching: dispatchMacroTileJobs ->
    // ensureGpuValid takes stagingUsageMutex (non-recursive) to upload tiles
    // that aren't on the GPU yet, and may reuse/reallocate the buffer. Holding
    // it here self-deadlocked any dab over fresh tiles (Experiment brush fills).
    cudaStreamSynchronize(st);
    stagingLock.unlock();

    KisCuda::GpuDabParams dp{};
    KoColor dummy(dstCs);
    m_d->fillCommonDabParams(dp, dummy, clipped, dabOpacity, dabFlow);
    if (averageOpacity > 0.0) {
        dp.averageOpacity = float(averageOpacity);
    }
    if (!compositeOpOverride.isEmpty()) {
        if (m_d->hasIndirect) {
            dp.indirectBlendMode = overrideMode;
        } else {
            dp.strokeBlendMode = overrideMode;
        }
    }
    dp.dabKind = KisCuda::DabUploadedBuffer;
    dp.d_uploadedDab = d_buf;
    dp.d_uploadedMaskU8 = passMaskToKernel ? (d_buf + pixTotal) : nullptr;
    dp.uploadedX = clipped.x();
    dp.uploadedY = clipped.y();
    dp.uploadedW = w;
    dp.uploadedH = h;
    // COPY replaces the whole rect on the CPU (outside the shape becomes
    // transparent); Shapes Fill relies on it to release area a swing-back
    // uncovers. Skipping alpha-0 pixels kept that area filled.
    dp.uploadedCoversRect = copyWithModulatedAlpha;

    const bool ok = m_d->dispatchMacroTileJobs(clipped, dp, st);
    // Wait for async H2D from shared staging buffer before releasing strokeMutex
    cudaStreamSynchronize(st);
    return ok;
}

bool KisGpuStrokeSession::ensureProjectionComposited(const QRect &rect)
{
    if (!m_d->active) return false;
    const QRect clipped = rect & m_d->imageBounds;
    if (clipped.isEmpty()) return true;

    QMutexLocker lock(&m_d->strokeMutex);
    const int c0 = KisGpuLayerMirror::pixelToMacroCoord(clipped.left());
    const int c1 = KisGpuLayerMirror::pixelToMacroCoord(clipped.right());
    const int r0 = KisGpuLayerMirror::pixelToMacroCoord(clipped.top());
    const int r1 = KisGpuLayerMirror::pixelToMacroCoord(clipped.bottom());

    bool allComposited = true;
    for (int r = r0; r <= r1 && allComposited; ++r) {
        for (int c = c0; c <= c1; ++c) {
            if (!m_d->compositedProjTiles.contains(packMacroKey(c, r))) {
                allComposited = false;
                break;
            }
        }
    }
    if (allComposited) {
        QMutexLocker rl(&m_d->imgRes->mutex);
        m_d->imgRes->validGpuProjectionRegion += clipped;
        m_d->imgRes->dirtyGpuToCpuRegion += clipped;
        return true;
    }

    cudaStream_t st = KisCudaContext::instance()->computeStream();
    KisCuda::GpuDabParams dp{};
    KoColor dummy(m_d->paintLayer->colorSpace());
    m_d->fillCommonDabParams(dp, dummy, clipped, 1.0, 1.0);
    dp.dabKind = KisCuda::DabNone;
    return m_d->dispatchMacroTileJobs(clipped, dp, st);
}

void KisGpuStrokeSession::commitStrokeToCpu(KisTransaction *existingTransaction, KUndo2Command *parentCommand)
{
    if (!m_d->active) return;

    auto unregisterSession = [&]() {
        GpuSessionRegistry *reg = GpuSessionRegistry::instance();
        QMutexLocker l(&reg->mutex);
        reg->targetDevices.remove(m_d->registeredTargetKey);
        if (m_d->registeredMaskTargetKey) {
            reg->maskTargetDevices.remove(m_d->registeredMaskTargetKey);
        }
        if (m_d->imgRes && m_d->imgRes->activeSession.lock().get() == this) {
            m_d->imgRes->activeSession.reset();
        }
        reg->activeCount.fetch_sub(1, std::memory_order_release);
    };

    QMutexLocker lock(&m_d->strokeMutex);
    if (!m_d->active) return;

    auto releaseIndirectOnLayer = [&]() {
        if (m_d->hasIndirect && m_d->paintLayer) {
            m_d->paintLayer->setTemporaryTarget(nullptr);
            m_d->paintLayer->setTemporarySelection(nullptr);
            m_d->paintLayer->setTemporaryCompositeOp(COMPOSITE_OVER);
            m_d->paintLayer->setTemporaryOpacity(OPACITY_OPAQUE_F);
            m_d->paintLayer->setTemporaryChannelFlags(QBitArray());
        }
    };

    const QRect dirty = m_d->strokeDirtyRect & m_d->imageBounds;
    if (dirty.isEmpty()) {
        m_d->active = false;
        unregisterSession();
        m_d->persistBakedBackdropTiles();
        if (m_d->indirectMirror) {
            m_d->indirectMirror->releaseAllTiles();
        }
        releaseIndirectOnLayer();
        return;
    }

    const bool prof = KisGpuProfiler::enabled();
    QElapsedTimer tCommit;
    if (prof) tCommit.start();

    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    cudaStream_t st = ctx->computeStream();

    if (m_d->hasIndirect && m_d->indirectMirror) {
        // Merge Wash indirect tiles onto activeMirror in VRAM (< 0.4 ms), then flush under a KisTransaction
        const int c0 = KisGpuLayerMirror::pixelToMacroCoord(dirty.left());
        const int c1 = KisGpuLayerMirror::pixelToMacroCoord(dirty.right());
        const int r0 = KisGpuLayerMirror::pixelToMacroCoord(dirty.top());
        const int r1 = KisGpuLayerMirror::pixelToMacroCoord(dirty.bottom());

        QVector<KisCuda::GpuCommitIndirectJob> jobs;
        QVector<QPair<int, int>> dirtyCoords;
        const int maxTiles = (c1 - c0 + 1) * (r1 - r0 + 1);
        jobs.reserve(maxTiles);
        dirtyCoords.reserve(maxTiles);
        for (int r = r0; r <= r1; ++r) {
            for (int c = c0; c <= c1; ++c) {
                uint8_t *ind = m_d->indirectMirror->tileDevicePtr(c, r);
                uint8_t *act = m_d->activeMirror->tileDevicePtr(c, r);
                if (ind && act) {
                    KisCuda::GpuCommitIndirectJob j{};
                    j.activeTile = act;
                    j.indirectTile = ind;
                    j.maskingBrushTile = m_d->maskingBrushMirror ? m_d->maskingBrushMirror->tileDevicePtr(c, r) : nullptr;
                    j.selectionTile = m_d->selectionMirror ? m_d->selectionMirror->tileDevicePtr(c, r) : nullptr;
                    jobs.append(j);
                    dirtyCoords.append({c, r});
                }
            }
        }
        if (!jobs.isEmpty()) {
            const size_t jb = size_t(jobs.size()) * sizeof(KisCuda::GpuCommitIndirectJob);
            void *d_jobs = ctx->acquireDeviceScratch(jb);
            cudaMemcpyAsync(d_jobs, jobs.constData(), jb, cudaMemcpyHostToDevice, st);
            KisCuda::launchCommitIndirectToActive(
                reinterpret_cast<const KisCuda::GpuCommitIndirectJob *>(d_jobs),
                jobs.size(), m_d->cudaColorFmt, m_d->strokeBlendMode, m_d->strokeOpacity, m_d->strokeChannelMask,
                m_d->maskingBrushOp, st);
            m_d->activeMirror->markTilesGpuDirty(dirtyCoords);
        }

        std::unique_ptr<KisTransaction> layerTrans;
        if (parentCommand) {
            layerTrans = std::make_unique<KisTransaction>(KUndo2MagicString(), m_d->paintLayer->paintDevice());
        }
        const bool trackPalette = !dirty.isEmpty() &&
            KisLinkedPaletteManager::instance()->shouldTrackNode(m_d->paintLayer.data());
        QVector<quint8> beforePalBytes;
        if (trackPalette) {
            const int ps = int(m_d->paintLayer->paintDevice()->colorSpace()->pixelSize());
            beforePalBytes.resize(size_t(dirty.width()) * size_t(dirty.height()) * size_t(ps));
            m_d->paintLayer->paintDevice()->readBytes(beforePalBytes.data(), dirty);
        }
        m_d->activeMirror->flushToCpu(m_d->paintLayer->paintDevice(), dirty);
        if (trackPalette) {
            KisLinkedPaletteManager::instance()->stampChangedPixels(
                m_d->paintLayer.data(), beforePalBytes, m_d->paintLayer->paintDevice(), dirty);
        }
        // Release indirect target before layerTrans->endAndTake() (which kicks KisTileDataPooler)
        // so dropping temporaryTarget never contends with a freshly-woken pooler write lock.
        m_d->indirectMirror->releaseAllTiles();
        if (m_d->maskingBrushMirror) {
            m_d->maskingBrushMirror->releaseAllTiles();
        }
        releaseIndirectOnLayer();
        if (layerTrans && parentCommand) {
            KisCommandUtils::CompositeCommand *wrapper = new KisCommandUtils::CompositeCommand(parentCommand);
            wrapper->addCommand(layerTrans->endAndTake());
        }
        // Record post-transaction sequenceNumber so the next stroke keeps activeMirror hot in VRAM (zero re-upload!)
        m_d->activeMirror->recordSequenceNumber(m_d->paintLayer->paintDevice());
        if (m_d->activeTransMaskDev ||
            (!KisOnionSkinCompositor::gpuOverlayEnabled() && m_d->paintLayer->isAnimated() && m_d->paintLayer->onionSkinEnabled())) {
            m_d->paintLayer->projectionPlane()->recalculate(dirty, m_d->paintLayer, KisRenderPassFlag::None);
        }
    } else {
        // Build-up mode: existingTransaction is already active on paintLayer->paintDevice()
        Q_UNUSED(existingTransaction);
        m_d->activeMirror->flushToCpu(m_d->paintLayer->paintDevice(), dirty);
        if (m_d->activeTransMaskDev ||
            (!KisOnionSkinCompositor::gpuOverlayEnabled() && m_d->paintLayer->isAnimated() && m_d->paintLayer->onionSkinEnabled())) {
            m_d->paintLayer->projectionPlane()->recalculate(dirty, m_d->paintLayer, KisRenderPassFlag::None);
        }
    }

    // Recompute any ancestor group projections so CPU readers / subsequent strokes on sibling layers stay coherent.
    // KisGroupLayer::projectionPlane()->recalculate() only copies grp->original() -> grp->projection();
    // for isolated groups with multiple children (where original() is the group's own cached projection device),
    // we must composite the group's children into lazyDestinationForSubtreeComposition() first!
    for (KisGroupLayerSP &grp : m_d->ancestorGroups) {
        if (!grp || grp->passThroughMode()) {
            continue;
        }
        if (KisPaintDeviceSP grpDst = grp->lazyDestinationForSubtreeComposition()) {
            grpDst->clear(dirty);
            KisPainter gc(grpDst);
            std::function<void(KisNode *)> applyChildren = [&](KisNode *parentNode) {
                for (KisNodeSP child = parentNode->firstChild(); child; child = child->nextSibling()) {
                    KisLayer *cl = qobject_cast<KisLayer *>(child.data());
                    if (!cl || cl->isFakeNode()) {
                        continue;
                    }
                    KisGroupLayer *childGrp = qobject_cast<KisGroupLayer *>(cl);
                    if (childGrp && childGrp->passThroughMode()) {
                        if (childGrp->visible()) {
                            applyChildren(childGrp);
                        }
                        continue;
                    }
                    if (!cl->projectionLeaf()->visible()) {
                        continue;
                    }
                    if (cl->projectionPlane()) {
                        cl->projectionPlane()->apply(&gc, dirty);
                    }
                }
            };
            applyChildren(grp.data());
            gc.end();
        }
        if (grp->projectionPlane()) {
            grp->projectionPlane()->recalculate(dirty, grp, KisRenderPassFlag::None);
        }
    }

    // Launch asynchronous background flush of image->projection() so pen-up doesn't block on both
    // activeLayer and image->projection() sequentially; waitPendingProjFlush() guarantees full
    // CPU coherency before any barrierLock / .kra save / color picker / next stroke!
    KisPaintDeviceSP imgProj = m_d->image->projection();
    if (m_d->hasActiveLayerStyle) {
        // Active Layer Style: GPU painted the stroke at 180 FPS; now mark the styled dirty rect
        // so Krita's Layer Style projection plane (whose Blur & Dilate run on CUDA) renders the style safely.
        m_d->active = false;
        unregisterSession();
        m_d->persistBakedBackdropTiles();
        {
            QMutexLocker rl(&m_d->imgRes->mutex);
            m_d->imgRes->validGpuProjectionRegion = QRegion();
            m_d->imgRes->dirtyGpuToCpuRegion = QRegion();
        }
        const QRect styleDirty = m_d->paintLayer->projectionPlane()->changeRect(dirty, KisNode::N_FILTHY) & m_d->imageBounds;
        m_d->paintLayer->setDirty(styleDirty);
        return;
    }
    if (imgProj && imgProj.data() != m_d->paintLayer->paintDevice().data()) {
        std::future<void> f = m_d->imgRes->projectionMirror->flushToCpuAsync(imgProj, dirty);
        if (f.valid()) {
            std::future<void> prevFlush;
            {
                QMutexLocker rl(&m_d->imgRes->mutex);
                prevFlush = std::move(m_d->imgRes->pendingProjFlush);
                m_d->imgRes->pendingProjFlush = std::move(f);
            }
            // Any prior async flush finishes/destroys outside imgRes->mutex.
        }
    } else if (imgProj) {
        m_d->imgRes->projectionMirror->recordSequenceNumber(imgProj);
    }

    if (prof) {
        KisGpuProfiler::log("STROKE_END dabs=%u dirty=%dx%d commitAndFlush=%.2fms",
                            m_d->dabCounter, dirty.width(), dirty.height(),
                            tCommit.nsecsElapsed() * 1e-6);
    }

    m_d->active = false;
    unregisterSession();

    // Keep validGpuProjectionRegion intact after pen-up: projectionMirror already holds
    // the exact composited pixels while pendingProjFlush finishes asynchronously, and any
    // subsequent CPU merge/barrier invalidates it via invalidateProjectionRect / flushImageBarrier.
    {
        QMutexLocker rl(&m_d->imgRes->mutex);
        m_d->imgRes->dirtyGpuToCpuRegion -= dirty;
        if (m_d->usesCachedBackdrop &&
            m_d->imgRes->cachedBackdropKey == m_d->backdropCacheKey &&
            m_d->imgRes->cachedBackdropBg == m_d->backdropCacheBg) {
            m_d->imgRes->cachedBakedBackdropTiles = m_d->bakedBackdropTiles;
        }
    }

    GpuSessionRegistry::instance()->enforceVramBudget();
}

void KisGpuStrokeSession::cancelStroke()
{
    if (!m_d->active) return;

    GpuSessionRegistry *reg = GpuSessionRegistry::instance();
    {
        QMutexLocker l(&reg->mutex);
        reg->targetDevices.remove(m_d->registeredTargetKey);
        if (m_d->registeredMaskTargetKey) {
            reg->maskTargetDevices.remove(m_d->registeredMaskTargetKey);
        }
        if (m_d->imgRes && m_d->imgRes->activeSession.lock().get() == this) {
            m_d->imgRes->activeSession.reset();
        }
        reg->activeCount.fetch_sub(1, std::memory_order_release);
    }

    QMutexLocker lock(&m_d->strokeMutex);
    m_d->active = false;
    KisCudaContext::instance()->synchronizeCompute();

    if (!m_d->hasIndirect && m_d->activeMirror) {
        // Build-up mode dirtied activeMirror in VRAM; mark it CpuValid so next stroke re-uploads clean CPU tiles
        m_d->activeMirror->invalidateFromCpu(m_d->strokeDirtyRect);
    }
    if (m_d->indirectMirror) {
        m_d->indirectMirror->releaseAllTiles();
    }
    if (m_d->maskingBrushMirror) {
        m_d->maskingBrushMirror->releaseAllTiles();
    }
    if (m_d->imgRes) {
        m_d->persistBakedBackdropTiles();
        QMutexLocker rl(&m_d->imgRes->mutex);
        m_d->imgRes->validGpuProjectionRegion = QRegion();
        m_d->imgRes->dirtyGpuToCpuRegion = QRegion();
    }
}

bool KisGpuStrokeSession::canAccelerateTransform(KisImageSP image, KisNodeSP targetNode)
{
    if (isForceDisabledForTesting() || !KisCudaContext::instance()->isAvailable() || !image || !targetNode) {
        return false;
    }
    if (image->wrapAroundModePermitted()) return false;
    KisPaintLayer *paintLayer = qobject_cast<KisPaintLayer *>(targetNode.data());
    if (!paintLayer || qobject_cast<KisSpriteLayer *>(targetNode.data()) || !paintLayer->visible() || paintLayer->hasClones()) return false;
    if (paintLayer->layerStyle() && paintLayer->layerStyle()->isEnabled()) return false;
    KisNode *isoRoot = image->isolationRootNode().data();
    const bool isolatedSelf = (isoRoot == paintLayer);
    if (isoRoot && !isolatedSelf) {
        bool isDesc = false;
        for (KisNode *p = paintLayer->parent().data(); p; p = p->parent().data()) {
            if (p == isoRoot) { isDesc = true; break; }
        }
        if (!isDesc) return false;
    }
    if (*paintLayer->colorSpace() != *image->colorSpace()) return false;

    const KisGpuPixelFormat gpuFmt = kisGpuFormatFromColorSpace(image->colorSpace());
    const int cudaFmt = toCudaColorFmt(gpuFmt);
    if (cudaFmt < 0) return false;

    const KisCuda::GpuBlendMode layMode = isolatedSelf ? KisCuda::BlendOver : mapBlendMode(paintLayer->compositeOpId());
    if (layMode == KisCuda::BlendUnsupported) return false;

    bool unsupportedMask = false;
    findSingleTransparencyMask(paintLayer, &unsupportedMask);
    if (unsupportedMask) return false;

    GpuSessionRegistry *reg = GpuSessionRegistry::instance();
    std::shared_ptr<GpuImageResidency> imgRes = reg->getOrCreateImage(image.data());
    QVector<QVector<LayerStackEntry>> belowByLevel(1);
    QVector<LayerStackEntry> above;
    QVector<KisGroupLayerSP> ancestorGroups;
    return buildLayerStack(image, paintLayer, isolatedSelf, cudaFmt, imgRes,
                           belowByLevel, above, ancestorGroups) == nullptr;
}

std::shared_ptr<KisGpuStrokeSession> KisGpuStrokeSession::tryBeginTransformPreview(KisImageSP image,
                                                                                   KisNodeSP targetNode,
                                                                                   KisPaintDeviceSP srcDevice)
{
    if (isForceDisabledForTesting() || !KisCudaContext::instance()->isAvailable() || !image || !targetNode || !srcDevice) {
        return nullptr;
    }
    if (image->currentLevelOfDetail() != 0 || image->wrapAroundModePermitted()) {
        return nullptr;
    }
    KisPaintLayer *paintLayer = qobject_cast<KisPaintLayer *>(targetNode.data());
    if (!paintLayer || qobject_cast<KisSpriteLayer *>(targetNode.data()) || !paintLayer->visible() || paintLayer->hasClones()) return nullptr;
    if (paintLayer->layerStyle() && paintLayer->layerStyle()->isEnabled()) return nullptr;
    const bool isolatedSelf = (image->isolationRootNode().data() == paintLayer);
    if (image->isolationRootNode() && !isolatedSelf) return nullptr;
    if (*paintLayer->colorSpace() != *image->colorSpace()) return nullptr;
    if (*srcDevice->colorSpace() != *image->colorSpace()) return nullptr;

    const KisGpuPixelFormat gpuFmt = kisGpuFormatFromColorSpace(image->colorSpace());
    const int cudaFmt = toCudaColorFmt(gpuFmt);
    if (cudaFmt < 0) return nullptr;

    const KisCuda::GpuBlendMode layMode = isolatedSelf ? KisCuda::BlendOver : mapBlendMode(paintLayer->compositeOpId());
    if (layMode == KisCuda::BlendUnsupported) return nullptr;

    bool unsupportedMask = false;
    KisTransparencyMaskSP activeTM = findSingleTransparencyMask(paintLayer, &unsupportedMask);
    if (unsupportedMask) return nullptr;

    // Upload & cache source pixels once as a premultiplied float4 CUDA texture
    QRect srcBounds;
    quint64 srcTex = 0;
    if (!KisGpuImageOps::acquireTransformSourceTex(srcDevice, cudaFmt, &srcBounds, &srcTex)) {
        return nullptr;
    }

    GpuSessionRegistry *reg = GpuSessionRegistry::instance();
    std::shared_ptr<GpuImageResidency> imgRes = reg->getOrCreateImage(image.data());
    imgRes->waitPendingProjFlush();

    QVector<QVector<LayerStackEntry>> belowByLevel(1);
    QVector<LayerStackEntry> above;
    QVector<KisGroupLayerSP> ancestorGroups;
    if (buildLayerStack(image, paintLayer, isolatedSelf, cudaFmt, imgRes,
                        belowByLevel, above, ancestorGroups) != nullptr) {
        return nullptr;
    }

    auto session = std::make_shared<KisGpuStrokeSession>();
    Private *d = session->m_d;
    d->image = image;
    d->paintLayer = paintLayer;
    d->registeredTargetKey = nullptr;
    d->imgRes = imgRes;
    d->cudaColorFmt = cudaFmt;
    d->bpp = kisGpuBytesPerPixel(gpuFmt);
    d->imageBounds = image->bounds();
    decodeColorNormalized(cudaFmt, image->projection()->defaultPixel().data(), d->defaultBgRgba);
    d->creamyAlphaDarken = useCreamyAlphaDarken();

    d->hasIndirect = true;
    d->isTransformPreview = true;
    d->transformSrcDevice = srcDevice;
    d->transformSrcTex = srcTex;
    d->transformSrcBounds = srcBounds;
    d->prevTransformDirtyRect = srcBounds & d->imageBounds;

    d->indirectBlendMode = KisCuda::BlendOver;
    d->strokeBlendMode = KisCuda::BlendOver;
    d->strokeOpacity = 1.0f;
    d->strokeChannelMask = KisCuda::CHANNEL_MASK_ALL;

    d->layerBlendMode = layMode;
    d->layerOpacity = isolatedSelf ? 1.0f : (paintLayer->projectionLeaf()->opacity() / 255.0f);
    d->layerChannelMask = isolatedSelf ? KisCuda::CHANNEL_MASK_ALL
                                       : channelMaskFromFlags(paintLayer->projectionLeaf()->channelFlags(), cudaFmt, false);

    d->activeMirror = imgRes->mirrorForDevice(paintLayer->paintDevice());
    if (!d->activeMirror) return nullptr;
    d->indirectMirror = std::make_unique<KisGpuLayerMirror>(image->colorSpace());

    if (!belowByLevel[0].isEmpty()) {
        const bool singleOpaqueBelowShortcut =
            (belowByLevel.size() == 1 &&
             belowByLevel[0].size() == 1 &&
             belowByLevel[0][0].blendMode == KisCuda::BlendOver &&
             belowByLevel[0][0].opacity >= 0.9999f &&
             belowByLevel[0][0].channelMask == KisCuda::CHANNEL_MASK_ALL &&
             !belowByLevel[0][0].transMaskDev &&
             image->projection()->defaultPixel().opacityU8() == 0);

        if (belowByLevel.size() == 1 && !singleOpaqueBelowShortcut) {
            QVector<BackdropLayerKey> key;
            key.reserve(belowByLevel[0].size());
            for (const LayerStackEntry &bl : belowByLevel[0]) {
                BackdropLayerKey k;
                k.dev = bl.device.data();
                k.seqNo = bl.device ? bl.device->sequenceNumber() : 0;
                k.frameId = backdropDeviceFrameId(bl.device.data());
                k.offX = bl.device ? bl.device->x() : 0;
                k.offY = bl.device ? bl.device->y() : 0;
                k.tmDev = bl.transMaskDev.data();
                k.tmSeqNo = bl.transMaskDev ? bl.transMaskDev->sequenceNumber() : 0;
                k.tmFrameId = backdropDeviceFrameId(bl.transMaskDev.data());
                k.tmOffX = bl.transMaskDev ? bl.transMaskDev->x() : 0;
                k.tmOffY = bl.transMaskDev ? bl.transMaskDev->y() : 0;
                k.blendMode = int(bl.blendMode);
                k.opacity = bl.opacity;
                k.channelMask = bl.channelMask;
                key.append(k);
            }
            const QByteArray bgBytes(reinterpret_cast<const char *>(image->projection()->defaultPixel().data()),
                                     int(image->colorSpace()->pixelSize()));
            QMutexLocker rl(&imgRes->mutex);
            imgRes->drainPendingDestroyedLocked();
            if (imgRes->cachedBackdropMirror &&
                imgRes->cachedBackdropMirror->format() == gpuFmt &&
                imgRes->cachedBackdropKey == key &&
                imgRes->cachedBackdropBg == bgBytes) {
                d->backdropMirror = imgRes->cachedBackdropMirror;
                d->bakedBackdropTiles = imgRes->cachedBakedBackdropTiles;
            } else {
                if (!imgRes->cachedBackdropMirror || imgRes->cachedBackdropMirror->format() != gpuFmt) {
                    imgRes->cachedBackdropMirror = std::make_shared<KisGpuLayerMirror>(image->colorSpace());
                } else {
                    imgRes->cachedBackdropMirror->releaseAllTiles();
                }
                imgRes->cachedBackdropKey = key;
                imgRes->cachedBackdropBg = bgBytes;
                imgRes->cachedBakedBackdropTiles.clear();
                d->backdropMirror = imgRes->cachedBackdropMirror;
            }
            d->backdropCacheKey = std::move(key);
            d->backdropCacheBg = bgBytes;
            d->usesCachedBackdrop = true;
        } else {
            d->backdropMirror = std::make_shared<KisGpuLayerMirror>(image->colorSpace());
        }
    }
    for (int l = 1; l < belowByLevel.size(); ++l) {
        d->groupBackdropMirrors.push_back(std::make_unique<KisGpuLayerMirror>(image->colorSpace()));
    }
    if (activeTM && activeTM->selection()) {
        d->activeTransMaskDev = activeTM->selection()->projection();
        d->activeTransMaskMirror = imgRes->mirrorForDevice(d->activeTransMaskDev);
    }

    d->belowLayers = belowByLevel[0];
    d->groupBelowLayers = belowByLevel.mid(1);
    d->aboveLayers = std::move(above);
    d->ancestorGroups = std::move(ancestorGroups);
    d->active = true;

    if (KisGpuProfiler::enabled()) {
        KisGpuProfiler::log("TRANSFORM_PREVIEW_BEGIN layer=%s src=%dx%d img=%dx%d below=%d above=%d",
                            qPrintable(paintLayer->name()),
                            srcBounds.width(), srcBounds.height(),
                            image->width(), image->height(),
                            d->belowLayers.size(), d->aboveLayers.size());
    }

    {
        QMutexLocker l(&reg->mutex);
        imgRes->activeSession = session;
        reg->activeCount.fetch_add(1, std::memory_order_release);
    }
    return session;
}

bool KisGpuStrokeSession::updateTransformProjective(const QTransform &forwardTransform,
                                                    bool nearestNeighbor,
                                                    QRect *outDirtyRect)
{
    if (outDirtyRect) *outDirtyRect = QRect();
    if (!m_d->active || !m_d->isTransformPreview) return false;

    bool invertible = false;
    const QTransform inv = forwardTransform.inverted(&invertible);
    if (!invertible) return false;

    const bool prof = KisGpuProfiler::enabled();
    QElapsedTimer tFrame;
    if (prof) tFrame.start();

    QMutexLocker lock(&m_d->strokeMutex);
    if (!m_d->active || !m_d->isTransformPreview) return false;

    QRect newDirty;
    if (!m_d->transformSrcBounds.isEmpty() && m_d->transformSrcTex != 0) {
        newDirty = forwardTransform.mapRect(QRectF(m_d->transformSrcBounds)).toAlignedRect().adjusted(-1, -1, 1, 1)
                   & m_d->imageBounds;
    }
    const QRect updateRect = (m_d->prevTransformDirtyRect | newDirty) & m_d->imageBounds;
    if (updateRect.isEmpty()) {
        m_d->prevTransformDirtyRect = newDirty;
        return true;
    }

    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    cudaStream_t st = ctx->computeStream();

    if (!newDirty.isEmpty() && m_d->transformSrcTex != 0) {
        m_d->indirectMirror->ensureAllocated(newDirty, nullptr, st);
        const int c0 = KisGpuLayerMirror::pixelToMacroCoord(newDirty.left());
        const int c1 = KisGpuLayerMirror::pixelToMacroCoord(newDirty.right());
        const int r0 = KisGpuLayerMirror::pixelToMacroCoord(newDirty.top());
        const int r1 = KisGpuLayerMirror::pixelToMacroCoord(newDirty.bottom());
        const int cols = c1 - c0 + 1;
        const int rows = r1 - r0 + 1;
        std::vector<uint8_t *> indGrid(size_t(cols * rows), nullptr);
        m_d->indirectMirror->fillTilePtrGrid(c0, r0, cols, rows, indGrid.data());

        QVector<KisCuda::GpuMacroTileTransformJob> tJobs;
        tJobs.reserve(cols * rows);
        for (int gr = 0; gr < rows; ++gr) {
            for (int gc = 0; gc < cols; ++gc) {
                uint8_t *ptr = indGrid[size_t(gr * cols + gc)];
                if (!ptr) continue;
                KisCuda::GpuMacroTileTransformJob tj{};
                tj.dstTile = ptr;
                tj.originX = (c0 + gc) * KisCuda::MACRO_TILE_DIM;
                tj.originY = (r0 + gr) * KisCuda::MACRO_TILE_DIM;
                tJobs.append(tj);
            }
        }
        if (!tJobs.isEmpty()) {
            KisCuda::ProjectiveTransformParams p{};
            p.colorFmt = m_d->cudaColorFmt;
            p.srcOriginX = m_d->transformSrcBounds.x();
            p.srcOriginY = m_d->transformSrcBounds.y();
            p.srcW = m_d->transformSrcBounds.width();
            p.srcH = m_d->transformSrcBounds.height();
            p.nearestNeighbor = nearestNeighbor ? 1 : 0;
            p.invM[0] = float(inv.m11()); p.invM[1] = float(inv.m21()); p.invM[2] = float(inv.m31());
            p.invM[3] = float(inv.m12()); p.invM[4] = float(inv.m22()); p.invM[5] = float(inv.m32());
            p.invM[6] = float(inv.m13()); p.invM[7] = float(inv.m23()); p.invM[8] = float(inv.m33());

            const size_t jb = size_t(tJobs.size()) * sizeof(KisCuda::GpuMacroTileTransformJob);
            void *d_tJobs = m_d->acquireUploadBuf(jb);
            if (!d_tJobs) return false;
            cudaMemcpyAsync(d_tJobs, tJobs.constData(), jb, cudaMemcpyHostToDevice, st);
            KisCuda::launchProjectiveTransformMacroTiles(
                static_cast<cudaTextureObject_t>(m_d->transformSrcTex),
                reinterpret_cast<const KisCuda::GpuMacroTileTransformJob *>(d_tJobs),
                tJobs.size(), p, st);
        }
    }

    m_d->transformActiveRect = newDirty;
    KisCuda::GpuDabParams dp{};
    KoColor dummy(m_d->paintLayer->colorSpace());
    m_d->fillCommonDabParams(dp, dummy, updateRect, 1.0, 1.0);
    dp.dabKind = KisCuda::DabNone;
    const bool ok = m_d->dispatchMacroTileJobs(updateRect, dp, st);
    if (!ok) return false;

    m_d->prevTransformDirtyRect = newDirty;
    if (outDirtyRect) *outDirtyRect = updateRect;

    if (prof) {
        KisGpuProfiler::log("TRANSFORM_PREVIEW_GPU rect=%dx%d ms=%.2fms",
                            updateRect.width(), updateRect.height(),
                            tFrame.nsecsElapsed() * 1e-6);
    }
    return true;
}

bool KisGpuStrokeSession::updateTransformWarp(int warpType,
                                              const QVector<QPointF> &origPoints,
                                              const QVector<QPointF> &transfPoints,
                                              qreal alpha,
                                              QRect *outDirtyRect)
{
    if (outDirtyRect) *outDirtyRect = QRect();
    if (!m_d->active || !m_d->isTransformPreview) return false;
    if (warpType < 0 || warpType > 2 || origPoints.size() < 2 ||
        origPoints.size() != transfPoints.size() || origPoints.size() > KisCuda::MAX_WARP_POINTS) {
        return false;
    }

    const bool prof = KisGpuProfiler::enabled();
    QElapsedTimer tFrame;
    if (prof) tFrame.start();

    QMutexLocker lock(&m_d->strokeMutex);
    if (!m_d->active || !m_d->isTransformPreview) return false;

    QRect newDirty;
    if (!m_d->transformSrcBounds.isEmpty() && m_d->transformSrcTex != 0) {
        qreal maxDisp = 0.0;
        for (int i = 0; i < origPoints.size(); ++i) {
            const QPointF d = transfPoints[i] - origPoints[i];
            maxDisp = std::max(maxDisp, std::hypot(d.x(), d.y()));
        }
        const int pad = int(std::ceil(maxDisp)) + 4;
        newDirty = m_d->transformSrcBounds.adjusted(-pad, -pad, pad, pad) & m_d->imageBounds;
    }
    const QRect updateRect = (m_d->prevTransformDirtyRect | newDirty) & m_d->imageBounds;
    if (updateRect.isEmpty()) {
        m_d->prevTransformDirtyRect = newDirty;
        return true;
    }

    KisCudaContext *ctx = KisCudaContext::instance();
    cudaSetDevice(ctx->primaryDevice());
    cudaStream_t st = ctx->computeStream();

    if (!newDirty.isEmpty() && m_d->transformSrcTex != 0) {
        m_d->indirectMirror->ensureAllocated(newDirty, nullptr, st);
        const int c0 = KisGpuLayerMirror::pixelToMacroCoord(newDirty.left());
        const int c1 = KisGpuLayerMirror::pixelToMacroCoord(newDirty.right());
        const int r0 = KisGpuLayerMirror::pixelToMacroCoord(newDirty.top());
        const int r1 = KisGpuLayerMirror::pixelToMacroCoord(newDirty.bottom());
        const int cols = c1 - c0 + 1;
        const int rows = r1 - r0 + 1;
        std::vector<uint8_t *> indGrid(size_t(cols * rows), nullptr);
        m_d->indirectMirror->fillTilePtrGrid(c0, r0, cols, rows, indGrid.data());

        QVector<KisCuda::GpuMacroTileTransformJob> tJobs;
        tJobs.reserve(cols * rows);
        for (int gr = 0; gr < rows; ++gr) {
            for (int gc = 0; gc < cols; ++gc) {
                uint8_t *ptr = indGrid[size_t(gr * cols + gc)];
                if (!ptr) continue;
                KisCuda::GpuMacroTileTransformJob tj{};
                tj.dstTile = ptr;
                tj.originX = (c0 + gc) * KisCuda::MACRO_TILE_DIM;
                tj.originY = (r0 + gr) * KisCuda::MACRO_TILE_DIM;
                tJobs.append(tj);
            }
        }
        if (!tJobs.isEmpty()) {
            KisCuda::GpuWarpParams p{};
            p.colorFmt = m_d->cudaColorFmt;
            p.warpType = warpType;
            p.srcOriginX = m_d->transformSrcBounds.x();
            p.srcOriginY = m_d->transformSrcBounds.y();
            p.srcW = m_d->transformSrcBounds.width();
            p.srcH = m_d->transformSrcBounds.height();
            p.numPoints = origPoints.size();
            p.alpha = float(alpha);
            for (int i = 0; i < origPoints.size(); ++i) {
                p.dstPtsX[i] = float(transfPoints[i].x());
                p.dstPtsY[i] = float(transfPoints[i].y());
                p.srcPtsX[i] = float(origPoints[i].x());
                p.srcPtsY[i] = float(origPoints[i].y());
            }

            const size_t jb = size_t(tJobs.size()) * sizeof(KisCuda::GpuMacroTileTransformJob);
            void *d_tJobs = m_d->acquireUploadBuf(jb);
            if (!d_tJobs) return false;
            cudaMemcpyAsync(d_tJobs, tJobs.constData(), jb, cudaMemcpyHostToDevice, st);
            KisCuda::launchWarpTransformMacroTiles(
                static_cast<cudaTextureObject_t>(m_d->transformSrcTex),
                reinterpret_cast<const KisCuda::GpuMacroTileTransformJob *>(d_tJobs),
                tJobs.size(), p, st);
        }
    }

    m_d->transformActiveRect = newDirty;
    KisCuda::GpuDabParams dp{};
    KoColor dummy(m_d->paintLayer->colorSpace());
    m_d->fillCommonDabParams(dp, dummy, updateRect, 1.0, 1.0);
    dp.dabKind = KisCuda::DabNone;
    const bool ok = m_d->dispatchMacroTileJobs(updateRect, dp, st);
    if (!ok) return false;

    m_d->prevTransformDirtyRect = newDirty;
    if (outDirtyRect) *outDirtyRect = updateRect;

    if (prof) {
        KisGpuProfiler::log("TRANSFORM_WARP_PREVIEW_GPU rect=%dx%d ms=%.2fms",
                            updateRect.width(), updateRect.height(),
                            tFrame.nsecsElapsed() * 1e-6);
    }
    return true;
}

void KisGpuStrokeSession::endTransformPreview(bool invalidateProjection)
{
    if (!m_d->active || !m_d->isTransformPreview) return;

    GpuSessionRegistry *reg = GpuSessionRegistry::instance();
    {
        QMutexLocker l(&reg->mutex);
        if (m_d->imgRes && m_d->imgRes->activeSession.lock().get() == this) {
            m_d->imgRes->activeSession.reset();
        }
        reg->activeCount.fetch_sub(1, std::memory_order_release);
    }

    QMutexLocker lock(&m_d->strokeMutex);
    m_d->active = false;
    m_d->isTransformPreview = false;
    KisCudaContext::instance()->synchronizeCompute();

    if (m_d->indirectMirror) {
        m_d->indirectMirror->releaseAllTiles();
    }
    if (m_d->imgRes) {
        m_d->persistBakedBackdropTiles();
        if (invalidateProjection) {
            QMutexLocker rl(&m_d->imgRes->mutex);
            m_d->imgRes->validGpuProjectionRegion = QRegion();
            m_d->imgRes->dirtyGpuToCpuRegion = QRegion();
        }
    }
}
