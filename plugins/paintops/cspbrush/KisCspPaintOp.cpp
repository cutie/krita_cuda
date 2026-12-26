/*
 * SPDX-FileCopyrightText: 2026 Krita Contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "KisCspPaintOp.h"

#include <KisGlobalResourcesInterface.h>
#include <KisResourceTypes.h>
#include <KisResourcesInterface.h>
#include <KoColor.h>
#include <KoColorSpace.h>
#include <KoColorSpaceRegistry.h>
#include <KoCompositeOpRegistry.h>
#include <KoPattern.h>
#include <brushengine/kis_paint_information.h>
#include <brushengine/kis_paintop_settings.h>
#include <kis_brush.h>
#include <kis_fixed_paint_device.h>
#include <kis_image.h>
#include <kis_imagepipe_brush.h>
#include <kis_node.h>
#include <kis_paint_device.h>
#include <kis_painter.h>
#include <kis_random_accessor_ng.h>

#include <QColor>
#include <QtMath>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

constexpr int kRotBitLineDir = 0x10;
constexpr int kRotBitTiltDir = 0x20;
constexpr int kRotBitPenRot  = 0x40;
constexpr int kRotBitRandom  = 0x80;

inline float clamp01(float v)
{
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

inline float srgbToLinear(float c)
{
    return (c <= 0.04045f) ? (c / 12.92f) : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

inline float linearToSrgb(float c)
{
    c = clamp01(c);
    return (c <= 0.0031308f) ? (c * 12.92f) : (1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f);
}

// Björn Ottosson's OKLab perceptual color space for CSP v2+-style perceptual paint mixing
struct OkLab {
    float L, a, b;
};

inline OkLab srgbToOkLab(float r, float g, float b)
{
    const float lr = srgbToLinear(clamp01(r));
    const float lg = srgbToLinear(clamp01(g));
    const float lb = srgbToLinear(clamp01(b));

    const float l = std::cbrt(0.4122214708f * lr + 0.5363325363f * lg + 0.0514459929f * lb);
    const float m = std::cbrt(0.2119034982f * lr + 0.6806995451f * lg + 0.1073969566f * lb);
    const float s = std::cbrt(0.0883024619f * lr + 0.2817188376f * lg + 0.6299787005f * lb);

    return {
        0.2104542553f * l + 0.7936177850f * m - 0.0040720468f * s,
        1.9779984951f * l - 2.4285922050f * m + 0.4505937099f * s,
        0.0259040371f * l + 0.7827717662f * m - 0.8086757660f * s
    };
}

inline void okLabToSrgb(const OkLab &c, float &r, float &g, float &b)
{
    const float l_ = c.L + 0.3963377774f * c.a + 0.2158037573f * c.b;
    const float m_ = c.L - 0.1055613458f * c.a - 0.0638541728f * c.b;
    const float s_ = c.L - 0.0894841775f * c.a - 1.2914855480f * c.b;

    const float l = l_ * l_ * l_;
    const float m = m_ * m_ * m_;
    const float s = s_ * s_ * s_;

    const float lr = +4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s;
    const float lg = -1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s;
    const float lb = -0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s;

    r = linearToSrgb(lr);
    g = linearToSrgb(lg);
    b = linearToSrgb(lb);
}

inline void mixColors(float r1, float g1, float b1,
                      float r2, float g2, float b2,
                      float t, bool perceptual,
                      float &outR, float &outG, float &outB)
{
    t = clamp01(t);
    if (!perceptual) {
        outR = r1 * (1.0f - t) + r2 * t;
        outG = g1 * (1.0f - t) + g2 * t;
        outB = b1 * (1.0f - t) + b2 * t;
        return;
    }
    const OkLab c1 = srgbToOkLab(r1, g1, b1);
    const OkLab c2 = srgbToOkLab(r2, g2, b2);
    const OkLab m {
        c1.L * (1.0f - t) + c2.L * t,
        c1.a * (1.0f - t) + c2.a * t,
        c1.b * (1.0f - t) + c2.b * t
    };
    okLabToSrgb(m, outR, outG, outB);
}

inline float combineDualMask(float primaryA, float dualA, int mode)
{
    switch (mode) {
    case 1: // Subtract
        return clamp01(primaryA - dualA);
    case 2: // Darken / Min
        return qMin(primaryA, dualA);
    case 3: // Height
        return clamp01(primaryA * 2.0f * dualA - (1.0f - primaryA) * 0.25f);
    case 4: // Overlay
        return clamp01(primaryA < 0.5f ? (2.0f * primaryA * dualA)
                                       : (1.0f - 2.0f * (1.0f - primaryA) * (1.0f - dualA)));
    case 5: // Color Burn
        return clamp01(1.0f - (1.0f - primaryA) / qMax(0.05f, dualA));
    case 0: // Multiply (default)
    default:
        return clamp01(primaryA * dualA);
    }
}

} // namespace

KisCspPaintOp::KisCspPaintOp(const KisPaintOpSettingsSP settings,
                             KisPainter *painter,
                             KisNodeSP node,
                             KisImageSP image)
    : KisPaintOp(painter)
{
    Q_UNUSED(node);
    Q_UNUSED(image);

    m_data = KisCspBrushData::createDefault();
    if (settings) {
        m_data.read(settings.data());
        loadTipResources(settings);
        loadDualTipResources(settings);
        loadTextureResource(settings);
    }

    // Seed PRNG with painter/pointer entropy for organic per-stroke randomness
    m_rngState ^= reinterpret_cast<quintptr>(this) * 0xbf58476d1ce4e5b9ULL;
    m_rngState ^= quint64(qHash(m_data.tipFilename)) << 17;

    // Only set composite op directly when painting incrementally (direct on layer).
    // In Wash/indirect mode, KisPainterBasedStrokeStrategy configures COMPOSITE_ALPHA_DARKEN
    // on temporaryTarget and applies the brush's CompositeOp when merging to the layer.
    if (painter && painter->compositeOpId() != COMPOSITE_ALPHA_DARKEN) {
        if (m_data.eraserMode) {
            painter->setCompositeOpId(COMPOSITE_ERASE);
        } else if (!m_data.compositeOpId.isEmpty()) {
            painter->setCompositeOpId(m_data.compositeOpId);
        }
    }
}

KisCspPaintOp::~KisCspPaintOp()
{
    // Never paint pixels inside the destructor: KisPainterBasedStrokeStrategy closes
    // the undo transaction BEFORE deleting painters, so post-stroke effects run in
    // finishStroke() where Undo/Redo captures every modified pixel cleanly.
}

void KisCspPaintOp::finishStroke()
{
    if (m_strokeFinished) {
        return;
    }
    m_strokeFinished = true;

    if (m_data.taperOutEnabled && m_hasLastPaintInfo && m_strokeDistance > 2.0) {
        applyEndingTaper();
    }
    if (m_data.watercolorEdgeEnabled && !m_wcBounds.isEmpty()) {
        applyWatercolorEdge();
    }
}

double KisCspPaintOp::nextRand01()
{
    // xorshift64*
    quint64 x = m_rngState;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    m_rngState = x;
    return double((x * 2685821657736338717ULL) >> 11) * (1.0 / 9007199254740992.0);
}

void KisCspPaintOp::loadBrushTipsFromResource(const KisPaintOpSettingsSP &settings,
                                              const QString &filename,
                                              const QString &md5,
                                              QVector<CachedTip> &outTips)
{
    if (filename.isEmpty() && md5.isEmpty()) {
        return;
    }

    KisResourcesInterfaceSP resIf = settings->resourcesInterface();
    if (!resIf) {
        resIf = KisGlobalResourcesInterface::instance();
    }
    KisBrushSP brush = resIf->source<KisBrush>(ResourceType::Brushes).bestMatch(md5, filename, QString());
    if (!brush && resIf != KisGlobalResourcesInterface::instance()) {
        brush = KisGlobalResourcesInterface::instance()->source<KisBrush>(ResourceType::Brushes).bestMatch(
            md5, filename, QString());
    }
    if (!brush) {
        return;
    }

    auto ingestImage = [&](const QImage &src) {
        if (src.isNull()) {
            return;
        }
        QImage argb = src.format() == QImage::Format_ARGB32 ? src : src.convertToFormat(QImage::Format_ARGB32);
        const int w = argb.width();
        const int h = argb.height();
        if (w <= 0 || h <= 0) {
            return;
        }

        bool colorful = false;
        bool hasAlpha = false;
        for (int y = 0; y < h; ++y) {
            const QRgb *row = reinterpret_cast<const QRgb *>(argb.constScanLine(y));
            for (int x = 0; x < w; ++x) {
                const int a = qAlpha(row[x]);
                if (a < 250) {
                    hasAlpha = true;
                }
                if (a >= 16) {
                    const int r = qRed(row[x]);
                    const int g = qGreen(row[x]);
                    const int b = qBlue(row[x]);
                    if (qAbs(r - g) > 12 || qAbs(g - b) > 12 || qAbs(r - b) > 12) {
                        colorful = true;
                    }
                }
            }
        }

        CachedTip tip;
        tip.width = w;
        tip.height = h;
        tip.isColorful = colorful;
        const int n = w * h;
        tip.r.resize(n);
        tip.g.resize(n);
        tip.b.resize(n);
        tip.a.resize(n);

        for (int y = 0; y < h; ++y) {
            const QRgb *row = reinterpret_cast<const QRgb *>(argb.constScanLine(y));
            for (int x = 0; x < w; ++x) {
                const int idx = y * w + x;
                const float rf = qRed(row[x]) / 255.0f;
                const float gf = qGreen(row[x]) / 255.0f;
                const float bf = qBlue(row[x]) / 255.0f;
                const float af = qAlpha(row[x]) / 255.0f;
                if (colorful) {
                    tip.r[idx] = rf;
                    tip.g[idx] = gf;
                    tip.b[idx] = bf;
                    tip.a[idx] = af;
                } else {
                    const float lum = 0.299f * rf + 0.587f * gf + 0.114f * bf;
                    tip.r[idx] = lum;
                    tip.g[idx] = lum;
                    tip.b[idx] = lum;
                    tip.a[idx] = hasAlpha ? (m_data.dualColorTint ? af : clamp01((1.0f - lum) * af))
                                          : clamp01(1.0f - lum);
                }
            }
        }

        // Guard against purely white-on-alpha monochrome tips
        if (!colorful && hasAlpha && !m_data.dualColorTint) {
            float maxA = 0.0f;
            for (float v : tip.a) {
                maxA = qMax(maxA, v);
            }
            if (maxA < 0.05f) {
                for (int y = 0; y < h; ++y) {
                    const QRgb *row = reinterpret_cast<const QRgb *>(argb.constScanLine(y));
                    for (int x = 0; x < w; ++x) {
                        tip.a[y * w + x] = qAlpha(row[x]) / 255.0f;
                    }
                }
            }
        }

        outTips.append(tip);
    };

    KisImagePipeBrushSP pipe = brush.dynamicCast<KisImagePipeBrush>();
    if (pipe && !pipe->brushes().isEmpty()) {
        for (const KisGbrBrushSP &sub : pipe->brushes()) {
            if (sub) {
                ingestImage(sub->brushTipImage());
            }
        }
    } else {
        ingestImage(brush->brushTipImage());
    }
}

void KisCspPaintOp::loadTipResources(const KisPaintOpSettingsSP &settings)
{
    if (m_data.tipMode != 1) {
        return;
    }
    loadBrushTipsFromResource(settings, m_data.tipFilename, m_data.tipMd5, m_tips);
}

void KisCspPaintOp::loadDualTipResources(const KisPaintOpSettingsSP &settings)
{
    if (!m_data.dualEnabled || m_data.dualTipMode != 1) {
        return;
    }
    loadBrushTipsFromResource(settings, m_data.dualTipFilename, m_data.dualTipMd5, m_dualTips);
}

void KisCspPaintOp::loadTextureResource(const KisPaintOpSettingsSP &settings)
{
    if (!m_data.textureEnabled || (m_data.textureFilename.isEmpty() && m_data.textureMd5.isEmpty())) {
        return;
    }

    KisResourcesInterfaceSP resIf = settings->resourcesInterface();
    if (!resIf) {
        resIf = KisGlobalResourcesInterface::instance();
    }
    KoPatternSP pat = resIf->source<KoPattern>(ResourceType::Patterns).bestMatch(m_data.textureMd5, m_data.textureFilename, QString());
    if (!pat && resIf != KisGlobalResourcesInterface::instance()) {
        pat = KisGlobalResourcesInterface::instance()->source<KoPattern>(ResourceType::Patterns).bestMatch(
            m_data.textureMd5, m_data.textureFilename, QString());
    }
    if (!pat || pat->pattern().isNull()) {
        return;
    }

    QImage img = pat->pattern().convertToFormat(QImage::Format_ARGB32);
    m_texW = img.width();
    m_texH = img.height();
    m_texGray.resize(m_texW * m_texH);
    for (int y = 0; y < m_texH; ++y) {
        const QRgb *row = reinterpret_cast<const QRgb *>(img.constScanLine(y));
        for (int x = 0; x < m_texW; ++x) {
            const float lum = (0.299f * qRed(row[x]) + 0.587f * qGreen(row[x]) + 0.114f * qBlue(row[x])) / 255.0f;
            m_texGray[y * m_texW + x] = lum;
        }
    }
}

double KisCspPaintOp::computeRotationRad(const KisPaintInformation &info,
                                         int modeMask,
                                         double baseDeg,
                                         double randScale,
                                         double rand01) const
{
    double rad = qDegreesToRadians(baseDeg);
    if (modeMask & kRotBitLineDir) {
        rad += info.drawingAngle();
    }
    if (modeMask & kRotBitTiltDir) {
        rad += qDegreesToRadians(KisPaintInformation::tiltDirection(info, true));
    }
    if (modeMask & kRotBitPenRot) {
        rad += qDegreesToRadians(info.rotation());
    }
    if ((modeMask & kRotBitRandom) && randScale > 0.0) {
        const double span = 2.0 * M_PI * qBound(0.0, randScale / 100.0, 1.0);
        rad += (rand01 - 0.5) * span;
    }
    return rad;
}

double KisCspPaintOp::computeGapSpacing(const KisPaintInformation &info, double effectiveSize) const
{
    double ratio = 0.1;
    if (m_data.gapMode == 1) {
        ratio = 0.04; // Narrow
    } else if (m_data.gapMode == 2) {
        ratio = 0.08; // Normal
    } else if (m_data.gapMode == 3) {
        ratio = 0.22; // Wide
    } else {
        ratio = qBound(0.005, m_data.gapPercent / 100.0, 10.0);
    }
    if (m_data.gapDynamics.hasAnyEnabled()) {
        ratio *= qMax(0.1, m_data.gapDynamics.evaluate(info, 0.5));
    }
    return qMax(0.5, effectiveSize * ratio);
}

float KisCspPaintOp::sampleTexture(double canvasX,
                                   double canvasY,
                                   double dabLocalX,
                                   double dabLocalY,
                                   double texDensity) const
{
    if (!m_data.textureEnabled || m_texW <= 0 || m_texH <= 0 || texDensity <= 0.001) {
        return 1.0f;
    }

    const double sx = m_data.textureApplyPerDab ? dabLocalX : canvasX;
    const double sy = m_data.textureApplyPerDab ? dabLocalY : canvasY;
    const double invScale = 100.0 / qMax(1.0, m_data.textureScale);
    const double rotRad = qDegreesToRadians(-m_data.textureRotation);
    const double cosR = std::cos(rotRad);
    const double sinR = std::sin(rotRad);

    const double u = (sx * cosR - sy * sinR) * invScale;
    const double v = (sx * sinR + sy * cosR) * invScale;

    double fu = std::fmod(u, double(m_texW));
    if (fu < 0.0) fu += m_texW;
    double fv = std::fmod(v, double(m_texH));
    if (fv < 0.0) fv += m_texH;

    const int x0 = int(fu) % m_texW;
    const int y0 = int(fv) % m_texH;
    const int x1 = (x0 + 1) % m_texW;
    const int y1 = (y0 + 1) % m_texH;
    const float tx = float(fu - std::floor(fu));
    const float ty = float(fv - std::floor(fv));

    const float g00 = m_texGray[y0 * m_texW + x0];
    const float g10 = m_texGray[y0 * m_texW + x1];
    const float g01 = m_texGray[y1 * m_texW + x0];
    const float g11 = m_texGray[y1 * m_texW + x1];
    float t = (g00 * (1.0f - tx) + g10 * tx) * (1.0f - ty)
            + (g01 * (1.0f - tx) + g11 * tx) * ty;

    // CSP applies "Invert texture" to the raw paper texture BEFORE Brightness/Contrast,
    // and Brightness (-100..+100) shifts midtones by half-range so high positive brightness
    // combined with negative contrast (e.g. Wet blotting ink: +70 / -70, Brush pen: +50 / -50)
    // lifts the grain into light/subtle values instead of clipping the entire texture to 0.
    if (m_data.textureInvert) {
        t = 1.0f - t;
    }
    const float br = float(m_data.textureBrightness / 100.0) * 0.5f;
    const float ct = float(1.0 + m_data.textureContrast / 100.0);
    t = clamp01((t - 0.5f) * ct + 0.5f + br);
    if (m_data.textureStressDensity) {
        // CSP "Emphasize density": steeper S-curve concentrating grain contrast
        t = clamp01(t * t * (3.0f - 2.0f * t));
    }

    const float d = clamp01(float(texDensity));
    switch (m_data.textureMode) {
    case 1: // Subtract
        return clamp01(1.0f - (1.0f - t) * d);
    case 2: // Compare density (hard paper grain threshold)
        return (t >= (1.0f - d)) ? 1.0f : clamp01(t / qMax(0.01f, 1.0f - d)) * 0.25f;
    case 3: // Height
        return clamp01(t * 2.0f * d);
    case 4: // Overlay
        return clamp01((t < 0.5f ? 2.0f * t * d : 1.0f - 2.0f * (1.0f - t) * (1.0f - d)));
    case 5: // Color Burn
        return clamp01(1.0f - (1.0f - t) / qMax(0.05f, 1.0f - d * 0.85f));
    case 0: // Multiply (default)
    default:
        return clamp01(1.0f - d + d * t);
    }
}

void KisCspPaintOp::sampleCanvasColor(double cx,
                                      double cy,
                                      double radius,
                                      float &outR,
                                      float &outG,
                                      float &outB,
                                      float &outA) const
{
    outR = outG = outB = outA = 0.0f;
    if (!painter() || !painter()->device()) {
        return;
    }
    KisPaintDeviceSP dev = painter()->device();
    const KoColorSpace *cs = dev->colorSpace();
    const bool isRgb8 = (cs == KoColorSpaceRegistry::instance()->rgb8());
    const int r = qBound(1, qRound(radius * 0.6), 32);
    const int ix = qRound(cx);
    const int iy = qRound(cy);
    const int step = qMax(1, r / 3);

    KisRandomConstAccessorSP acc = dev->createRandomConstAccessorNG();
    double sumR = 0.0, sumG = 0.0, sumB = 0.0, sumA = 0.0;
    int count = 0;

    for (int dy = -r; dy <= r; dy += step) {
        for (int dx = -r; dx <= r; dx += step) {
            if (dx * dx + dy * dy > r * r) {
                continue;
            }
            acc->moveTo(ix + dx, iy + dy);
            if (isRgb8) {
                const quint8 *px = acc->oldRawData();
                const double a = px[3] * (1.0 / 255.0);
                sumB += (px[0] * (1.0 / 255.0)) * a;
                sumG += (px[1] * (1.0 / 255.0)) * a;
                sumR += (px[2] * (1.0 / 255.0)) * a;
                sumA += a;
            } else {
                QColor qc;
                cs->toQColor(acc->oldRawData(), &qc);
                const double a = qc.alphaF();
                sumR += qc.redF() * a;
                sumG += qc.greenF() * a;
                sumB += qc.blueF() * a;
                sumA += a;
            }
            count++;
        }
    }
    if (count > 0 && sumA > 1e-5) {
        outR = float(sumR / sumA);
        outG = float(sumG / sumA);
        outB = float(sumB / sumA);
        outA = float(sumA / count);
    }
}

void KisCspPaintOp::computeJitteredColor(float baseR,
                                         float baseG,
                                         float baseB,
                                         double hueJit,
                                         double satJit,
                                         double lumJit,
                                         double r1,
                                         double r2,
                                         double r3,
                                         float &outR,
                                         float &outG,
                                         float &outB) const
{
    if (hueJit <= 0.01 && satJit <= 0.01 && lumJit <= 0.01) {
        outR = baseR;
        outG = baseG;
        outB = baseB;
        return;
    }
    QColor qc = QColor::fromRgbF(clamp01(baseR), clamp01(baseG), clamp01(baseB));
    float h = 0.0f, s = 0.0f, l = 0.0f;
    qc.getHslF(&h, &s, &l);
    if (h < 0.0f) {
        h = 0.0f;
    }
    h = std::fmod(h + float((r1 * 2.0 - 1.0) * (hueJit / 360.0)) + 2.0f, 1.0f);
    s = clamp01(s + float((r2 * 2.0 - 1.0) * (satJit / 100.0)));
    l = clamp01(l + float((r3 * 2.0 - 1.0) * (lumJit / 100.0)));
    QColor out = QColor::fromHslF(h, s, l);
    outR = float(out.redF());
    outG = float(out.greenF());
    outB = float(out.blueF());
}

int KisCspPaintOp::pickNextTipIndex(int tipCount, int orderMode, int &lastIdx, double rand01)
{
    if (tipCount <= 1) {
        return 0;
    }
    int idx = 0;
    switch (orderMode) {
    case 1: // Reverse
        idx = (tipCount - 1) - (m_dabCounter % tipCount);
        break;
    case 2: // Random
        idx = qBound(0, int(rand01 * tipCount), tipCount - 1);
        break;
    case 3: // Random (no repeat)
        idx = qBound(0, int(rand01 * tipCount), tipCount - 1);
        if (idx == lastIdx) {
            idx = (idx + 1) % tipCount;
        }
        break;
    case 0: // Repeat
    default:
        idx = m_dabCounter % tipCount;
        break;
    }
    lastIdx = idx;
    return idx;
}

void KisCspPaintOp::recordStrokeAlpha(int x0, int y0, int w, int h, const float *alphaBuf)
{
    if (!m_data.watercolorEdgeEnabled || w <= 0 || h <= 0) {
        return;
    }
    const QRect dabRect(x0, y0, w, h);
    if (m_wcBounds.isEmpty()) {
        const int pad = qCeil(m_data.watercolorEdgeRadius + m_data.watercolorEdgeBlur) + 16;
        m_wcBounds = dabRect.adjusted(-pad, -pad, pad, pad);
        m_wcAlpha.fill(0.0f, m_wcBounds.width() * m_wcBounds.height());
    } else if (!m_wcBounds.contains(dabRect)) {
        const int pad = qCeil(m_data.watercolorEdgeRadius + m_data.watercolorEdgeBlur) + 32;
        const QRect grown = m_wcBounds.united(dabRect.adjusted(-pad, -pad, pad, pad));
        QVector<float> next(grown.width() * grown.height(), 0.0f);
        const int ox = m_wcBounds.x() - grown.x();
        const int oy = m_wcBounds.y() - grown.y();
        for (int y = 0; y < m_wcBounds.height(); ++y) {
            std::memcpy(next.data() + (y + oy) * grown.width() + ox,
                        m_wcAlpha.constData() + y * m_wcBounds.width(),
                        sizeof(float) * size_t(m_wcBounds.width()));
        }
        m_wcBounds = grown;
        m_wcAlpha = std::move(next);
    }

    const int ox = x0 - m_wcBounds.x();
    const int oy = y0 - m_wcBounds.y();
    const int gw = m_wcBounds.width();
    for (int y = 0; y < h; ++y) {
        float *dst = m_wcAlpha.data() + (oy + y) * gw + ox;
        const float *src = alphaBuf + y * w;
        for (int x = 0; x < w; ++x) {
            dst[x] = dst[x] + src[x] * (1.0f - dst[x]);
        }
    }
}

void KisCspPaintOp::stampSingleDab(double cx,
                                   double cy,
                                   double diameter,
                                   double ratio,
                                   double angleRad,
                                   double dabAlpha,
                                   double texDensity,
                                   const KisPaintInformation &info,
                                   float paintR,
                                   float paintG,
                                   float paintB,
                                   float bgR,
                                   float bgG,
                                   float bgB,
                                   int tipIdx,
                                   bool flipH,
                                   bool flipV)
{
    if (!painter() || diameter < 0.3 || dabAlpha <= 0.0005) {
        return;
    }

    const double halfD = diameter * 0.5;
    const double effRatio = qBound(0.02, ratio, 1.0);
    const double pad = (m_data.antiAlias >= 3) ? 3.5 : (m_data.antiAlias == 2 ? 2.5 : 1.5);
    const int x0 = int(std::floor(cx - halfD - pad));
    const int y0 = int(std::floor(cy - halfD - pad));
    const int x1 = int(std::ceil(cx + halfD + pad));
    const int y1 = int(std::ceil(cy + halfD + pad));
    const int w = x1 - x0;
    const int h = y1 - y0;
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) {
        return;
    }

    const KoColorSpace *rgb8 = KoColorSpaceRegistry::instance()->rgb8();
    KisFixedPaintDeviceSP dab = cachedDab(rgb8);
    dab->setRect(QRect(0, 0, w, h));
    dab->lazyGrowBufferWithoutInitialization();
    quint8 *dstData = dab->data();

    const bool needWcMask = m_data.watercolorEdgeEnabled;
    if (needWcMask) {
        m_dabAlphaScratch.resize(w * h);
    }

    const double cosA = std::cos(-angleRad);
    const double sinA = std::sin(-angleRad);
    const double invHalfD = 1.0 / qMax(0.25, halfD);
    const double invRatio = 1.0 / effRatio;

    const bool useMaterialTip = (m_data.tipMode == 1 && tipIdx >= 0 && tipIdx < m_tips.size());
    const CachedTip *tip = useMaterialTip ? &m_tips[tipIdx] : nullptr;

    // Dual Brush (2-Brush Shape) per-dab parameters
    const bool useDual = m_data.dualEnabled;
    const CachedTip *dualTip = nullptr;
    double dualInvHalfD = invHalfD;
    double dualInvRatio = 1.0;
    double dualCosA = 1.0;
    double dualSinA = 0.0;
    double dualInnerR = 0.9;
    float dualAlphaScale = 1.0f;
    if (useDual) {
        const double dSizeBase = m_data.dualSizeSync
            ? (diameter * (m_data.dualSize / qMax(1.0, m_data.brushSize)))
            : m_data.dualSize;
        const double dualD = qMax(0.5, dSizeBase * m_data.dualSizeDynamics.evaluate(info, nextRand01()));
        dualInvHalfD = 1.0 / qMax(0.25, dualD * 0.5);
        double dThick = m_data.dualThickness * m_data.dualThicknessDynamics.evaluate(info, nextRand01());
        double dRatio = dThick / 100.0;
        double dExtraRot = 0.0;
        if (dRatio > 1.0) {
            dRatio = 1.0 / dRatio;
            dExtraRot += M_PI_2;
        }
        dualInvRatio = 1.0 / qBound(0.02, dRatio, 1.0);
        const double dAngle = computeRotationRad(info,
                                                 m_data.dualAngleDynamicsMode,
                                                 m_data.dualAngle,
                                                 m_data.dualAngleRandomScale,
                                                 nextRand01()) + dExtraRot;
        dualCosA = std::cos(-dAngle);
        dualSinA = std::sin(-dAngle);
        dualAlphaScale = clamp01(float((m_data.dualDensity / 100.0) * m_data.dualDensityDynamics.evaluate(info, nextRand01())));
        const double dHard = qBound(0.0, m_data.dualHardness / 100.0, 1.0);
        dualInnerR = qBound(0.0, dHard - (1.25 * dualInvHalfD), 0.999);
        if (m_data.dualTipMode == 1 && !m_dualTips.isEmpty()) {
            const int dIdx = pickNextTipIndex(m_dualTips.size(), m_data.dualTipOrderMode, m_lastDualTipIdx, nextRand01());
            dualTip = &m_dualTips[dIdx];
        }
    }

    const double aaPx = (m_data.antiAlias == 0) ? 0.0
                      : (m_data.antiAlias == 1) ? 0.65
                      : (m_data.antiAlias == 2) ? 1.25
                      : 2.3;
    const double hardNorm = qBound(0.0, m_data.hardness / 100.0, 1.0);
    const double innerR = qBound(0.0, hardNorm - (aaPx * invHalfD), 0.999);

    for (int py = 0; py < h; ++py) {
        const double worldY = double(y0 + py) + 0.5;
        const double dy = worldY - cy;
        for (int px = 0; px < w; ++px) {
            const double worldX = double(x0 + px) + 0.5;
            const double dx = worldX - cx;

            const double rx = dx * cosA - dy * sinA;
            const double ry = dx * sinA + dy * cosA;
            const double lx = rx * invHalfD;
            const double ly = ry * invHalfD * invRatio;

            float outR = paintR;
            float outG = paintG;
            float outB = paintB;
            float maskA = 0.0f;

            if (tip) {
                double u = lx * 0.5 + 0.5;
                double v = ly * 0.5 + 0.5;
                if (flipH) u = 1.0 - u;
                if (flipV) v = 1.0 - v;
                if (u >= 0.0 && u < 1.0 && v >= 0.0 && v < 1.0) {
                    const double fx = u * double(tip->width - 1);
                    const double fy = v * double(tip->height - 1);
                    const int ix0 = qBound(0, int(fx), tip->width - 1);
                    const int iy0 = qBound(0, int(fy), tip->height - 1);
                    const int ix1 = qMin(ix0 + 1, tip->width - 1);
                    const int iy1 = qMin(iy0 + 1, tip->height - 1);
                    const float tx = float(fx - ix0);
                    const float ty = float(fy - iy0);

                    const int i00 = iy0 * tip->width + ix0;
                    const int i10 = iy0 * tip->width + ix1;
                    const int i01 = iy1 * tip->width + ix0;
                    const int i11 = iy1 * tip->width + ix1;

                    auto bilerp = [&](const QVector<float> &ch) -> float {
                        return (ch[i00] * (1.0f - tx) + ch[i10] * tx) * (1.0f - ty)
                             + (ch[i01] * (1.0f - tx) + ch[i11] * tx) * ty;
                    };

                    maskA = bilerp(tip->a);
                    if (m_data.antiAlias == 0) {
                        maskA = (maskA >= 0.5f) ? 1.0f : 0.0f;
                    }
                    if (tip->isColorful) {
                        outR = bilerp(tip->r);
                        outG = bilerp(tip->g);
                        outB = bilerp(tip->b);
                    } else if (m_data.dualColorTint) {
                        const float lum = bilerp(tip->r);
                        outR = paintR * (1.0f - lum) + bgR * lum;
                        outG = paintG * (1.0f - lum) + bgG * lum;
                        outB = paintB * (1.0f - lum) + bgB * lum;
                    }
                }
            } else {
                const double dist = std::sqrt(lx * lx + ly * ly);
                if (dist <= 1.0) {
                    if (m_data.antiAlias == 0 && hardNorm >= 0.99) {
                        maskA = 1.0f;
                    } else if (dist <= innerR) {
                        maskA = 1.0f;
                    } else {
                        const double t = qBound(0.0, (dist - innerR) / qMax(1e-4, 1.0 - innerR), 1.0);
                        const double s = 1.0 - t;
                        maskA = float(s * s * (3.0 - 2.0 * s));
                    }
                }
            }

            if (maskA > 0.0005f && useDual) {
                const double drx = dx * dualCosA - dy * dualSinA;
                const double dry = dx * dualSinA + dy * dualCosA;
                const double dlx = drx * dualInvHalfD;
                const double dly = dry * dualInvHalfD * dualInvRatio;
                float dualA = 0.0f;
                if (dualTip) {
                    const double du = dlx * 0.5 + 0.5;
                    const double dv = dly * 0.5 + 0.5;
                    if (du >= 0.0 && du < 1.0 && dv >= 0.0 && dv < 1.0) {
                        const double fx = du * double(dualTip->width - 1);
                        const double fy = dv * double(dualTip->height - 1);
                        const int ix0 = qBound(0, int(fx), dualTip->width - 1);
                        const int iy0 = qBound(0, int(fy), dualTip->height - 1);
                        const int ix1 = qMin(ix0 + 1, dualTip->width - 1);
                        const int iy1 = qMin(iy0 + 1, dualTip->height - 1);
                        const float tx = float(fx - ix0);
                        const float ty = float(fy - iy0);
                        const int i00 = iy0 * dualTip->width + ix0;
                        const int i10 = iy0 * dualTip->width + ix1;
                        const int i01 = iy1 * dualTip->width + ix0;
                        const int i11 = iy1 * dualTip->width + ix1;
                        dualA = (dualTip->a[i00] * (1.0f - tx) + dualTip->a[i10] * tx) * (1.0f - ty)
                              + (dualTip->a[i01] * (1.0f - tx) + dualTip->a[i11] * tx) * ty;
                    }
                } else {
                    const double dDist = std::sqrt(dlx * dlx + dly * dly);
                    if (dDist <= 1.0) {
                        if (dDist <= dualInnerR) {
                            dualA = 1.0f;
                        } else {
                            const double t = qBound(0.0, (dDist - dualInnerR) / qMax(1e-4, 1.0 - dualInnerR), 1.0);
                            const double s = 1.0 - t;
                            dualA = float(s * s * (3.0 - 2.0 * s));
                        }
                    }
                }
                dualA *= dualAlphaScale;
                maskA = combineDualMask(maskA, dualA, m_data.dualCombineMode);
            }

            if (maskA > 0.0005f && m_data.textureEnabled) {
                maskA *= sampleTexture(worldX, worldY, rx, ry, texDensity);
            }

            const float finalA = clamp01(maskA * float(dabAlpha));
            const int pixIdx = py * w + px;
            if (needWcMask) {
                m_dabAlphaScratch[pixIdx] = finalA;
            }

            // KoColorSpace rgb8 is BGRA byte order in Pigment (B, G, R, A)
            quint8 *pxOut = dstData + pixIdx * 4;
            pxOut[0] = static_cast<quint8>(qRound(clamp01(outB) * 255.0f));
            pxOut[1] = static_cast<quint8>(qRound(clamp01(outG) * 255.0f));
            pxOut[2] = static_cast<quint8>(qRound(clamp01(outR) * 255.0f));
            pxOut[3] = static_cast<quint8>(qRound(finalA * 255.0f));
        }
    }

    if (needWcMask) {
        recordStrokeAlpha(x0, y0, w, h, m_dabAlphaScratch.constData());
    }

    painter()->bltFixed(x0, y0, dab, 0, 0, w, h);
    painter()->renderMirrorMaskSafe(QRect(x0, y0, w, h), dab, !painter()->hasMirroring());
}

void KisCspPaintOp::paintRibbonSegment(const KisPaintInformation &pi1, const KisPaintInformation &pi2)
{
    if (!painter() || m_tips.isEmpty()) {
        return;
    }

    const QPointF p1 = pi1.pos();
    const QPointF p2 = pi2.pos();
    const QPointF delta = p2 - p1;
    const double segLen = std::hypot(delta.x(), delta.y());
    if (segLen < 0.25) {
        return;
    }

    const double tx = delta.x() / segLen;
    const double ty = delta.y() / segLen;
    const double nx = -ty;
    const double ny = tx;

    const double size1 = qMax(1.0, m_data.brushSize * m_data.sizeDynamics.evaluate(pi1, 0.5));
    const double size2 = qMax(1.0, m_data.brushSize * m_data.sizeDynamics.evaluate(pi2, 0.5));
    const double maxHalfW = qMax(size1, size2) * 0.5 + 2.0;

    const int x0 = int(std::floor(qMin(p1.x(), p2.x()) - maxHalfW));
    const int y0 = int(std::floor(qMin(p1.y(), p2.y()) - maxHalfW));
    const int x1 = int(std::ceil(qMax(p1.x(), p2.x()) + maxHalfW));
    const int y1 = int(std::ceil(qMax(p1.y(), p2.y()) + maxHalfW));
    const int w = x1 - x0;
    const int h = y1 - y0;
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) {
        return;
    }

    const double op1 = qBound(0.01, (m_data.opacity / 100.0) * m_data.opacityDynamics.evaluate(pi1, 0.5), 1.0);
    const double dens1 = qBound(0.01, (m_data.brushDensity / 100.0) * m_data.brushDensityDynamics.evaluate(pi1, 0.5), 1.0);
    const float baseAlpha = float(op1 * dens1);
    const double texDensity = (m_data.textureDensity / 100.0) * m_data.textureDensityDynamics.evaluate(pi1, 0.5);

    const CachedTip &refTip = m_tips.first();
    const double aspect = double(refTip.width) / qMax(1.0, double(refTip.height));
    const double tileLen = qMax(2.0, ((size1 + size2) * 0.5) * aspect);

    const KoColorSpace *rgb8 = KoColorSpaceRegistry::instance()->rgb8();
    KisFixedPaintDeviceSP dab = cachedDab(rgb8);
    dab->setRect(QRect(0, 0, w, h));
    dab->lazyGrowBufferWithoutInitialization();
    quint8 *dstData = dab->data();

    if (m_data.watercolorEdgeEnabled) {
        m_dabAlphaScratch.resize(w * h);
    }

    const int tipCount = m_tips.size();

    for (int py = 0; py < h; ++py) {
        const double worldY = double(y0 + py) + 0.5;
        for (int px = 0; px < w; ++px) {
            const double worldX = double(x0 + px) + 0.5;
            const double rx = worldX - p1.x();
            const double ry = worldY - p1.y();
            const double along = rx * tx + ry * ty;
            const double perp = rx * nx + ry * ny;

            float outR = m_strokeFgR;
            float outG = m_strokeFgG;
            float outB = m_strokeFgB;
            float finalA = 0.0f;

            if (along >= 0.0 && along <= segLen) {
                const double frac = along / segLen;
                const double halfW = (size1 * (1.0 - frac) + size2 * frac) * 0.5;
                if (std::abs(perp) <= halfW && halfW > 0.25) {
                    const double totalTiles = (m_ribbonArc + along) / tileLen;
                    const int tileIdx = qMax(0, int(std::floor(totalTiles)));
                    const int tipSlot = (m_data.tipOrderMode == 1)
                        ? ((tipCount - 1) - (tileIdx % tipCount))
                        : (tileIdx % tipCount);
                    const CachedTip &tip = m_tips[tipSlot];

                    const double u = totalTiles - std::floor(totalTiles);
                    const double v = (perp / halfW) * 0.5 + 0.5;

                    const double fx = clamp01(float(u)) * double(tip.width - 1);
                    const double fy = clamp01(float(v)) * double(tip.height - 1);
                    const int ix0 = qBound(0, int(fx), tip.width - 1);
                    const int iy0 = qBound(0, int(fy), tip.height - 1);
                    const int ix1 = qMin(ix0 + 1, tip.width - 1);
                    const int iy1 = qMin(iy0 + 1, tip.height - 1);
                    const float fxFrac = float(fx - ix0);
                    const float fyFrac = float(fy - iy0);

                    const int i00 = iy0 * tip.width + ix0;
                    const int i10 = iy0 * tip.width + ix1;
                    const int i01 = iy1 * tip.width + ix0;
                    const int i11 = iy1 * tip.width + ix1;

                    auto bilerp = [&](const QVector<float> &ch) -> float {
                        return (ch[i00] * (1.0f - fxFrac) + ch[i10] * fxFrac) * (1.0f - fyFrac)
                             + (ch[i01] * (1.0f - fxFrac) + ch[i11] * fxFrac) * fyFrac;
                    };

                    float maskA = bilerp(tip.a);
                    if (tip.isColorful) {
                        outR = bilerp(tip.r);
                        outG = bilerp(tip.g);
                        outB = bilerp(tip.b);
                    } else if (m_data.dualColorTint) {
                        const float lum = bilerp(tip.r);
                        outR = m_strokeFgR * (1.0f - lum) + m_strokeBgR * lum;
                        outG = m_strokeFgG * (1.0f - lum) + m_strokeBgG * lum;
                        outB = m_strokeFgB * (1.0f - lum) + m_strokeBgB * lum;
                    }
                    if (maskA > 0.0005f && m_data.textureEnabled) {
                        maskA *= sampleTexture(worldX, worldY, along, perp, texDensity);
                    }
                    finalA = clamp01(maskA * baseAlpha);
                }
            }

            const int pixIdx = py * w + px;
            if (m_data.watercolorEdgeEnabled) {
                m_dabAlphaScratch[pixIdx] = finalA;
            }
            quint8 *pxOut = dstData + pixIdx * 4;
            pxOut[0] = static_cast<quint8>(qRound(clamp01(outB) * 255.0f));
            pxOut[1] = static_cast<quint8>(qRound(clamp01(outG) * 255.0f));
            pxOut[2] = static_cast<quint8>(qRound(clamp01(outR) * 255.0f));
            pxOut[3] = static_cast<quint8>(qRound(finalA * 255.0f));
        }
    }

    if (m_data.watercolorEdgeEnabled) {
        recordStrokeAlpha(x0, y0, w, h, m_dabAlphaScratch.constData());
    }

    painter()->bltFixed(x0, y0, dab, 0, 0, w, h);
    painter()->renderMirrorMaskSafe(QRect(x0, y0, w, h), dab, !painter()->hasMirroring());
    m_ribbonArc += segLen;
    m_strokeDistance += segLen;
}

void KisCspPaintOp::paintLine(const KisPaintInformation &pi1,
                              const KisPaintInformation &pi2,
                              KisDistanceInformation *currentDistance)
{
    if (!m_strokeColorInitialized && painter()) {
        QColor fg = painter()->paintColor().toQColor();
        QColor bg = painter()->backgroundColor().toQColor();
        m_strokeFgR = float(fg.redF());
        m_strokeFgG = float(fg.greenF());
        m_strokeFgB = float(fg.blueF());
        m_strokeBgR = float(bg.redF());
        m_strokeBgG = float(bg.greenF());
        m_strokeBgB = float(bg.blueF());
        if (m_data.jitterPerStrokeEnabled) {
            computeJitteredColor(m_strokeFgR, m_strokeFgG, m_strokeFgB,
                                 m_data.strokeHueJitter, m_data.strokeSatJitter, m_data.strokeLumJitter,
                                 nextRand01(), nextRand01(), nextRand01(),
                                 m_strokeFgR, m_strokeFgG, m_strokeFgB);
        }
        m_strokeColorInitialized = true;
    }

    if (m_data.ribbonEnabled && m_data.tipMode == 1 && !m_tips.isEmpty() && !m_data.sprayEnabled) {
        paintRibbonSegment(pi1, pi2);
        return;
    }

    KisPaintOp::paintLine(pi1, pi2, currentDistance);
}

KisSpacingInformation KisCspPaintOp::paintAt(const KisPaintInformation &info)
{
    if (!painter()) {
        return KisSpacingInformation(1.0);
    }

    if (!m_strokeColorInitialized) {
        QColor fg = painter()->paintColor().toQColor();
        QColor bg = painter()->backgroundColor().toQColor();
        m_strokeFgR = float(fg.redF());
        m_strokeFgG = float(fg.greenF());
        m_strokeFgB = float(fg.blueF());
        m_strokeBgR = float(bg.redF());
        m_strokeBgG = float(bg.greenF());
        m_strokeBgB = float(bg.blueF());
        if (m_data.jitterPerStrokeEnabled) {
            computeJitteredColor(m_strokeFgR, m_strokeFgG, m_strokeFgB,
                                 m_data.strokeHueJitter, m_data.strokeSatJitter, m_data.strokeLumJitter,
                                 nextRand01(), nextRand01(), nextRand01(),
                                 m_strokeFgR, m_strokeFgG, m_strokeFgB);
        }
        m_strokeColorInitialized = true;
    }

    if (!m_hasStrokeStart) {
        m_hasStrokeStart = true;
        m_lastPos = info.pos();
    } else {
        const QPointF d = info.pos() - m_lastPos;
        const double stepDist = std::hypot(d.x(), d.y());
        if (stepDist > 0.5) {
            m_lastDir = QPointF(d.x() / stepDist, d.y() / stepDist);
        }
        m_strokeDistance += stepDist;
        m_lastPos = info.pos();
    }

    // Starting Taper multiplier
    double taperMult = 1.0;
    if (m_data.taperInEnabled && m_strokeDistance < m_data.taperInLength) {
        const double t = qBound(0.0, m_strokeDistance / qMax(1.0, m_data.taperInLength), 1.0);
        const double minF = qBound(0.0, m_data.taperMinPercent / 100.0, 1.0);
        taperMult = minF + (1.0 - minF) * t;
    }

    const double sizeDyn = m_data.sizeDynamics.evaluate(info, nextRand01());
    double diameter = qMax(0.5, m_data.brushSize * sizeDyn);
    if (m_data.taperInEnabled && m_data.taperAffectsSize) {
        diameter = qMax(0.5, diameter * taperMult);
    }

    const double spacingPx = computeGapSpacing(info, diameter);
    const double opDyn = m_data.opacityDynamics.evaluate(info, nextRand01());
    const double densDyn = m_data.brushDensityDynamics.evaluate(info, nextRand01());
    double dabAlpha = qBound(0.0, (m_data.opacity / 100.0) * opDyn * (m_data.brushDensity / 100.0) * densDyn, 1.0);
    if (m_data.adjustDensityByGap && diameter > 1.0) {
        // CSP "Adjust brush density by gap": normalize overlapping density against 10% reference gap
        const double gapRatio = qBound(0.01, spacingPx / diameter, 1.0);
        dabAlpha = qBound(0.0, 1.0 - std::pow(1.0 - dabAlpha, gapRatio / 0.1), 1.0);
    }
    if (m_data.taperInEnabled && m_data.taperAffectsDensity) {
        dabAlpha *= taperMult;
    }

    double thick = m_data.thickness * m_data.thicknessDynamics.evaluate(info, nextRand01());
    double ratio = thick / 100.0;
    double extraRot = 0.0;
    if (ratio > 1.0) {
        ratio = 1.0 / ratio;
        extraRot += M_PI_2;
    }
    if (!m_data.verticalThickness && ratio < 0.999) {
        extraRot += M_PI_2;
    }
    ratio = qBound(0.02, ratio, 1.0);

    const double texDensity = (m_data.textureDensity / 100.0) * m_data.textureDensityDynamics.evaluate(info, nextRand01());

    float paintR = m_strokeFgR;
    float paintG = m_strokeFgG;
    float paintB = m_strokeFgB;

    // CSP "Mix with sub color" (per-dab FG/BG blend with optional dynamics)
    if (m_data.jitterPerTipEnabled && m_data.subColorMix > 0.01) {
        const float subT = clamp01(float((m_data.subColorMix / 100.0) * m_data.subColorMixDynamics.evaluate(info, nextRand01())));
        mixColors(paintR, paintG, paintB, m_strokeBgR, m_strokeBgG, m_strokeBgB,
                  subT, m_data.perceptualMixing, paintR, paintG, paintB);
    }

    if (m_data.colorMixEnabled && !m_data.eraserMode) {
        float cR = 0.0f, cG = 0.0f, cB = 0.0f, cA = 0.0f;
        sampleCanvasColor(info.pos().x(), info.pos().y(), diameter * 0.5, cR, cG, cB, cA);

        const float amt = float(qBound(0.0, (m_data.amountOfPaint / 100.0) * m_data.amountOfPaintDynamics.evaluate(info, nextRand01()), 1.0));
        const float paintDens = float(qBound(0.02, (m_data.densityOfPaint / 100.0) * m_data.densityOfPaintDynamics.evaluate(info, nextRand01()), 1.0));
        const float stretch = float(qBound(0.0, m_data.colorStretch / 100.0, 0.98));

        if (!m_carryInitialized) {
            if (m_data.colorMixMode == 2 && cA > 0.01f) {
                m_carryR = cR; m_carryG = cG; m_carryB = cB; m_carryA = cA;
            } else if (cA > 0.01f) {
                mixColors(cR, cG, cB, paintR, paintG, paintB, amt, m_data.perceptualMixing, m_carryR, m_carryG, m_carryB);
                m_carryA = qMax(cA, amt);
            } else {
                m_carryR = paintR; m_carryG = paintG; m_carryB = paintB; m_carryA = (m_data.colorMixMode == 2 ? 0.0f : 1.0f);
            }
            m_carryInitialized = true;
        } else {
            if (cA > 0.01f) {
                const float pickupRate = (1.0f - stretch) * 0.65f + 0.05f;
                mixColors(m_carryR, m_carryG, m_carryB, cR, cG, cB, pickupRate, m_data.perceptualMixing, m_carryR, m_carryG, m_carryB);
                m_carryA = m_carryA * stretch + cA * (1.0f - stretch);
            }
            if (m_data.colorMixMode != 2 && amt > 0.001f) {
                const float fgWeight = (m_data.colorMixMode == 1) ? amt * 0.45f : amt * 0.7f;
                mixColors(m_carryR, m_carryG, m_carryB, paintR, paintG, paintB, fgWeight, m_data.perceptualMixing, m_carryR, m_carryG, m_carryB);
                m_carryA = qMax(m_carryA, amt);
            }
        }

        paintR = m_carryR;
        paintG = m_carryG;
        paintB = m_carryB;
        dabAlpha *= double(paintDens) * double(m_data.colorMixMode == 2 ? m_carryA : qMax(0.15f, m_carryA));
    }

    auto resolveFlip = [&](int mode) -> bool {
        if (mode == 1) return true;
        if (mode == 2) return nextRand01() >= 0.5;
        if (mode == 3) return (m_dabCounter & 1) != 0;
        return false;
    };

    const double effHueJit = m_data.tipHueJitter * m_data.tipHueDynamics.evaluate(info, nextRand01());
    const double effSatJit = m_data.tipSatJitter * m_data.tipSatDynamics.evaluate(info, nextRand01());
    const double effLumJit = m_data.tipLumJitter * m_data.tipLumDynamics.evaluate(info, nextRand01());

    if (m_data.sprayEnabled) {
        const double sprayR = diameter * 0.5;
        const int count = qMax(1, qRound(m_data.sprayParticleDensity * m_data.sprayParticleDensityDynamics.evaluate(info, nextRand01())));
        const double pSizeBase = qMax(0.5, m_data.sprayParticleSize * m_data.sprayParticleSizeDynamics.evaluate(info, nextRand01()));
        const double biasExp = std::pow(2.0, -m_data.sprayDeviation / 50.0) * 0.5;

        for (int p = 0; p < count; ++p) {
            const double theta = nextRand01() * 2.0 * M_PI;
            const double radFrac = std::pow(qMax(1e-6, nextRand01()), biasExp);
            const double px = info.pos().x() + std::cos(theta) * sprayR * radFrac;
            const double py = info.pos().y() + std::sin(theta) * sprayR * radFrac;

            float jr = paintR, jg = paintG, jb = paintB;
            if (m_data.jitterPerTipEnabled) {
                computeJitteredColor(paintR, paintG, paintB,
                                     effHueJit, effSatJit, effLumJit,
                                     nextRand01(), nextRand01(), nextRand01(),
                                     jr, jg, jb);
            }

            const double rot = computeRotationRad(info,
                                                  m_data.sprayAngleDynamicsMode,
                                                  m_data.sprayAngle,
                                                  m_data.sprayAngleRandomScale,
                                                  nextRand01()) + extraRot;
            const int tipIdx = pickNextTipIndex(m_tips.size(), m_data.tipOrderMode, m_lastTipIdx, nextRand01());
            stampSingleDab(px, py, pSizeBase, ratio, rot, dabAlpha, texDensity, info,
                           jr, jg, jb, m_strokeBgR, m_strokeBgG, m_strokeBgB,
                           tipIdx, resolveFlip(m_data.flipHorizontal), resolveFlip(m_data.flipVertical));
            m_dabCounter++;
        }
    } else {
        float jr = paintR, jg = paintG, jb = paintB;
        if (m_data.jitterPerTipEnabled) {
            computeJitteredColor(paintR, paintG, paintB,
                                 effHueJit, effSatJit, effLumJit,
                                 nextRand01(), nextRand01(), nextRand01(),
                                 jr, jg, jb);
        }

        const double rot = computeRotationRad(info,
                                              m_data.angleDynamicsMode,
                                              m_data.angle,
                                              m_data.angleRandomScale,
                                              nextRand01()) + extraRot;
        const int tipIdx = pickNextTipIndex(m_tips.size(), m_data.tipOrderMode, m_lastTipIdx, nextRand01());
        stampSingleDab(info.pos().x(), info.pos().y(), diameter, ratio, rot, dabAlpha, texDensity, info,
                       jr, jg, jb, m_strokeBgR, m_strokeBgG, m_strokeBgB,
                       tipIdx, resolveFlip(m_data.flipHorizontal), resolveFlip(m_data.flipVertical));

        m_lastDiameter = diameter;
        m_lastDabAlpha = dabAlpha;
        m_lastRatio = ratio;
        m_lastAngleRad = rot;
        m_lastTexDensity = texDensity;
        m_hasLastPaintInfo = true;
        m_dabCounter++;
    }

    return KisSpacingInformation(spacingPx);
}

KisSpacingInformation KisCspPaintOp::updateSpacingImpl(const KisPaintInformation &info) const
{
    const double sz = qMax(0.5, m_data.brushSize * m_data.sizeDynamics.evaluate(info, 0.5));
    return KisSpacingInformation(computeGapSpacing(info, sz));
}

KisTimingInformation KisCspPaintOp::updateTimingImpl(const KisPaintInformation &info) const
{
    Q_UNUSED(info);
    if (m_data.continuousSpray) {
        return KisTimingInformation(30.0);
    }
    return KisTimingInformation();
}

void KisCspPaintOp::applyEndingTaper()
{
    if (!painter() || m_data.sprayEnabled || m_data.ribbonEnabled) {
        return;
    }
    const double tailLen = qMin(m_data.taperOutLength, m_strokeDistance * 0.6);
    if (tailLen < 2.0) {
        return;
    }

    const double step = qMax(1.0, m_lastDiameter * 0.12);
    const int steps = qBound(2, int(tailLen / step), 120);
    const double minF = qBound(0.0, m_data.taperMinPercent / 100.0, 1.0);
    const KisPaintInformation dummyInfo(m_lastPos, 0.5);

    for (int i = 1; i <= steps; ++i) {
        const double t = double(i) / double(steps);
        const double mult = 1.0 - (1.0 - minF) * t;
        const double dist = tailLen * t;
        const double px = m_lastPos.x() + m_lastDir.x() * dist;
        const double py = m_lastPos.y() + m_lastDir.y() * dist;
        const double d = m_data.taperAffectsSize ? qMax(0.5, m_lastDiameter * mult) : m_lastDiameter;
        const double a = m_data.taperAffectsDensity ? (m_lastDabAlpha * mult) : m_lastDabAlpha;
        stampSingleDab(px, py, d, m_lastRatio, m_lastAngleRad, a, m_lastTexDensity, dummyInfo,
                       m_strokeFgR, m_strokeFgG, m_strokeFgB,
                       m_strokeBgR, m_strokeBgG, m_strokeBgB,
                       m_lastTipIdx >= 0 ? m_lastTipIdx : 0, false, false);
    }
}

void KisCspPaintOp::applyWatercolorEdge()
{
    if (!painter() || !painter()->device() || m_wcBounds.isEmpty()) {
        return;
    }

    const int gw = m_wcBounds.width();
    const int gh = m_wcBounds.height();
    if (gw <= 2 || gh <= 2 || gw * gh > 16 * 1024 * 1024) {
        return;
    }

    const int rad = qBound(1, qRound(m_data.watercolorEdgeRadius), 24);
    const float alphaPower = clamp01(float(m_data.watercolorEdgeAlpha / 100.0));
    const float darkPower = clamp01(float(m_data.watercolorEdgeDarkness / 100.0));
    if (alphaPower <= 0.001f && darkPower <= 0.001f) {
        return;
    }

    // Separable morphological erosion of stroke alpha to locate the inner boundary band
    QVector<float> minH(gw * gh, 1.0f);
    for (int y = 0; y < gh; ++y) {
        const float *row = m_wcAlpha.constData() + y * gw;
        float *out = minH.data() + y * gw;
        for (int x = 0; x < gw; ++x) {
            float m = 1.0f;
            const int xStart = qMax(0, x - rad);
            const int xEnd = qMin(gw - 1, x + rad);
            for (int k = xStart; k <= xEnd; ++k) {
                if (row[k] < m) m = row[k];
            }
            out[x] = m;
        }
    }

    QVector<float> edge(gw * gh, 0.0f);
    for (int y = 0; y < gh; ++y) {
        const int yStart = qMax(0, y - rad);
        const int yEnd = qMin(gh - 1, y + rad);
        for (int x = 0; x < gw; ++x) {
            float m = 1.0f;
            for (int k = yStart; k <= yEnd; ++k) {
                const float v = minH[k * gw + x];
                if (v < m) m = v;
            }
            const float a = m_wcAlpha[y * gw + x];
            edge[y * gw + x] = clamp01((a - m) * 1.4f);
        }
    }

    const int blurRad = qBound(0, qRound(m_data.watercolorEdgeBlur), 12);
    if (blurRad > 0) {
        QVector<float> tmp(gw * gh, 0.0f);
        for (int y = 0; y < gh; ++y) {
            for (int x = 0; x < gw; ++x) {
                float sum = 0.0f;
                int cnt = 0;
                for (int k = qMax(0, x - blurRad); k <= qMin(gw - 1, x + blurRad); ++k) {
                    sum += edge[y * gw + k];
                    cnt++;
                }
                tmp[y * gw + x] = sum / float(cnt);
            }
        }
        for (int y = 0; y < gh; ++y) {
            for (int x = 0; x < gw; ++x) {
                float sum = 0.0f;
                int cnt = 0;
                for (int k = qMax(0, y - blurRad); k <= qMin(gh - 1, y + blurRad); ++k) {
                    sum += tmp[k * gw + x];
                    cnt++;
                }
                edge[y * gw + x] = sum / float(cnt);
            }
        }
    }

    KisPaintDeviceSP dev = painter()->device();
    const KoColorSpace *cs = dev->colorSpace();
    const bool isRgb8 = (cs == KoColorSpaceRegistry::instance()->rgb8());
    KisRandomAccessorSP acc = dev->createRandomAccessorNG();
    const int ox = m_wcBounds.x();
    const int oy = m_wcBounds.y();
    bool modified = false;

    for (int y = 0; y < gh; ++y) {
        for (int x = 0; x < gw; ++x) {
            const float e = edge[y * gw + x];
            if (e <= 0.01f) {
                continue;
            }
            acc->moveTo(ox + x, oy + y);
            const float darken = 1.0f - clamp01(e * darkPower * 0.65f);
            if (isRgb8) {
                quint8 *px = acc->rawData();
                if (px[3] <= 1) {
                    continue;
                }
                const float a = px[3] * (1.0f / 255.0f);
                const float newA = clamp01(a + (1.0f - a) * e * alphaPower * 0.65f);
                px[0] = static_cast<quint8>(qRound(px[0] * darken));
                px[1] = static_cast<quint8>(qRound(px[1] * darken));
                px[2] = static_cast<quint8>(qRound(px[2] * darken));
                px[3] = static_cast<quint8>(qRound(newA * 255.0f));
                modified = true;
            } else {
                QColor qc;
                cs->toQColor(acc->rawData(), &qc);
                const float a = float(qc.alphaF());
                if (a <= 0.005f) {
                    continue;
                }
                const float newR = clamp01(float(qc.redF()) * darken);
                const float newG = clamp01(float(qc.greenF()) * darken);
                const float newB = clamp01(float(qc.blueF()) * darken);
                const float newA = clamp01(a + (1.0f - a) * e * alphaPower * 0.65f);
                QColor out = QColor::fromRgbF(newR, newG, newB, newA);
                cs->fromQColor(out, acc->rawData());
                modified = true;
            }
        }
    }

    if (modified) {
        painter()->addDirtyRect(m_wcBounds);
    }
}
