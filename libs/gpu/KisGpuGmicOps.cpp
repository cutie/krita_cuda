/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisGpuGmicOps.h"
#include "KisCudaContext.h"
#include "KisGpuGmicKernels.h"

#include <KoColorModelStandardIds.h>
#include <KoColorSpace.h>
#include <kis_paint_device.h>

#include <QMutex>
#include <QMutexLocker>
#include <QtConcurrent>

#include <algorithm>
#include <cstring>
#include <vector>

namespace {

int mapColorSpaceToGmicFmt(const KoColorSpace *cs)
{
    if (!cs || cs->colorModelId() != RGBAColorModelID) {
        return -1;
    }
    const KoID depth = cs->colorDepthId();
    if (depth == Integer8BitsColorDepthID) return KisCudaGmic::FmtBGRA8;
    if (depth == Integer16BitsColorDepthID) return KisCudaGmic::FmtBGRA16;
    if (depth == Float16BitsColorDepthID) return KisCudaGmic::FmtRGBAF16;
    if (depth == Float32BitsColorDepthID) return KisCudaGmic::FmtRGBAF32;
    return -1;
}

struct DeviceWorkspace {
    QMutex mutex;
    void *d_interleaved = nullptr;
    size_t interleavedCap = 0;
    float *d_planar = nullptr;
    size_t planarCap = 0;
    float4 *d_bufs[6] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    size_t bufCap = 0;

    ~DeviceWorkspace()
    {
        if (d_interleaved) cudaFree(d_interleaved);
        if (d_planar) cudaFree(d_planar);
        for (int i = 0; i < 6; ++i) {
            if (d_bufs[i]) cudaFree(d_bufs[i]);
        }
    }

    bool ensureInterleaved(size_t bytes)
    {
        if (bytes <= interleavedCap) return true;
        if (d_interleaved) cudaFree(d_interleaved);
        d_interleaved = nullptr;
        interleavedCap = 0;
        if (cudaMalloc(&d_interleaved, bytes) != cudaSuccess) return false;
        interleavedCap = bytes;
        return true;
    }

    bool ensurePlanar(size_t bytes)
    {
        if (bytes <= planarCap) return true;
        if (d_planar) cudaFree(d_planar);
        d_planar = nullptr;
        planarCap = 0;
        if (cudaMalloc(&d_planar, bytes) != cudaSuccess) return false;
        planarCap = bytes;
        return true;
    }

    bool ensureFloat4Bufs(size_t nPixels)
    {
        const size_t bytes = std::max<size_t>(nPixels * sizeof(float4), 64);
        if (bytes <= bufCap) return true;
        for (int i = 0; i < 6; ++i) {
            if (d_bufs[i]) cudaFree(d_bufs[i]);
            d_bufs[i] = nullptr;
        }
        bufCap = 0;
        for (int i = 0; i < 6; ++i) {
            if (cudaMalloc(&d_bufs[i], bytes) != cudaSuccess) {
                for (int j = 0; j < i; ++j) {
                    cudaFree(d_bufs[j]);
                    d_bufs[j] = nullptr;
                }
                return false;
            }
        }
        bufCap = bytes;
        return true;
    }
};

DeviceWorkspace &workspace()
{
    static DeviceWorkspace ws;
    return ws;
}

struct FilterEntry {
    const char *cmd;
    KisCudaGmic::FilterId id;
    KisGpuGmicFilterInfo info;
};

const QVector<FilterEntry> &filterRegistry()
{
    static const QVector<FilterEntry> reg = {
        {"fx_smooth_guided", KisCudaGmic::FilterSmoothGuided,
         {"fx_smooth_guided", QStringLiteral("Smooth [Guided]"), {
             {QStringLiteral("Radius"), 1.0f, 32.0f, 5.0f, 1.0f, 1},
             {QStringLiteral("Smoothness"), 1.0f, 100.0f, 30.0f, 1.0f, 2},
         }}},
        {"fx_normalize_local", KisCudaGmic::FilterLocalNormalization,
         {"fx_normalize_local", QStringLiteral("Local Normalization"), {
             {QStringLiteral("Amplitude"), 0.1f, 10.0f, 2.0f, 0.1f, 0},
             {QStringLiteral("Radius"), 1.0f, 32.0f, 6.0f, 1.0f, 1},
             {QStringLiteral("Cut Low %"), 0.0f, 40.0f, 5.0f, 1.0f, 2},
             {QStringLiteral("Cut High %"), 0.0f, 40.0f, 20.0f, 1.0f, 3},
         }}},
        {"fx_map_tones", KisCudaGmic::FilterToneMapping,
         {"fx_map_tones", QStringLiteral("Tone Mapping"), {
             {QStringLiteral("Threshold"), 0.0f, 1.0f, 0.5f, 0.05f, 0},
             {QStringLiteral("Gamma"), 0.1f, 2.0f, 0.5f, 0.05f, 1},
             {QStringLiteral("Detail"), 0.0f, 10.0f, 4.0f, 0.25f, 2},
             {QStringLiteral("Scale"), 2.0f, 40.0f, 16.0f, 1.0f, 3},
         }}},
        {"fx_equalize_details", KisCudaGmic::FilterDetailsEqualizer,
         {"fx_equalize_details", QStringLiteral("Details Equalizer"), {
             {QStringLiteral("Fine"), 0.0f, 4.0f, 1.5f, 0.1f, 0},
             {QStringLiteral("Medium"), 0.0f, 4.0f, 1.2f, 0.1f, 1},
             {QStringLiteral("Coarse"), 0.0f, 4.0f, 1.0f, 0.1f, 4},
         }}},
        {"fx_freaky_bw", KisCudaGmic::FilterFreakyBW,
         {"fx_freaky_bw", QStringLiteral("Freaky B&W"), {
             {QStringLiteral("Threshold"), 0.0f, 100.0f, 90.0f, 1.0f, 0},
             {QStringLiteral("Scale"), 1.0f, 50.0f, 20.0f, 1.0f, 1},
         }}},
        {"fx_illustration_look", KisCudaGmic::FilterIllustrationLook,
         {"fx_illustration_look", QStringLiteral("Illustration Look"), {
             {QStringLiteral("Strength %"), 0.0f, 100.0f, 100.0f, 1.0f, 0},
             {QStringLiteral("Tone Mapping %"), 0.0f, 100.0f, 100.0f, 1.0f, 1},
             {QStringLiteral("Desaturate %"), 0.0f, 100.0f, 0.0f, 1.0f, 2},
         }}},
        {"fx_isophotes", KisCudaGmic::FilterIsophotes,
         {"fx_isophotes", QStringLiteral("Isophotes"), {
             {QStringLiteral("Levels"), 2.0f, 32.0f, 10.0f, 1.0f, 0},
             {QStringLiteral("Thickness"), 1.0f, 8.0f, 4.0f, 0.5f, 1},
         }}},
        {"fx_rodilius", KisCudaGmic::FilterRodilius,
         {"fx_rodilius", QStringLiteral("Rodilius"), {
             {QStringLiteral("Amplitude"), 0.0f, 30.0f, 10.0f, 1.0f, 0},
             {QStringLiteral("Length"), 2.0f, 32.0f, 10.0f, 1.0f, 1},
             {QStringLiteral("Sharpness"), 0.0f, 1000.0f, 300.0f, 10.0f, 2},
             {QStringLiteral("Orientations"), 1.0f, 12.0f, 5.0f, 1.0f, 3},
             {QStringLiteral("Angle Offset"), 0.0f, 180.0f, 30.0f, 1.0f, 4},
         }}},
        {"fx_ink_wash", KisCudaGmic::FilterInkWash,
         {"fx_ink_wash", QStringLiteral("Ink Wash"), {
             {QStringLiteral("Size"), 0.0f, 2.0f, 0.14f, 0.02f, 0},
             {QStringLiteral("Amplitude"), 0.0f, 50.0f, 23.0f, 1.0f, 1},
             {QStringLiteral("Paper Lift"), 0.0f, 5.0f, 0.0f, 0.1f, 2},
         }}},
        {"fx_superpixels", KisCudaGmic::FilterSuperPixels,
         {"fx_superpixels", QStringLiteral("Super-Pixels"), {
             {QStringLiteral("Cell Size"), 4.0f, 64.0f, 16.0f, 1.0f, 0},
             {QStringLiteral("Regularity"), 1.0f, 50.0f, 10.0f, 1.0f, 1},
         }}},
        {"afre_localcontrast", KisCudaGmic::FilterLocalContrast,
         {"afre_localcontrast", QStringLiteral("Local Contrast"), {
             {QStringLiteral("Radius"), 1.0f, 32.0f, 4.0f, 1.0f, 0},
             {QStringLiteral("Amount"), -100.0f, 100.0f, 50.0f, 1.0f, 1},
         }}},
        {"fx_freaky_details", KisCudaGmic::FilterFreakyDetails,
         {"fx_freaky_details", QStringLiteral("Freaky Details"), {
             {QStringLiteral("Amplitude"), 0.0f, 10.0f, 2.0f, 0.1f, 0},
             {QStringLiteral("Scale"), 1.0f, 40.0f, 10.0f, 1.0f, 1},
         }}},
        {"fx_mighty_details", KisCudaGmic::FilterMightyDetails,
         {"fx_mighty_details", QStringLiteral("Mighty Details"), {
             {QStringLiteral("Amplitude"), 0.0f, 100.0f, 25.0f, 1.0f, 0},
             {QStringLiteral("Scale"), 1.0f, 10.0f, 1.0f, 0.5f, 1},
         }}},
        {"cartoon", KisCudaGmic::FilterCartoon,
         {"cartoon", QStringLiteral("Cartoon"), {
             {QStringLiteral("Smoothness"), 1.0f, 12.0f, 3.0f, 1.0f, 0},
             {QStringLiteral("Sharpening"), 0.0f, 400.0f, 200.0f, 10.0f, 1},
             {QStringLiteral("Edge Threshold"), 0.0f, 100.0f, 20.0f, 1.0f, 2},
             {QStringLiteral("Edge Thickness"), 0.0f, 2.0f, 0.25f, 0.05f, 3},
             {QStringLiteral("Color Boost"), 0.0f, 3.0f, 1.5f, 0.1f, 4},
             {QStringLiteral("Quantization"), 2.0f, 32.0f, 8.0f, 1.0f, 5},
         }}},
        {"fx_posterize", KisCudaGmic::FilterPosterize,
         {"fx_posterize", QStringLiteral("Posterize"), {
             {QStringLiteral("Smoothness"), 0.0f, 300.0f, 150.0f, 5.0f, 0},
             {QStringLiteral("Levels"), 2.0f, 32.0f, 12.0f, 1.0f, 3},
         }}},
        {"fx_burn", KisCudaGmic::FilterBurn,
         {"fx_burn", QStringLiteral("Burn"), {
             {QStringLiteral("Amplitude"), 0.0f, 3.0f, 0.5f, 0.05f, 0},
         }}},
        {"fx_dodgeburn", KisCudaGmic::FilterDodgeBurn,
         {"fx_dodgeburn", QStringLiteral("Dodge and Burn"), {
             {QStringLiteral("Highlights"), -100.0f, 100.0f, 15.0f, 1.0f, 0},
             {QStringLiteral("Shadows"), -100.0f, 100.0f, 40.0f, 1.0f, 4},
         }}},
        {"fx_boost_chroma", KisCudaGmic::FilterBoostChroma,
         {"fx_boost_chroma", QStringLiteral("Boost Chromaticity"), {
             {QStringLiteral("Amplitude"), -100.0f, 100.0f, 50.0f, 1.0f, 0},
         }}},
        {"fx_tk_colortemp", KisCudaGmic::FilterColorTemp,
         {"fx_tk_colortemp", QStringLiteral("Color Temperature"), {
             {QStringLiteral("Temperature"), -100.0f, 100.0f, 0.0f, 1.0f, 0},
             {QStringLiteral("Tint"), -100.0f, 100.0f, 0.0f, 1.0f, 1},
         }}},
        {"gcd_temp_balance", KisCudaGmic::FilterTempBalance,
         {"gcd_temp_balance", QStringLiteral("Temperature Balance"), {
             {QStringLiteral("Temperature"), -100.0f, 100.0f, 0.0f, 1.0f, 0},
             {QStringLiteral("Tint"), -100.0f, 100.0f, 0.0f, 1.0f, 1},
         }}},
        {"gcd_auto_balance", KisCudaGmic::FilterAutoBalance,
         {"gcd_auto_balance", QStringLiteral("Auto Balance"), {
             {QStringLiteral("Strength"), 0.0f, 100.0f, 30.0f, 1.0f, 0},
         }}},
        {"fx_balance_gamma", KisCudaGmic::FilterColorBalanceGamma,
         {"fx_balance_gamma", QStringLiteral("Color Balance (Gamma)"), {
             {QStringLiteral("Red Mid"), 16.0f, 240.0f, 128.0f, 1.0f, 0},
             {QStringLiteral("Green Mid"), 16.0f, 240.0f, 128.0f, 1.0f, 1},
             {QStringLiteral("Blue Mid"), 16.0f, 240.0f, 128.0f, 1.0f, 2},
         }}},
        {"afre_brightness", KisCudaGmic::FilterBrightness,
         {"afre_brightness", QStringLiteral("Brightness"), {
             {QStringLiteral("Amount"), -100.0f, 100.0f, 50.0f, 1.0f, 0},
         }}},
        {"afre_contrast", KisCudaGmic::FilterContrast,
         {"afre_contrast", QStringLiteral("Contrast"), {
             {QStringLiteral("Amount"), -200.0f, 200.0f, 0.0f, 1.0f, 0},
         }}},
        {"fx_zonesystem", KisCudaGmic::FilterZoneSystem,
         {"fx_zonesystem", QStringLiteral("Zone System"), {
             {QStringLiteral("Shadows Zone"), 1.0f, 5.0f, 1.0f, 1.0f, 0},
             {QStringLiteral("Highlights Zone"), 6.0f, 10.0f, 10.0f, 1.0f, 1},
             {QStringLiteral("Gamma"), 0.0f, 5.0f, 1.0f, 0.05f, 2},
             {QStringLiteral("Contrast"), 0.0f, 4.0f, 1.0f, 0.05f, 3},
             {QStringLiteral("Black Point"), 0.0f, 255.0f, 0.0f, 1.0f, 4},
             {QStringLiteral("White Point"), 0.0f, 255.0f, 255.0f, 1.0f, 5},
         }}},
        {"fx_gcd_norm_eq", KisCudaGmic::FilterDesaturateNorm,
         {"fx_gcd_norm_eq", QStringLiteral("Desaturate Norm"), {
             {QStringLiteral("Amount"), 0.0f, 1.0f, 0.5f, 0.05f, 0},
             {QStringLiteral("Norm P"), 0.5f, 6.0f, 2.0f, 0.1f, 2},
         }}},
        {"gcd_normalize_brightness", KisCudaGmic::FilterNormalizeBrightness,
         {"gcd_normalize_brightness", QStringLiteral("Normalize Brightness"), {
             {QStringLiteral("Strength"), 0.0f, 100.0f, 100.0f, 1.0f, 1},
         }}},
        {"fx_spherize", KisCudaGmic::FilterSpherize,
         {"fx_spherize", QStringLiteral("Spherize"), {
             {QStringLiteral("Radius %"), 5.0f, 100.0f, 50.0f, 1.0f, 0},
             {QStringLiteral("Amount"), 0.1f, 4.0f, 1.0f, 0.05f, 1},
             {QStringLiteral("Center X %"), 0.0f, 100.0f, 50.0f, 1.0f, 3},
             {QStringLiteral("Center Y %"), 0.0f, 100.0f, 50.0f, 1.0f, 3},
         }}},
        {"fx_distort_lens", KisCudaGmic::FilterDistortLens,
         {"fx_distort_lens", QStringLiteral("Distort Lens"), {
             {QStringLiteral("Amplitude"), -1.0f, 1.0f, 0.1f, 0.02f, 0},
             {QStringLiteral("Center X %"), 0.0f, 100.0f, 50.0f, 1.0f, 3},
             {QStringLiteral("Center Y %"), 0.0f, 100.0f, 50.0f, 1.0f, 3},
         }}},
        {"fx_gb_lb", KisCudaGmic::FilterLensBlur,
         {"fx_gb_lb", QStringLiteral("Lens Blur"), {
             {QStringLiteral("Radius"), 1.0f, 24.0f, 10.0f, 1.0f, 0},
             {QStringLiteral("Bokeh Boost"), 0.0f, 15.0f, 7.0f, 0.5f, 1},
         }}},
    };
    return reg;
}

const FilterEntry *findEntry(const QString &command)
{
    for (const auto &e : filterRegistry()) {
        if (command == QLatin1String(e.cmd)) {
            return &e;
        }
    }
    return nullptr;
}

KisCudaGmic::FilterParams packParams(const FilterEntry *e, const QVector<float> &vals)
{
    KisCudaGmic::FilterParams fp{};
    if (!e) return fp;
    // Map UI parameter slots cleanly to the kernel's expected fp.p[] slots
    auto at = [&](int idx, float fallback) -> float {
        return (idx >= 0 && idx < vals.size()) ? vals[idx] : fallback;
    };
    const int n = std::min<int>(10, e->info.params.size());
    for (int i = 0; i < n; ++i) {
        fp.p[i] = at(i, e->info.params[i].defaultVal);
    }
    // Special slot remappings where kernel reads non-contiguous indices
    if (e->id == KisCudaGmic::FilterDodgeBurn) {
        fp.p[0] = at(0, 15.0f);
        fp.p[4] = at(1, 40.0f);
    } else if (e->id == KisCudaGmic::FilterDesaturateNorm) {
        fp.p[0] = at(0, 0.5f);
        fp.p[2] = at(1, 2.0f);
    }
    return fp;
}

void readDeviceStripsParallel(KisPaintDeviceSP dev, const QRect &rc, uint8_t *dst, int pixelSize)
{
    const int w = rc.width();
    const int h = rc.height();
    const size_t rowBytes = size_t(w) * size_t(pixelSize);
    const int stripH = 128;
    const int numStrips = (h + stripH - 1) / stripH;
    if (numStrips <= 1) {
        dev->readBytes(dst, rc.x(), rc.y(), w, h);
        return;
    }
    QVector<int> strips(numStrips);
    for (int i = 0; i < numStrips; ++i) strips[i] = i;
    QtConcurrent::blockingMap(strips, [&](int s) {
        const int y0 = s * stripH;
        const int sh = std::min(stripH, h - y0);
        dev->readBytes(dst + size_t(y0) * rowBytes, rc.x(), rc.y() + y0, w, sh);
    });
}

} // namespace

bool KisGpuGmicOps::isCudaAvailable()
{
    return KisCudaContext::instance()->isAvailable();
}

bool KisGpuGmicOps::convertDeviceToPlanarF32(KisPaintDeviceSP dev,
                                             const QRect &rc,
                                             float *dstPlanar,
                                             int dstWidth,
                                             int dstHeight,
                                             float gmicUnitValue)
{
    if (!dev || !dstPlanar || dstWidth <= 0 || dstHeight <= 0) return false;
    if (!isCudaAvailable()) return false;
    const int fmt = mapColorSpaceToGmicFmt(dev->colorSpace());
    if (fmt < 0) return false;

    const QRect area = rc.isEmpty() ? QRect(0, 0, dstWidth, dstHeight) : rc;
    if (area.width() != dstWidth || area.height() != dstHeight) return false;

    const int pixelSize = int(dev->pixelSize());
    const size_t nPixels = size_t(dstWidth) * size_t(dstHeight);
    const size_t interBytes = nPixels * size_t(pixelSize);
    const size_t planarBytes = nPixels * 4 * sizeof(float);

    KisCudaContext *ctx = KisCudaContext::instance();
    DeviceWorkspace &ws = workspace();
    QMutexLocker wsLock(&ws.mutex);
    cudaSetDevice(ctx->primaryDevice());
    if (!ws.ensureInterleaved(interBytes) || !ws.ensurePlanar(planarBytes)) {
        return false;
    }

    QMutexLocker stageLock(ctx->stagingUsageMutex());
    uint8_t *staging = ctx->acquireStagingBuffer(interBytes);
    if (!staging) return false;

    readDeviceStripsParallel(dev, area, staging, pixelSize);

    cudaStream_t st = ctx->computeStream();
    if (cudaMemcpyAsync(ws.d_interleaved, staging, interBytes, cudaMemcpyHostToDevice, st) != cudaSuccess) {
        return false;
    }
    KisCudaGmic::launchInterleavedToPlanar(ws.d_interleaved, ws.d_planar,
                                           dstWidth, dstHeight, fmt, gmicUnitValue, st);
    if (cudaMemcpyAsync(dstPlanar, ws.d_planar, planarBytes, cudaMemcpyDeviceToHost, st) != cudaSuccess) {
        return false;
    }
    cudaStreamSynchronize(st);
    return true;
}

bool KisGpuGmicOps::convertPlanarF32ToDevice(const float *srcPlanar,
                                             int srcWidth,
                                             int srcHeight,
                                             int spectrum,
                                             KisPaintDeviceSP dst,
                                             float gmicUnitValue)
{
    if (!srcPlanar || !dst || srcWidth <= 0 || srcHeight <= 0) return false;
    if (spectrum < 1 || spectrum > 4) return false;
    if (!isCudaAvailable()) return false;
    const int fmt = mapColorSpaceToGmicFmt(dst->colorSpace());
    if (fmt < 0) return false;

    const int pixelSize = int(dst->pixelSize());
    const size_t nPixels = size_t(srcWidth) * size_t(srcHeight);
    const size_t interBytes = nPixels * size_t(pixelSize);
    const size_t planarBytes = nPixels * size_t(spectrum) * sizeof(float);

    KisCudaContext *ctx = KisCudaContext::instance();
    DeviceWorkspace &ws = workspace();
    QMutexLocker wsLock(&ws.mutex);
    cudaSetDevice(ctx->primaryDevice());
    if (!ws.ensureInterleaved(interBytes) || !ws.ensurePlanar(planarBytes)) {
        return false;
    }

    QMutexLocker stageLock(ctx->stagingUsageMutex());
    uint8_t *staging = ctx->acquireStagingBuffer(interBytes);
    if (!staging) return false;

    cudaStream_t st = ctx->computeStream();
    if (cudaMemcpyAsync(ws.d_planar, srcPlanar, planarBytes, cudaMemcpyHostToDevice, st) != cudaSuccess) {
        return false;
    }
    KisCudaGmic::launchPlanarToInterleaved(ws.d_planar, ws.d_interleaved,
                                           srcWidth, srcHeight, spectrum, fmt, gmicUnitValue, st);
    if (cudaMemcpyAsync(staging, ws.d_interleaved, interBytes, cudaMemcpyDeviceToHost, st) != cudaSuccess) {
        return false;
    }
    cudaStreamSynchronize(st);

    dst->clear();
    dst->moveTo(0, 0);
    dst->writeBytes(staging, 0, 0, srcWidth, srcHeight);
    dst->crop(0, 0, srcWidth, srcHeight);
    return true;
}

bool KisGpuGmicOps::isCommandSupported(const QString &command)
{
    return findEntry(command) != nullptr;
}

KisGpuGmicFilterInfo KisGpuGmicOps::filterInfo(const QString &command)
{
    if (const FilterEntry *e = findEntry(command)) {
        return e->info;
    }
    return {};
}

QVector<KisGpuGmicFilterInfo> KisGpuGmicOps::supportedFilters()
{
    QVector<KisGpuGmicFilterInfo> out;
    out.reserve(filterRegistry().size());
    for (const auto &e : filterRegistry()) {
        out.append(e.info);
    }
    return out;
}

QVector<float> KisGpuGmicOps::parseGmicParameters(const QString &command, const QStringList &rawParams)
{
    const FilterEntry *e = findEntry(command);
    if (!e) return {};
    QVector<float> out;
    out.reserve(e->info.params.size());

    // Special parsing for comma-separated RGB ("128,128,128") or XY ("50,50") in G'MIC JSON
    for (int i = 0; i < e->info.params.size(); ++i) {
        const auto &spec = e->info.params[i];
        float val = spec.defaultVal;
        if (e->id == KisCudaGmic::FilterColorBalanceGamma && !rawParams.isEmpty()) {
            const QStringList rgb = rawParams[0].split(QLatin1Char(','));
            if (i < rgb.size()) {
                bool ok = false;
                const float v = rgb[i].toFloat(&ok);
                if (ok) val = v;
            }
        } else if ((e->id == KisCudaGmic::FilterSpherize || e->id == KisCudaGmic::FilterDistortLens)
                   && spec.gmicParamIndex == 3 && rawParams.size() > 3) {
            const QStringList xy = rawParams[3].split(QLatin1Char(','));
            const int xyIdx = (spec.label.contains(QLatin1Char('Y'))) ? 1 : 0;
            if (xyIdx < xy.size()) {
                bool ok = false;
                const float v = xy[xyIdx].toFloat(&ok);
                if (ok) val = v;
            }
        } else if (spec.gmicParamIndex >= 0 && spec.gmicParamIndex < rawParams.size()) {
            bool ok = false;
            const float v = rawParams[spec.gmicParamIndex].toFloat(&ok);
            if (ok) val = v;
        }
        out.append(std::clamp(val, spec.minVal, spec.maxVal));
    }
    return out;
}

QImage KisGpuGmicOps::applyFilterToQImage(const QImage &srcIn,
                                          const QString &command,
                                          const QVector<float> &params)
{
    if (srcIn.isNull() || !isCudaAvailable()) return srcIn;
    const FilterEntry *e = findEntry(command);
    if (!e) return srcIn;

    QImage src = (srcIn.format() == QImage::Format_ARGB32)
                     ? srcIn
                     : srcIn.convertToFormat(QImage::Format_ARGB32);
    const int w = src.width();
    const int h = src.height();
    const size_t nPixels = size_t(w) * size_t(h);
    const size_t interBytes = nPixels * 4;

    KisCudaContext *ctx = KisCudaContext::instance();
    DeviceWorkspace &ws = workspace();
    QMutexLocker wsLock(&ws.mutex);
    cudaSetDevice(ctx->primaryDevice());
    if (!ws.ensureInterleaved(interBytes) || !ws.ensureFloat4Bufs(nPixels)) {
        return src;
    }

    QImage dst(w, h, QImage::Format_ARGB32);
    cudaStream_t st = ctx->computeStream();
    cudaMemcpyAsync(ws.d_interleaved, src.constBits(), interBytes, cudaMemcpyHostToDevice, st);
    KisCudaGmic::launchInterleavedToFloat4(ws.d_interleaved, ws.d_bufs[0], w, h, KisCudaGmic::FmtBGRA8, st);
    KisCudaGmic::launchGmicFilter(e->id, ws.d_bufs[0], ws.d_bufs[1],
                                  ws.d_bufs[2], ws.d_bufs[3], ws.d_bufs[4], ws.d_bufs[5],
                                  w, h, packParams(e, params), st);
    KisCudaGmic::launchFloat4ToInterleaved(ws.d_bufs[1], ws.d_interleaved, w, h, KisCudaGmic::FmtBGRA8, st);
    cudaMemcpyAsync(dst.bits(), ws.d_interleaved, interBytes, cudaMemcpyDeviceToHost, st);
    cudaStreamSynchronize(st);
    return dst;
}

bool KisGpuGmicOps::applyFilterToDevice(KisPaintDeviceSP srcDev,
                                        KisPaintDeviceSP dstDev,
                                        const QRect &rc,
                                        const QString &command,
                                        const QVector<float> &params)
{
    if (!srcDev || !dstDev || rc.isEmpty() || !isCudaAvailable()) return false;
    const FilterEntry *e = findEntry(command);
    if (!e) return false;
    const int fmt = mapColorSpaceToGmicFmt(srcDev->colorSpace());
    if (fmt < 0 || *srcDev->colorSpace() != *dstDev->colorSpace()) return false;

    const int w = rc.width();
    const int h = rc.height();
    const int pixelSize = int(srcDev->pixelSize());
    const size_t nPixels = size_t(w) * size_t(h);
    const size_t interBytes = nPixels * size_t(pixelSize);

    KisCudaContext *ctx = KisCudaContext::instance();
    DeviceWorkspace &ws = workspace();
    QMutexLocker wsLock(&ws.mutex);
    cudaSetDevice(ctx->primaryDevice());
    if (!ws.ensureInterleaved(interBytes) || !ws.ensureFloat4Bufs(nPixels)) {
        return false;
    }

    QMutexLocker stageLock(ctx->stagingUsageMutex());
    uint8_t *staging = ctx->acquireStagingBuffer(interBytes);
    if (!staging) return false;

    readDeviceStripsParallel(srcDev, rc, staging, pixelSize);

    cudaStream_t st = ctx->computeStream();
    cudaMemcpyAsync(ws.d_interleaved, staging, interBytes, cudaMemcpyHostToDevice, st);
    KisCudaGmic::launchInterleavedToFloat4(ws.d_interleaved, ws.d_bufs[0], w, h, fmt, st);
    KisCudaGmic::launchGmicFilter(e->id, ws.d_bufs[0], ws.d_bufs[1],
                                  ws.d_bufs[2], ws.d_bufs[3], ws.d_bufs[4], ws.d_bufs[5],
                                  w, h, packParams(e, params), st);
    KisCudaGmic::launchFloat4ToInterleaved(ws.d_bufs[1], ws.d_interleaved, w, h, fmt, st);
    cudaMemcpyAsync(staging, ws.d_interleaved, interBytes, cudaMemcpyDeviceToHost, st);
    cudaStreamSynchronize(st);

    dstDev->writeBytes(staging, rc.x(), rc.y(), w, h);
    return true;
}

bool KisGpuGmicOps::applyFilterToPlanarF32(float *planarData,
                                           int width,
                                           int height,
                                           int spectrum,
                                           const QString &command,
                                           const QVector<float> &params,
                                           float gmicUnitValue)
{
    if (!planarData || width <= 0 || height <= 0 || spectrum < 3 || spectrum > 4) return false;
    if (!isCudaAvailable()) return false;
    const FilterEntry *e = findEntry(command);
    if (!e) return false;

    const size_t nPixels = size_t(width) * size_t(height);
    const size_t planarBytes = nPixels * size_t(spectrum) * sizeof(float);

    KisCudaContext *ctx = KisCudaContext::instance();
    DeviceWorkspace &ws = workspace();
    QMutexLocker wsLock(&ws.mutex);
    cudaSetDevice(ctx->primaryDevice());
    if (!ws.ensurePlanar(planarBytes) || !ws.ensureFloat4Bufs(nPixels)) {
        return false;
    }

    cudaStream_t st = ctx->computeStream();
    if (cudaMemcpyAsync(ws.d_planar, planarData, planarBytes, cudaMemcpyHostToDevice, st) != cudaSuccess) {
        return false;
    }
    KisCudaGmic::launchPlanarToFloat4(ws.d_planar, ws.d_bufs[0], width, height, spectrum, gmicUnitValue, st);
    KisCudaGmic::launchGmicFilter(e->id, ws.d_bufs[0], ws.d_bufs[1],
                                  ws.d_bufs[2], ws.d_bufs[3], ws.d_bufs[4], ws.d_bufs[5],
                                  width, height, packParams(e, params), st);
    KisCudaGmic::launchFloat4ToPlanar(ws.d_bufs[1], ws.d_planar, width, height, spectrum, gmicUnitValue, st);
    if (cudaMemcpyAsync(planarData, ws.d_planar, planarBytes, cudaMemcpyDeviceToHost, st) != cudaSuccess) {
        return false;
    }
    cudaStreamSynchronize(st);
    return true;
}
