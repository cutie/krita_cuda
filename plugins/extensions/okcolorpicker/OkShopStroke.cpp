/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "OkShopStroke.h"
#include "OkColorSpace.h"

#include <QElapsedTimer>
#include <QFloat16>
#include <QIcon>
#include <algorithm>
#include <cmath>
#include <cstring>

#include <KoColorModelStandardIds.h>
#include <KoColorSpace.h>
#include <KisImageResolutionProxy.h>
#include <KisViewManager.h>
#include <commands/kis_set_global_selection_command.h>
#include <kis_action.h>
#include <kis_action_manager.h>
#include <kis_canvas2.h>
#include <kis_canvas_resource_provider.h>
#include <kis_default_bounds.h>
#include <kis_paint_device.h>
#include <kis_paint_layer.h>
#include <kis_pixel_selection.h>
#include <kis_selection_decoration.h>
#include <kis_selection_manager.h>
#include <kis_undo_adapter.h>

namespace {

inline float scaleForDepth(OkShopPreviewBuffer::Depth d)
{
    switch (d) {
    case OkShopPreviewBuffer::Depth::U8:  return 255.0f;
    case OkShopPreviewBuffer::Depth::U16: return 65535.0f;
    case OkShopPreviewBuffer::Depth::F16: return 1.0f;
    case OkShopPreviewBuffer::Depth::F32: return 1.0f;
    }
    return 255.0f;
}

inline int sampleBytes(OkShopPreviewBuffer::Depth d)
{
    switch (d) {
    case OkShopPreviewBuffer::Depth::U8:  return 1;
    case OkShopPreviewBuffer::Depth::U16: return 2;
    case OkShopPreviewBuffer::Depth::F16: return 2;
    case OkShopPreviewBuffer::Depth::F32: return 4;
    }
    return 1;
}

inline float readSampleNorm(const uint8_t *ptr, OkShopPreviewBuffer::Depth d, float invScale)
{
    switch (d) {
    case OkShopPreviewBuffer::Depth::U8:
        return float(*ptr) * invScale;
    case OkShopPreviewBuffer::Depth::U16: {
        uint16_t v = 0;
        std::memcpy(&v, ptr, sizeof(v));
        return float(v) * invScale;
    }
    case OkShopPreviewBuffer::Depth::F16: {
        qfloat16 v;
        std::memcpy(&v, ptr, sizeof(v));
        return float(v);
    }
    case OkShopPreviewBuffer::Depth::F32: {
        float v = 0.0f;
        std::memcpy(&v, ptr, sizeof(v));
        return v;
    }
    }
    return 0.0f;
}

inline void writeSampleScaled(uint8_t *ptr, OkShopPreviewBuffer::Depth d, float valScaled, float maxVal)
{
    switch (d) {
    case OkShopPreviewBuffer::Depth::U8: {
        const float clamped = std::clamp(valScaled, 0.0f, maxVal);
        *ptr = static_cast<uint8_t>(std::lround(clamped));
        return;
    }
    case OkShopPreviewBuffer::Depth::U16: {
        const float clamped = std::clamp(valScaled, 0.0f, maxVal);
        const uint16_t v = static_cast<uint16_t>(std::lround(clamped));
        std::memcpy(ptr, &v, sizeof(v));
        return;
    }
    case OkShopPreviewBuffer::Depth::F16: {
        const qfloat16 v(valScaled);
        std::memcpy(ptr, &v, sizeof(v));
        return;
    }
    case OkShopPreviewBuffer::Depth::F32: {
        std::memcpy(ptr, &valScaled, sizeof(valScaled));
        return;
    }
    }
}

inline bool readBoolSetting(const QString &key, bool defVal)
{
    return OkColor::readSetting(key, defVal ? QStringLiteral("1") : QStringLiteral("0"))
           != QLatin1String("0");
}

inline int readIntSetting(const QString &key, int defVal, int lo, int hi)
{
    bool ok = false;
    const int v = OkColor::readSetting(key, QString::number(defVal)).toInt(&ok);
    return ok ? std::clamp(v, lo, hi) : defVal;
}

} // namespace

// ---------------------------------------------------------------------------
// OkShopPreviewBuffer
// ---------------------------------------------------------------------------

bool OkShopPreviewBuffer::init(const std::vector<uint8_t> &base,
                               const std::vector<uint8_t> &maskU8,
                               int w, int h,
                               Depth d, int numChannels, int alphaIndex)
{
    if (w <= 0 || h <= 0 || numChannels < 2 || alphaIndex < 0 || alphaIndex >= numChannels) {
        return false;
    }
    const size_t nPix = size_t(w) * size_t(h);
    const size_t sb = size_t(sampleBytes(d));
    const size_t bpp = sb * size_t(numChannels);
    if (base.size() < nPix * bpp || maskU8.size() < nPix) {
        return false;
    }

    depth = d;
    scale = scaleForDepth(d);
    channels = numChannels;
    alphaPos = alphaIndex;
    width = w;
    height = h;
    baseBytes = base;
    outBytes = base;

    coveredIdx.clear();
    covA.clear();
    keep.clear();
    invOutA.clear();

    const float invScale = 1.0f / scale;
    for (size_t i = 0; i < nPix; ++i) {
        if (maskU8[i] == 0) continue;
        const float a = float(maskU8[i]) * (1.0f / 255.0f);
        const uint8_t *px = baseBytes.data() + i * bpp;
        const float ab = readSampleNorm(px + size_t(alphaPos) * sb, depth, invScale);
        const float outA = ab * (1.0f - a) + a;
        const float keepFactor = ab * (1.0f - a);
        const float inv = (outA > 1e-12f) ? (scale / outA) : 0.0f;

        coveredIdx.push_back(int(i));
        covA.push_back(a);
        invOutA.push_back(inv);
        for (int c = 0; c < channels; ++c) {
            if (c == alphaPos) {
                keep.push_back(0.0f);
            } else {
                const float bc = readSampleNorm(px + size_t(c) * sb, depth, invScale);
                keep.push_back(bc * keepFactor);
            }
        }
        // Alpha of covered pixels depends only on mask & base alpha, never on colour.
        uint8_t *dstPx = outBytes.data() + i * bpp;
        writeSampleScaled(dstPx + size_t(alphaPos) * sb, depth, outA * scale, scale);
    }
    return true;
}

const std::vector<uint8_t> &OkShopPreviewBuffer::render(const float *color)
{
    const size_t sb = size_t(sampleBytes(depth));
    const size_t bpp = sb * size_t(channels);
    const size_t count = coveredIdx.size();

    for (size_t k = 0; k < count; ++k) {
        const float a = covA[k];
        const float inv = invOutA[k];
        const float *keepPx = keep.data() + k * size_t(channels);
        uint8_t *dstPx = outBytes.data() + size_t(coveredIdx[k]) * bpp;
        for (int c = 0; c < channels; ++c) {
            if (c == alphaPos) continue;
            const float v = (a * color[c] + keepPx[c]) * inv;
            writeSampleScaled(dstPx + size_t(c) * sb, depth, v, scale);
        }
    }
    return outBytes;
}

// ---------------------------------------------------------------------------
// okRecoverStrokeMask
// ---------------------------------------------------------------------------

OkStrokeMaskResult okRecoverStrokeMask(const std::vector<uint8_t> &before,
                                       const std::vector<uint8_t> &after,
                                       int width, int height,
                                       OkShopPreviewBuffer::Depth depth,
                                       int channels, int alphaPos,
                                       const float *fgColor,
                                       const float *bgColor)
{
    OkStrokeMaskResult res;
    if (width <= 0 || height <= 0 || channels < 2 || alphaPos < 0 || alphaPos >= channels || !fgColor) {
        return res;
    }
    const size_t sb = size_t(sampleBytes(depth));
    const size_t bpp = sb * size_t(channels);
    const size_t totalBytes = size_t(width) * size_t(height) * bpp;
    if (before.size() < totalBytes || after.size() < totalBytes) {
        return res;
    }

    // Pass 1: find tight bounding box of pixels where before != after
    int x0 = width, y0 = height, x1 = -1, y1 = -1;
    for (int y = 0; y < height; ++y) {
        const size_t rowOff = size_t(y) * size_t(width) * bpp;
        const uint8_t *rb = before.data() + rowOff;
        const uint8_t *ra = after.data() + rowOff;
        if (std::memcmp(rb, ra, size_t(width) * bpp) == 0) {
            continue;
        }
        if (y < y0) y0 = y;
        if (y > y1) y1 = y;
        for (int x = 0; x < width; ++x) {
            if (std::memcmp(rb + size_t(x) * bpp, ra + size_t(x) * bpp, bpp) != 0) {
                if (x < x0) x0 = x;
                if (x > x1) x1 = x;
            }
        }
    }
    if (x1 < x0 || y1 < y0) {
        return res; // nothing changed
    }

    const int cw = x1 - x0 + 1;
    const int ch = y1 - y0 + 1;
    res.localRect = QRect(x0, y0, cw, ch);
    res.fgMask.assign(size_t(cw) * size_t(ch), 0);
    if (bgColor) {
        res.bgMask.assign(size_t(cw) * size_t(ch), 0);
    }

    const float invScale = 1.0f / scaleForDepth(depth);
    double sqSum = 0.0;
    size_t changedCount = 0;

    float pb[16], pa[16], e[16], d[16], eb[16];
    const int maxC = std::min(channels, 16);

    for (int ly = 0; ly < ch; ++ly) {
        const int y = y0 + ly;
        for (int lx = 0; lx < cw; ++lx) {
            const int x = x0 + lx;
            const size_t off = (size_t(y) * size_t(width) + size_t(x)) * bpp;
            const uint8_t *bPtr = before.data() + off;
            const uint8_t *aPtr = after.data() + off;
            if (std::memcmp(bPtr, aPtr, bpp) == 0) {
                continue;
            }

            const float ab = readSampleNorm(bPtr + size_t(alphaPos) * sb, depth, invScale);
            const float ao = readSampleNorm(aPtr + size_t(alphaPos) * sb, depth, invScale);
            const float ea = 1.0f - ab;
            const float da = ao - ab;

            for (int c = 0; c < maxC; ++c) {
                if (c == alphaPos) continue;
                const float bc = readSampleNorm(bPtr + size_t(c) * sb, depth, invScale);
                const float ac = readSampleNorm(aPtr + size_t(c) * sb, depth, invScale);
                pb[c] = bc * ab;
                pa[c] = ac * ao;
                e[c] = fgColor[c] - pb[c];
                d[c] = pa[c] - pb[c];
            }

            const size_t outIdx = size_t(ly) * size_t(cw) + size_t(lx);

            if (!bgColor) {
                float num = da * ea;
                float den = ea * ea;
                float dd = da * da;
                for (int c = 0; c < maxC; ++c) {
                    if (c == alphaPos) continue;
                    num += d[c] * e[c];
                    den += e[c] * e[c];
                    dd += d[c] * d[c];
                }
                const float a = std::clamp(num / std::max(den, 1e-12f), 0.0f, 1.0f);
                const double sq = std::max(0.0, double(dd) - 2.0 * double(a) * double(num)
                                                    + double(a) * double(a) * double(den));
                sqSum += sq;
                ++changedCount;
                res.fgMask[outIdx] = static_cast<uint8_t>(std::lround(a * 255.0f));
            } else {
                float ff = ea * ea, bb = ea * ea, fb = ea * ea;
                float df = da * ea, db = da * ea;
                for (int c = 0; c < maxC; ++c) {
                    if (c == alphaPos) continue;
                    eb[c] = bgColor[c] - pb[c];
                    ff += e[c] * e[c];
                    bb += eb[c] * eb[c];
                    fb += e[c] * eb[c];
                    df += d[c] * e[c];
                    db += d[c] * eb[c];
                }
                const float det = std::max(ff * bb - fb * fb, 1e-12f);
                float u = std::clamp((df * bb - db * fb) / det, 0.0f, 1.0f);
                float v = std::clamp((db * ff - df * fb) / det, 0.0f, 1.0f);
                const float s = std::max(u + v, 1.0f);
                u /= s;
                v /= s;

                double sq = double(da - (u + v) * ea) * double(da - (u + v) * ea);
                for (int c = 0; c < maxC; ++c) {
                    if (c == alphaPos) continue;
                    const double rc = double(d[c]) - double(u) * double(e[c]) - double(v) * double(eb[c]);
                    sq += rc * rc;
                }
                sqSum += sq;
                ++changedCount;

                const float c1 = (u < 1.0f) ? std::clamp(v / std::max(1.0f - u, 1e-12f), 0.0f, 1.0f) : 0.0f;
                res.bgMask[outIdx] = static_cast<uint8_t>(std::lround(c1 * 255.0f));
                res.fgMask[outIdx] = static_cast<uint8_t>(std::lround(u * 255.0f));
            }
        }
    }

    res.rms = (changedCount > 0)
                  ? float(std::sqrt(sqSum / double(changedCount * size_t(maxC))))
                  : 0.0f;
    res.valid = (changedCount > 0);
    return res;
}

// ---------------------------------------------------------------------------
// OkShopStrokeSession
// ---------------------------------------------------------------------------

OkShopStrokeSession::OkShopStrokeSession(KisViewManager *vm, QObject *parent)
    : QObject(parent)
    , m_vm(vm)
{
    m_recolorTimer.setSingleShot(true);
    m_recolorTimer.setInterval(0);
    connect(&m_recolorTimer, &QTimer::timeout, this, &OkShopStrokeSession::flushRecolor);
}

OkShopStrokeSession::~OkShopStrokeSession()
{
    if (!m_done) {
        finish();
    } else {
        restoreAnts();
    }
}

void OkShopStrokeSession::showFloatingMessage(const QString &msg, int timeoutMs) const
{
    if (m_vm) {
        m_vm->showFloatingMessage(msg, QIcon(), timeoutMs, KisFloatingMessage::Medium);
    }
}

void OkShopStrokeSession::hideAnts()
{
    if (m_antsHidden || !readBoolSetting(QStringLiteral("shop_hide_ants"), true)) {
        return;
    }
    if (!m_vm || !m_vm->canvasBase() || !m_vm->selectionManager()) {
        return;
    }
    KisSelectionDecoration *deco = qobject_cast<KisSelectionDecoration *>(
        m_vm->canvasBase()->decoration(QStringLiteral("selection")).data());
    if (deco && deco->selectionVisible()) {
        m_vm->selectionManager()->toggleDisplaySelection();
        m_vm->canvasBase()->updateCanvas();
        m_antsHidden = true;
    }
}

void OkShopStrokeSession::restoreAnts()
{
    if (!m_antsHidden) {
        return;
    }
    m_antsHidden = false;
    if (!m_vm || !m_vm->canvasBase() || !m_vm->selectionManager()) {
        return;
    }
    KisSelectionDecoration *deco = qobject_cast<KisSelectionDecoration *>(
        m_vm->canvasBase()->decoration(QStringLiteral("selection")).data());
    if (deco && !deco->selectionVisible()) {
        m_vm->selectionManager()->toggleDisplaySelection();
        m_vm->canvasBase()->updateCanvas();
    }
}

void OkShopStrokeSession::setGlobalSelection(KisSelectionSP sel) const
{
    KisImageSP img = m_image.toStrongRef();
    if (!img || !img->undoAdapter()) return;
    img->undoAdapter()->addCommand(new KisSetGlobalSelectionCommand(img, sel));
}

bool OkShopStrokeSession::queryLayerDepth(OkShopPreviewBuffer::Depth &outDepth,
                                          int &outChannels,
                                          int &outAlphaPos) const
{
    KisNodeSP node = m_node.toStrongRef();
    if (!node || !node->paintDevice()) return false;
    const KoColorSpace *cs = node->paintDevice()->colorSpace();
    if (!cs) return false;
    const QString depthId = cs->colorDepthId().id();
    if (depthId == Integer8BitsColorDepthID.id()) {
        outDepth = OkShopPreviewBuffer::Depth::U8;
    } else if (depthId == Integer16BitsColorDepthID.id()) {
        outDepth = OkShopPreviewBuffer::Depth::U16;
    } else if (depthId == Float16BitsColorDepthID.id()) {
        outDepth = OkShopPreviewBuffer::Depth::F16;
    } else if (depthId == Float32BitsColorDepthID.id()) {
        outDepth = OkShopPreviewBuffer::Depth::F32;
    } else {
        return false;
    }
    outChannels = int(cs->channelCount());
    outAlphaPos = int(cs->alphaPos());
    return (outChannels >= 2 && outAlphaPos >= 0 && outAlphaPos < outChannels);
}

bool OkShopStrokeSession::extractNormalizedColor(const KoColor &kc, std::vector<float> &out) const
{
    KisNodeSP node = m_node.toStrongRef();
    if (!node || !node->paintDevice()) return false;
    const KoColorSpace *cs = node->paintDevice()->colorSpace();
    if (!cs) return false;
    KoColor converted = kc;
    converted.convertTo(cs);
    const size_t sb = size_t(sampleBytes(m_depth));
    const float invScale = 1.0f / scaleForDepth(m_depth);
    out.resize(size_t(m_channels), 0.0f);
    const uint8_t *px = converted.data();
    for (int c = 0; c < m_channels; ++c) {
        out[size_t(c)] = readSampleNorm(px + size_t(c) * sb, m_depth, invScale);
    }
    return true;
}

bool OkShopStrokeSession::start(std::shared_ptr<OkShopStrokeSession> &previousFinished)
{
    if (!m_vm || !m_vm->image() || !m_vm->activeNode() || !m_vm->canvasResourceProvider()) {
        m_done = true;
        return false;
    }
    KisImageSP img = m_vm->image();
    KisNodeSP node = m_vm->activeNode();
    auto *paintLayer = qobject_cast<KisPaintLayer *>(node.data());
    if (!paintLayer || paintLayer->userLocked()) {
        m_done = true;
        showFloatingMessage(QStringLiteral("Shop stroke: needs an unlocked paint layer"));
        return false;
    }

    m_image = img;
    m_node = node;
    if (!queryLayerDepth(m_depth, m_channels, m_alphaPos)) {
        m_done = true;
        showFloatingMessage(QStringLiteral("Shop stroke: unsupported colour depth"));
        return false;
    }

    std::shared_ptr<OkShopStrokeSession> prev = std::move(previousFinished);
    KisSelectionSP sel = img->globalSelection();
    if (readBoolSetting(QStringLiteral("shop_use_selection"), true)
        && sel && !sel->selectedExactRect().isEmpty()) {
        return beginSelectionTarget(sel);
    }

    if (prev && readBoolSetting(QStringLiteral("shop_resume"), true) && tryResumeFrom(prev)) {
        return true;
    }

    return beginStrokeRecovery();
}

bool OkShopStrokeSession::beginSelectionTarget(KisSelectionSP sel)
{
    KisImageSP img = m_image.toStrongRef();
    if (!img || !sel) {
        m_done = true;
        return false;
    }
    const QRect selRect = sel->selectedExactRect() & img->bounds();
    if (selRect.isEmpty()) {
        m_done = true;
        return false;
    }
    m_rect = selRect;
    m_mask.resize(size_t(selRect.width()) * size_t(selRect.height()));
    sel->pixelSelection()->readBytes(m_mask.data(), selRect.x(), selRect.y(),
                                     selRect.width(), selRect.height());
    hideAnts();
    m_restoreSel = false;
    m_selIsMask = false;
    m_dirty = false;
    m_ready = true;
    return true;
}

bool OkShopStrokeSession::tryResumeFrom(const std::shared_ptr<OkShopStrokeSession> &prev)
{
    KisImageSP img = m_image.toStrongRef();
    KisNodeSP node = m_node.toStrongRef();
    if (!img || !node || !m_vm || !m_vm->actionManager()) return false;
    if (prev->m_image.toStrongRef() != img || prev->m_node.toStrongRef() != node) return false;
    if (!prev->canResume() || prev->m_rect.isEmpty() || prev->m_mask.empty()) return false;

    KisAction *undoAct = m_vm->actionManager()->actionByName(QStringLiteral("edit_undo"));
    KisAction *redoAct = m_vm->actionManager()->actionByName(QStringLiteral("edit_redo"));
    if (!undoAct || !redoAct) return false;

    hideAnts();
    img->waitForDone();
    undoAct->trigger(); // undo "restore old selection" -> brings back stroke's selection
    img->waitForDone();

    KisSelectionSP sel = img->globalSelection();
    bool matches = false;
    if (sel) {
        std::vector<uint8_t> curMask(size_t(prev->m_rect.width()) * size_t(prev->m_rect.height()));
        sel->pixelSelection()->readBytes(curMask.data(),
                                         prev->m_rect.x(), prev->m_rect.y(),
                                         prev->m_rect.width(), prev->m_rect.height());
        matches = (curMask == prev->m_mask);
    }
    if (!matches) {
        redoAct->trigger();
        img->waitForDone();
        restoreAnts();
        return false;
    }

    // Undo the previous fill too so the layer holds the exact pre-stroke pixels again.
    undoAct->trigger();
    img->waitForDone();

    m_prevSel = prev->m_prevSel;
    m_rect = prev->m_rect;
    m_mask = prev->m_mask;
    m_restoreSel = true;
    m_selIsMask = true;

    if (!startPreviewBuffer()) {
        restoreAnts();
        return false;
    }
    std::vector<float> fg;
    if (extractNormalizedColor(m_vm->canvasResourceProvider()->fgColor(), fg)) {
        writePreview(fg.data());
    }
    img->waitForDone();
    m_dirty = false;
    m_ready = true;
    return true;
}

bool OkShopStrokeSession::beginStrokeRecovery()
{
    KisImageSP img = m_image.toStrongRef();
    KisNodeSP node = m_node.toStrongRef();
    if (!img || !node || !node->paintDevice() || !m_vm || !m_vm->actionManager()) {
        m_done = true;
        return false;
    }
    KisAction *undoAct = m_vm->actionManager()->actionByName(QStringLiteral("edit_undo"));
    KisAction *redoAct = m_vm->actionManager()->actionByName(QStringLiteral("edit_redo"));
    KisAction *bgFillAct = m_vm->actionManager()->actionByName(QStringLiteral("fill_selection_background_color"));
    if (!undoAct || !redoAct) {
        m_done = true;
        return false;
    }

    QElapsedTimer t0;
    t0.start();

    img->waitForDone();
    const QRect bounds = node->exactBounds();
    if (bounds.isEmpty()) {
        m_done = true;
        showFloatingMessage(QStringLiteral("Shop stroke: this layer is empty"));
        return false;
    }

    m_prevSel = img->globalSelection();

    const size_t bpp = size_t(sampleBytes(m_depth)) * size_t(m_channels);
    const size_t bufBytes = size_t(bounds.width()) * size_t(bounds.height()) * bpp;
    std::vector<uint8_t> after(bufBytes);
    node->paintDevice()->readBytes(after.data(), bounds.x(), bounds.y(),
                                   bounds.width(), bounds.height());

    // Hide ants before undoing so nothing flashes if prevSel exists.
    hideAnts();
    undoAct->trigger();
    img->waitForDone();

    std::vector<uint8_t> before(bufBytes);
    node->paintDevice()->readBytes(before.data(), bounds.x(), bounds.y(),
                                   bounds.width(), bounds.height());

    std::vector<float> fg, bg;
    if (!extractNormalizedColor(m_vm->canvasResourceProvider()->fgColor(), fg)
        || !extractNormalizedColor(m_vm->canvasResourceProvider()->bgColor(), bg)) {
        redoAct->trigger();
        img->waitForDone();
        restoreAnts();
        m_done = true;
        return false;
    }

    const float tol = float(readIntSetting(QStringLiteral("shop_tolerance"), 3, 1, 25)) / 100.0f;
    OkStrokeMaskResult res = okRecoverStrokeMask(before, after,
                                                 bounds.width(), bounds.height(),
                                                 m_depth, m_channels, m_alphaPos,
                                                 fg.data(), nullptr);
    if (res.valid && res.rms > tol) {
        OkStrokeMaskResult grad = okRecoverStrokeMask(before, after,
                                                      bounds.width(), bounds.height(),
                                                      m_depth, m_channels, m_alphaPos,
                                                      fg.data(), bg.data());
        bool hasFg = false;
        for (uint8_t v : grad.fgMask) {
            if (v > 0) { hasFg = true; break; }
        }
        if (grad.valid && grad.rms <= tol && hasFg) {
            res = std::move(grad);
        }
    }

    if (!res.valid || res.rms > tol) {
        redoAct->trigger();
        img->waitForDone();
        restoreAnts();
        m_done = true;
        showFloatingMessage(
            res.valid
                ? QStringLiteral("Shop stroke: last step is not a stroke or FG-BG gradient in the current colours")
                : QStringLiteral("Shop stroke: nothing changed on this layer"),
            4500);
        return false;
    }

    m_rect = QRect(bounds.x() + res.localRect.x(),
                   bounds.y() + res.localRect.y(),
                   res.localRect.width(),
                   res.localRect.height());
    m_mask = std::move(res.fgMask);

    if (!res.bgMask.empty() && bgFillAct) {
        KisSelectionSP bgSel = new KisSelection(new KisDefaultBounds(img),
                                                toQShared(new KisImageResolutionProxy(img)));
        bgSel->pixelSelection()->writeBytes(res.bgMask.data(),
                                            m_rect.x(), m_rect.y(),
                                            m_rect.width(), m_rect.height());
        bgSel->updateProjection(m_rect);
        setGlobalSelection(bgSel);
        bgFillAct->trigger();
        img->waitForDone();
    }

    if (!startPreviewBuffer()) {
        redoAct->trigger();
        img->waitForDone();
        restoreAnts();
        m_done = true;
        return false;
    }

    // Put the stroke straight back as live preview pixels (no selection active ->
    // zero marching ants, zero flicker, zero undo spam while picking).
    writePreview(fg.data());
    img->waitForDone();

    m_restoreSel = true;
    m_selIsMask = false;
    m_dirty = false;
    m_ready = true;
    return true;
}

bool OkShopStrokeSession::startPreviewBuffer()
{
    KisNodeSP node = m_node.toStrongRef();
    if (!node || !node->paintDevice() || m_rect.isEmpty() || m_mask.empty()) {
        return false;
    }
    const size_t bpp = size_t(sampleBytes(m_depth)) * size_t(m_channels);
    std::vector<uint8_t> base(size_t(m_rect.width()) * size_t(m_rect.height()) * bpp);
    node->paintDevice()->readBytes(base.data(), m_rect.x(), m_rect.y(),
                                   m_rect.width(), m_rect.height());
    auto buf = std::make_unique<OkShopPreviewBuffer>();
    if (!buf->init(base, m_mask, m_rect.width(), m_rect.height(),
                   m_depth, m_channels, m_alphaPos)) {
        return false;
    }
    m_preview = std::move(buf);
    return true;
}

void OkShopStrokeSession::writePreview(const float *color)
{
    KisNodeSP node = m_node.toStrongRef();
    if (!node || !node->paintDevice() || !m_preview) return;
    const std::vector<uint8_t> &pixels = m_preview->render(color);
    node->paintDevice()->writeBytes(pixels.data(),
                                    m_rect.x(), m_rect.y(),
                                    m_rect.width(), m_rect.height());
    node->setDirty(m_rect);
}

void OkShopStrokeSession::recolor(const KoColor &fgColor)
{
    if (m_done || !m_ready) return;
    if (!extractNormalizedColor(fgColor, m_pendingColor)) return;
    m_hasPendingColor = true;
    m_dirty = true;
    if (!m_recolorTimer.isActive()) {
        m_recolorTimer.start(0);
    }
}

void OkShopStrokeSession::flushRecolor()
{
    if (m_done || !m_ready || !m_dirty || !m_hasPendingColor) return;
    m_dirty = false;
    if (!m_preview) {
        if (KisImageSP img = m_image.toStrongRef()) {
            img->waitForDone();
        }
        if (!startPreviewBuffer()) return;
    }
    writePreview(m_pendingColor.data());
}

void OkShopStrokeSession::commitPreview()
{
    KisImageSP img = m_image.toStrongRef();
    KisNodeSP node = m_node.toStrongRef();
    if (!img || !node || !node->paintDevice() || !m_preview || !m_vm || !m_vm->actionManager()) {
        return;
    }
    KisAction *fillAct = m_vm->actionManager()->actionByName(QStringLiteral("fill_selection_foreground_color"));
    if (!fillAct) return;

    // Wait for any pending recomposite of the preview, silently restore original
    // base pixels without marking dirty (screen keeps showing the preview),
    // then run ONE real undoable fill whose recomposite matches the preview.
    img->waitForDone();
    node->paintDevice()->writeBytes(m_preview->baseBytes.data(),
                                    m_rect.x(), m_rect.y(),
                                    m_rect.width(), m_rect.height());
    m_preview.reset();

    if (m_restoreSel && !m_selIsMask) {
        KisSelectionSP sel = new KisSelection(new KisDefaultBounds(img),
                                              toQShared(new KisImageResolutionProxy(img)));
        sel->pixelSelection()->writeBytes(m_mask.data(),
                                          m_rect.x(), m_rect.y(),
                                          m_rect.width(), m_rect.height());
        sel->updateProjection(m_rect);
        setGlobalSelection(sel);
    }
    fillAct->trigger();
    m_selIsMask = false;
}

void OkShopStrokeSession::finish()
{
    if (m_done) return;
    m_recolorTimer.stop();
    KisImageSP img = m_image.toStrongRef();
    if (m_ready && img) {
        flushRecolor();
        if (m_preview) {
            commitPreview();
        }
        img->waitForDone();
        if (m_restoreSel) {
            setGlobalSelection(m_prevSel);
        } else if (readBoolSetting(QStringLiteral("shop_deselect"), true)) {
            setGlobalSelection(KisSelectionSP());
        }
        img->waitForDone();
    }
    restoreAnts();
    m_done = true;
}
