/*
 * SPDX-FileCopyrightText: 2026 Krita Contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "KisSutToKritaConverter.h"

#include <KisBrushModel.h>
#include <KisCompositeOpOptionData.h>
#include <KisCurveOptionData.h>
#include <KisEmbeddedTextureData.h>
#include <KisGlobalResourcesInterface.h>
#include <KisKritaSensorPack.h>
#include <KisMaskingBrushOptionProperties.h>
#include <KisMirrorOptionData.h>
#include <KisPaintingModeOptionData.h>
#include <KisScatterOptionData.h>
#include <KisSharpnessOptionData.h>
#include <KisSizeOptionData.h>
#include <KisSpacingOptionData.h>
#include <KisStandardOptionData.h>
#include <KisTextureOptionData.h>
#include <KisResourceStorage.h>
#include <KisResourceTypes.h>
#include <KisTag.h>
#include <KoColorSpaceRegistry.h>
#include <KoCompositeOpRegistry.h>
#include <KoResourceBundle.h>
#include <KoStore.h>
#include <kis_imagepipe_brush.h>
#include <kis_paint_device.h>
#include <kis_paintop_registry.h>
#include <kis_paintop_settings.h>
#include <kis_png_brush.h>
#include <kis_predefined_brush_factory.h>

#include <QBuffer>
#include <QCryptographicHash>
#include <QDate>
#include <QFont>
#include <QHash>
#include <QLocale>
#include <QPainter>
#include <QRegularExpression>
#include <QSet>
#include <QtMath>

#include <algorithm>

namespace {

constexpr int kRotationBitLineDirection = 0x10;
constexpr int kRotationBitTiltDirection = 0x20;
constexpr int kRotationBitPenRotation   = 0x40;
constexpr int kRotationBitRandom        = 0x80;

QString computeResourceMd5(const KoResourceSP &res)
{
    QBuffer buf;
    buf.open(QIODevice::WriteOnly);
    if (!res->saveToDevice(&buf)) {
        return QString();
    }
    const QByteArray hash = QCryptographicHash::hash(buf.data(), QCryptographicHash::Md5);
    return QString::fromLatin1(hash.toHex());
}

bool detectColorfulImage(const QImage &img)
{
    if (img.isNull()) {
        return false;
    }
    QImage argb = img.format() == QImage::Format_ARGB32 ? img : img.convertToFormat(QImage::Format_ARGB32);
    const int w = argb.width();
    const int h = argb.height();
    for (int y = 0; y < h; ++y) {
        const QRgb *line = reinterpret_cast<const QRgb *>(argb.constScanLine(y));
        for (int x = 0; x < w; ++x) {
            const QRgb px = line[x];
            if (qAlpha(px) < 16) {
                continue;
            }
            const int r = qRed(px);
            const int g = qGreen(px);
            const int b = qBlue(px);
            if (qAbs(r - g) > 12 || qAbs(g - b) > 12 || qAbs(r - b) > 12) {
                return true;
            }
        }
    }
    return false;
}

QString formatCurveString(const QVector<KisSutCurvePoint> &rawPts, int minPercent, bool invertX = false)
{
    const double minFrac = qBound(0.0, minPercent / 100.0, 1.0);

    QVector<QPointF> pts;
    if (rawPts.size() < 2) {
        pts.append(QPointF(0.0, minFrac));
        pts.append(QPointF(1.0, 1.0));
    } else {
        pts.reserve(rawPts.size());
        for (const KisSutCurvePoint &p : rawPts) {
            const double x = invertX ? (1.0 - qBound(0.0, p.x, 1.0)) : qBound(0.0, p.x, 1.0);
            const double y = qBound(0.0, minFrac + (1.0 - minFrac) * qBound(0.0, p.y, 1.0), 1.0);
            pts.append(QPointF(x, y));
        }
        std::sort(pts.begin(), pts.end(), [](const QPointF &a, const QPointF &b) {
            return a.x() < b.x();
        });
    }

    // Deduplicate nearly-identical X values and keep curves clean (KisCubicCurve format: "x,y;...")
    QVector<QPointF> clean;
    for (const QPointF &pt : pts) {
        if (!clean.isEmpty() && qAbs(clean.last().x() - pt.x()) < 0.002) {
            clean.last() = pt;
        } else {
            clean.append(pt);
        }
    }
    if (clean.size() < 2) {
        return QStringLiteral("0,%1;1,1;").arg(minFrac, 0, 'f', 4);
    }

    QString out;
    for (const QPointF &pt : clean) {
        out += QStringLiteral("%1,%2;").arg(pt.x(), 0, 'f', 4).arg(pt.y(), 0, 'f', 4);
    }
    return out;
}

void applyEffectorToCurveOption(KisCurveOptionData &opt, const KisSutEffector &eff, bool forceChecked = false)
{
    auto &s = opt.sensorStruct();
    s.sensorPressure.isActive = false;
    s.sensorTiltElevation.isActive = false;
    s.sensorSpeed.isActive = false;
    s.sensorFuzzyPerDab.isActive = false;

    if (!eff.valid || !eff.hasAnyEnabled()) {
        opt.isChecked = forceChecked;
        opt.useCurve = false;
        s.sensorPressure.isActive = true;
        return;
    }

    opt.isChecked = true;
    opt.useCurve = true;
    opt.useSameCurve = false;

    if (eff.pressureEnabled) {
        s.sensorPressure.isActive = true;
        s.sensorPressure.curve = formatCurveString(eff.pressureCurve, eff.pressureMin, false);
    }
    if (eff.tiltEnabled) {
        // CSP tilt: 0=upright, 1=flat; Krita Tilt Elevation: 0=flat, 1=upright
        s.sensorTiltElevation.isActive = true;
        s.sensorTiltElevation.curve = formatCurveString(eff.tiltCurve, eff.tiltMin, true);
    }
    if (eff.velocityEnabled) {
        s.sensorSpeed.isActive = true;
        s.sensorSpeed.curve = formatCurveString(eff.velocityCurve, eff.velocityMin, false);
    }
    if (eff.randomEnabled) {
        s.sensorFuzzyPerDab.isActive = true;
        s.sensorFuzzyPerDab.curve = formatCurveString({}, eff.randomMin, false);
    }
}

void applyRotationEffector(KisRotationOptionData &rotOpt, int rotMask, int randomScale)
{
    auto &s = rotOpt.sensorStruct();
    s.sensorPressure.isActive = false;
    s.sensorDrawingAngle.isActive = false;
    s.sensorTiltDirection.isActive = false;
    s.sensorRotation.isActive = false;
    s.sensorFuzzyPerDab.isActive = false;

    const bool hasLineDir = (rotMask & kRotationBitLineDirection) != 0;
    const bool hasTiltDir = (rotMask & kRotationBitTiltDirection) != 0;
    const bool hasPenRot  = (rotMask & kRotationBitPenRotation) != 0;
    const bool hasRandom  = (rotMask & kRotationBitRandom) != 0 && randomScale > 0;

    if (!hasLineDir && !hasTiltDir && !hasPenRot && !hasRandom) {
        rotOpt.isChecked = false;
        rotOpt.useCurve = false;
        s.sensorPressure.isActive = true;
        return;
    }

    rotOpt.isChecked = true;
    rotOpt.useCurve = true;
    rotOpt.useSameCurve = false;

    if (hasLineDir) {
        s.sensorDrawingAngle.isActive = true;
        s.sensorDrawingAngle.curve = QStringLiteral("0,0;1,1;");
    }
    if (hasTiltDir) {
        s.sensorTiltDirection.isActive = true;
        s.sensorTiltDirection.curve = QStringLiteral("0,0;1,1;");
    }
    if (hasPenRot) {
        s.sensorRotation.isActive = true;
        s.sensorRotation.curve = QStringLiteral("0,0;1,1;");
    }
    if (hasRandom) {
        s.sensorFuzzyPerDab.isActive = true;
        const double halfSpan = qBound(0.0, randomScale / 100.0, 1.0) * 0.5;
        const double lo = qBound(0.0, 0.5 - halfSpan, 1.0);
        const double hi = qBound(0.0, 0.5 + halfSpan, 1.0);
        s.sensorFuzzyPerDab.curve = QStringLiteral("0,%1;1,%2;").arg(lo, 0, 'f', 4).arg(hi, 0, 'f', 4);
    }
}

QString mapCspCompositeMode(int cspMode, bool *outIsEraser = nullptr)
{
    if (outIsEraser) {
        *outIsEraser = false;
    }
    // Common Clip Studio Paint CompositeMode IDs
    switch (cspMode) {
    case 0:  return COMPOSITE_OVER;          // Normal
    case 1:  return COMPOSITE_DARKEN;        // Darken
    case 2:  return COMPOSITE_MULT;          // Multiply
    case 3:  return COMPOSITE_BURN;          // Color Burn
    case 4:  return COMPOSITE_LINEAR_BURN;   // Linear Burn
    case 5:  return COMPOSITE_LIGHTEN;       // Lighten
    case 6:  return COMPOSITE_SCREEN;        // Screen
    case 7:  return COMPOSITE_DODGE;         // Color Dodge
    case 8:  return COMPOSITE_DODGE;         // Glow Dodge
    case 9:  return COMPOSITE_ADD;           // Add
    case 10: return COMPOSITE_ADD;           // Add (Glow)
    case 11: return COMPOSITE_OVERLAY;       // Overlay
    case 12: return COMPOSITE_SOFT_LIGHT_PHOTOSHOP; // Soft Light
    case 13: return COMPOSITE_HARD_LIGHT;    // Hard Light
    case 14: return COMPOSITE_DIFF;          // Difference
    case 15: return COMPOSITE_VIVID_LIGHT;   // Vivid Light
    case 16: return COMPOSITE_LINEAR_LIGHT;  // Linear Light
    case 17: return COMPOSITE_PIN_LIGHT;     // Pin Light
    case 18: return COMPOSITE_HARD_MIX;      // Hard Mix
    case 19: return COMPOSITE_EXCLUSION;     // Exclusion
    case 20: return COMPOSITE_DARKER_COLOR;  // Darker Color
    case 21: return COMPOSITE_LIGHTER_COLOR; // Lighter Color
    case 22: return COMPOSITE_DIVIDE;        // Divide
    case 23: return COMPOSITE_HUE;           // Hue
    case 24: return COMPOSITE_SATURATION;    // Saturation
    case 25: return COMPOSITE_COLOR;         // Color
    case 26: return COMPOSITE_LUMINIZE;      // Brightness / Luminosity
    case 27: return COMPOSITE_SUBTRACT;      // Subtract
    case 31: // Transparent / Erase
        if (outIsEraser) {
            *outIsEraser = true;
        }
        return COMPOSITE_ERASE;
    default:
        return COMPOSITE_OVER;
    }
}

KisTextureOptionData::TexturingMode mapCspTextureMode(int cspTexMode)
{
    switch (cspTexMode) {
    case 0:  return KisTextureOptionData::MULTIPLY;
    case 1:  return KisTextureOptionData::SUBTRACT;
    case 2:  return KisTextureOptionData::DARKEN;
    case 3:  return KisTextureOptionData::OVERLAY;
    case 4:  return KisTextureOptionData::COLOR_DODGE;
    case 5:  return KisTextureOptionData::COLOR_BURN;
    case 6:  return KisTextureOptionData::LINEAR_BURN;
    case 7:  return KisTextureOptionData::HEIGHT;
    case 8:  return KisTextureOptionData::HARD_MIX_PHOTOSHOP;
    case 9:  return KisTextureOptionData::LINEAR_HEIGHT;
    default: return KisTextureOptionData::MULTIPLY;
    }
}

KisParasite::SelectionMode mapCspPatternOrder(int orderType)
{
    switch (orderType) {
    case 0:  return KisParasite::Incremental; // Repeat
    case 1:  return KisParasite::Incremental; // Reverse/Ping-pong (approximated)
    case 2:  return KisParasite::Random;      // Random
    case 3:  return KisParasite::Random;      // Random (no repeat)
    default: return KisParasite::Incremental;
    }
}

KisBrushSP buildTipBrushResource(const QString &baseStem,
                                 const QVector<KisSutMaterialImage> &tipImages,
                                 int patternOrderType,
                                 double spacing,
                                 bool *outIsColorful)
{
    if (tipImages.isEmpty()) {
        return {};
    }

    if (tipImages.size() == 1) {
        bool colorful = false;
        const QImage normalized = KisSutToKritaConverter::normalizeTipImage(tipImages.first().image, &colorful);
        if (normalized.isNull()) {
            return {};
        }
        if (outIsColorful) {
            *outIsColorful = colorful;
        }

        const QString fileName = QStringLiteral("csp_%1_tip.png").arg(baseStem);
        QByteArray pngBytes;
        {
            QBuffer buf(&pngBytes);
            buf.open(QIODevice::WriteOnly);
            normalized.save(&buf, "PNG");
        }

        QSharedPointer<KisPngBrush> pngBrush(new KisPngBrush(fileName));
        QBuffer readBuf(&pngBytes);
        readBuf.open(QIODevice::ReadOnly);
        if (!pngBrush->loadFromDevice(&readBuf, KisGlobalResourcesInterface::instance())) {
            return {};
        }
        pngBrush->setName(QStringLiteral("CSP %1 Tip").arg(baseStem));
        pngBrush->setFilename(fileName);
        pngBrush->setSpacing(spacing);
        pngBrush->setBrushApplication(colorful ? IMAGESTAMP : ALPHAMASK);
        pngBrush->setMD5Sum(computeResourceMd5(pngBrush));
        pngBrush->setValid(true);
        return pngBrush;
    }

    // Multiple tips -> KisImagePipeBrush (.gih)
    bool anyColorful = false;
    QVector<QImage> normImages;
    normImages.reserve(tipImages.size());
    int maxW = 0;
    int maxH = 0;
    for (const KisSutMaterialImage &mi : tipImages) {
        bool c = false;
        QImage n = KisSutToKritaConverter::normalizeTipImage(mi.image, &c);
        if (!n.isNull()) {
            if (c) {
                anyColorful = true;
            }
            maxW = qMax(maxW, n.width());
            maxH = qMax(maxH, n.height());
            normImages.append(n);
        }
    }
    if (normImages.isEmpty() || maxW <= 0 || maxH <= 0) {
        return {};
    }
    if (outIsColorful) {
        *outIsColorful = anyColorful;
    }

    // Cap pipe cell size so huge 15-tip packs stay fast
    const int kMaxPipeDim = 512;
    if (maxW > kMaxPipeDim || maxH > kMaxPipeDim) {
        const double s = qMin(double(kMaxPipeDim) / maxW, double(kMaxPipeDim) / maxH);
        maxW = qMax(1, qRound(maxW * s));
        maxH = qMax(1, qRound(maxH * s));
    }

    const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
    QVector<KisPaintDeviceSP> ownedDevices;
    QVector<KisPaintDevice *> rawDevices;
    ownedDevices.reserve(normImages.size());
    rawDevices.reserve(normImages.size());

    for (const QImage &src : normImages) {
        QImage scaled = (src.width() > maxW || src.height() > maxH)
            ? src.scaled(maxW, maxH, Qt::KeepAspectRatio, Qt::SmoothTransformation)
            : src;
        QImage canvas(maxW, maxH, QImage::Format_ARGB32);
        canvas.fill(anyColorful ? Qt::transparent : Qt::white);
        QPainter p(&canvas);
        p.drawImage((maxW - scaled.width()) / 2, (maxH - scaled.height()) / 2, scaled);
        p.end();

        KisPaintDeviceSP dev(new KisPaintDevice(cs));
        dev->convertFromQImage(canvas, nullptr, 0, 0);
        ownedDevices.append(dev);
        rawDevices.append(dev.data());
    }

    const QString fileName = QStringLiteral("csp_%1_tips.gih").arg(baseStem);
    QVector<QVector<KisPaintDevice *>> pipeDevs;
    pipeDevs.append(rawDevices);
    QVector<KisParasite::SelectionMode> modes;
    modes.append(mapCspPatternOrder(patternOrderType));

    KisImagePipeBrushSP pipeBrush(new KisImagePipeBrush(
        QStringLiteral("CSP %1 Tips").arg(baseStem), maxW, maxH, pipeDevs, modes));
    if (!anyColorful) {
        pipeBrush->makeMaskImage(false);
    }
    pipeBrush->setFilename(fileName);
    pipeBrush->setSpacing(spacing);
    static_cast<KisBrush *>(pipeBrush.data())->setBrushApplication(anyColorful ? IMAGESTAMP : ALPHAMASK);
    pipeBrush->setMD5Sum(computeResourceMd5(pipeBrush));
    pipeBrush->setValid(true);
    return pipeBrush;
}

void configureCommonSpacingAndAngle(KisBrushModel::CommonData &common,
                                    double interval,
                                    int autoIntervalType,
                                    double rotationDeg)
{
    if (autoIntervalType > 0) {
        common.useAutoSpacing = true;
        if (autoIntervalType == 1) {
            common.autoSpacingCoeff = 0.5;
            common.spacing = 0.05;
        } else if (autoIntervalType == 2) {
            common.autoSpacingCoeff = 1.0;
            common.spacing = 0.10;
        } else {
            common.autoSpacingCoeff = 2.0;
            common.spacing = 0.25;
        }
    } else {
        common.useAutoSpacing = false;
        common.spacing = qBound(0.01, interval / 100.0, 10.0);
    }

    double deg = std::fmod(rotationDeg, 360.0);
    if (deg < 0.0) {
        deg += 360.0;
    }
    common.angle = qDegreesToRadians(deg);
}

KisBrushModel::BrushData buildBrushModelData(const QString &baseStem,
                                             double targetSize,
                                             int hardness,
                                             int thickness,
                                             bool verticalThickness,
                                             int antiAlias,
                                             double interval,
                                             int autoIntervalType,
                                             double rotationDeg,
                                             bool usePatternImage,
                                             int patternOrderType,
                                             const QVector<KisSutMaterialImage> &tipImages,
                                             QVector<KisBrushSP> &outExtractedBrushes)
{
    KisBrushModel::BrushData brushData;
    configureCommonSpacingAndAngle(brushData.common, interval, autoIntervalType, rotationDeg);

    const bool hasCustomTips = !tipImages.isEmpty() && (usePatternImage || !tipImages.first().image.isNull());
    if (hasCustomTips) {
        bool isColorful = false;
        KisBrushSP tipRes = buildTipBrushResource(baseStem, tipImages, patternOrderType, brushData.common.spacing, &isColorful);
        if (tipRes) {
            outExtractedBrushes.append(tipRes);
            brushData.type = KisBrushModel::Predefined;
            KisPredefinedBrushFactory::loadFromBrushResource(brushData.common, brushData.predefinedBrush, tipRes);
            // Re-apply CSP spacing & angle (loadFromBrushResource overwrites spacing from brush default)
            configureCommonSpacingAndAngle(brushData.common, interval, autoIntervalType, rotationDeg);
            brushData.predefinedBrush.application = isColorful ? IMAGESTAMP : ALPHAMASK;
            const int baseDim = qMax(1, qMax(tipRes->width(), tipRes->height()));
            brushData.predefinedBrush.scale = qBound(0.005, targetSize / double(baseDim), 20.0);
            return brushData;
        }
    }

    // Standard circular/elliptical auto brush
    brushData.type = KisBrushModel::Auto;
    brushData.autoBrush.density = 1.0;
    brushData.autoBrush.randomness = 0.0;
    auto &gen = brushData.autoBrush.generator;
    gen.shape = KisBrushModel::Circle;
    gen.diameter = qMax(1.0, targetSize);
    gen.spikes = 2;
    gen.antialiasEdges = (antiAlias > 0);

    // CSP thickness: 100 = circle, <100 = squashed, >100 = stretched along perpendicular axis
    double ratio = thickness / 100.0;
    if (ratio > 1.0) {
        ratio = 1.0 / ratio;
        brushData.common.angle = std::fmod(brushData.common.angle + M_PI_2, 2.0 * M_PI);
    }
    if (!verticalThickness && ratio < 0.999) {
        brushData.common.angle = std::fmod(brushData.common.angle + M_PI_2, 2.0 * M_PI);
    }
    gen.ratio = qBound(0.02, ratio, 1.0);

    const double fade = qBound(0.0, hardness / 100.0, 1.0);
    gen.horizontalFade = fade;
    gen.verticalFade = fade;
    gen.type = (hardness < 35) ? KisBrushModel::Gaussian : KisBrushModel::Default;

    return brushData;
}

QImage generatePresetThumbnail(const KisSutBrush &b, bool isSmudge)
{
    constexpr int kThumb = 200;
    QImage thumb(kThumb, kThumb, QImage::Format_ARGB32);
    thumb.fill(QColor(246, 246, 248));

    QPainter p(&thumb);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);

    // Subtle subtle paper background if texture exists
    if (b.hasTexture && !b.textureImage.image.isNull()) {
        p.save();
        p.setOpacity(0.18);
        p.drawImage(thumb.rect(), b.textureImage.image);
        p.restore();
    }

    // Center preview: custom icon, brush tip, or synthesized circular dab
    const QRect previewRect(26, 20, kThumb - 52, kThumb - 68);
    if (!b.tipImages.isEmpty() && !b.tipImages.first().image.isNull()) {
        const QImage &tip = b.tipImages.first().image;
        QImage scaled = tip.scaled(previewRect.size(), Qt::KeepAspectRatio, Qt::SmoothTransformation);
        p.drawImage(previewRect.center().x() - scaled.width() / 2,
                    previewRect.center().y() - scaled.height() / 2,
                    scaled);
    } else if (!b.customIcon.isNull()) {
        QImage scaled = b.customIcon.scaled(previewRect.size(), Qt::KeepAspectRatio, Qt::SmoothTransformation);
        p.drawImage(previewRect.center().x() - scaled.width() / 2,
                    previewRect.center().y() - scaled.height() / 2,
                    scaled);
    } else {
        // Draw stylized stroke preview for auto round brushes
        const qreal radius = qBound(14.0, b.brushSize * 0.7, 48.0);
        const qreal ratio = qBound(0.15, (b.thickness <= 100 ? b.thickness / 100.0 : 100.0 / b.thickness), 1.0);
        p.save();
        p.translate(previewRect.center());
        p.rotate(b.rotation);
        if (b.hardness < 75) {
            QRadialGradient grad(0, 0, radius);
            const qreal hardStop = qBound(0.0, b.hardness / 100.0, 0.95);
            grad.setColorAt(0.0, QColor(32, 34, 40, 235));
            grad.setColorAt(hardStop, QColor(32, 34, 40, 210));
            grad.setColorAt(1.0, QColor(32, 34, 40, 0));
            p.setBrush(grad);
        } else {
            p.setBrush(QColor(32, 34, 40, 235));
        }
        p.setPen(Qt::NoPen);
        p.drawEllipse(QPointF(0, 0), radius, radius * ratio);
        p.restore();
    }

    // Bottom label bar
    p.fillRect(QRect(0, kThumb - 38, kThumb, 38), QColor(30, 32, 38, 225));
    QFont f = p.font();
    f.setPixelSize(13);
    f.setBold(true);
    p.setFont(f);
    p.setPen(Qt::white);
    const QString label = p.fontMetrics().elidedText(b.name, Qt::ElideRight, kThumb - 14);
    p.drawText(QRect(7, kThumb - 36, kThumb - 14, 34), Qt::AlignVCenter | Qt::AlignHCenter, label);

    // Top-right CSP badge
    const QColor badgeBg = isSmudge ? QColor(45, 118, 178, 230) : QColor(64, 68, 78, 220);
    p.setBrush(badgeBg);
    p.setPen(Qt::NoPen);
    p.drawRoundedRect(QRect(kThumb - 48, 6, 42, 20), 4, 4);
    f.setPixelSize(10);
    p.setFont(f);
    p.setPen(Qt::white);
    p.drawText(QRect(kThumb - 48, 6, 42, 20), Qt::AlignCenter, QStringLiteral("CSP"));

    p.end();
    return thumb;
}

} // namespace

QString KisSutToKritaConverter::sanitizeFilenameStem(const QString &name)
{
    QString s = name.trimmed();
    s.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_\\-\\x{3000}-\\x{9FFF}\\x{AC00}-\\x{D7AF}]+")), QStringLiteral("_"));
    s.remove(QRegularExpression(QStringLiteral("^_+|_+$")));
    if (s.isEmpty()) {
        s = QStringLiteral("csp_brush");
    }
    if (s.size() > 64) {
        s = s.left(64);
    }
    return s;
}

QImage KisSutToKritaConverter::normalizeTipImage(const QImage &src, bool *outIsColorful)
{
    if (src.isNull()) {
        return {};
    }

    const bool colorful = detectColorfulImage(src);
    if (outIsColorful) {
        *outIsColorful = colorful;
    }

    if (colorful) {
        return src.format() == QImage::Format_ARGB32 ? src : src.convertToFormat(QImage::Format_ARGB32);
    }

    // Monochrome/grayscale tip: composite onto solid white so alpha transparency becomes white (0 density)
    // and dark ink remains black (full density), matching Krita's ALPHAMASK convention.
    QImage onWhite(src.size(), QImage::Format_ARGB32);
    onWhite.fill(Qt::white);
    QPainter p(&onWhite);
    p.drawImage(0, 0, src);
    p.end();

    return onWhite.convertToFormat(QImage::Format_Grayscale8);
}

void writeCspEffectorProps(KisPropertiesConfiguration *cfg, const QString &prefix, const KisSutEffector &eff)
{
    cfg->setProperty(prefix + QStringLiteral("PressureEnabled"), eff.valid && eff.pressureEnabled);
    cfg->setProperty(prefix + QStringLiteral("TiltEnabled"), eff.valid && eff.tiltEnabled);
    cfg->setProperty(prefix + QStringLiteral("VelocityEnabled"), eff.valid && eff.velocityEnabled);
    cfg->setProperty(prefix + QStringLiteral("RandomEnabled"), eff.valid && eff.randomEnabled);
    cfg->setProperty(prefix + QStringLiteral("PressureMin"), double(eff.pressureMin));
    cfg->setProperty(prefix + QStringLiteral("TiltMin"), double(eff.tiltMin));
    cfg->setProperty(prefix + QStringLiteral("VelocityMin"), double(eff.velocityMin));
    cfg->setProperty(prefix + QStringLiteral("RandomMin"), double(eff.randomMin));
    cfg->setProperty(prefix + QStringLiteral("TiltMaxScale"), double(eff.tiltMaxScale > 0 ? eff.tiltMaxScale : 100));

    auto formatRawCurve = [](const QVector<KisSutCurvePoint> &pts) -> QString {
        if (pts.size() < 2) {
            return QStringLiteral("0,0;1,1;");
        }
        return formatCurveString(pts, 0, false);
    };
    cfg->setProperty(prefix + QStringLiteral("PressureCurve"), formatRawCurve(eff.pressureCurve));
    cfg->setProperty(prefix + QStringLiteral("TiltCurve"), formatRawCurve(eff.tiltCurve));
    cfg->setProperty(prefix + QStringLiteral("VelocityCurve"), formatRawCurve(eff.velocityCurve));
}

int mapCspTextureModeToEngine(int cspTexMode)
{
    switch (cspTexMode) {
    case 0: return 0; // Multiply
    case 1: return 1; // Subtract
    case 2: return 2; // Compare density / Darken
    case 3: return 4; // Overlay
    case 5: return 5; // Color burn
    case 7: return 3; // Height
    default: return 0;
    }
}

KisSutConvertedBrush convertToNativeCspEngine(const KisSutBrush &b)
{
    KisSutConvertedBrush result;

    const KoID paintOpId(QStringLiteral("cspbrush"), QStringLiteral("Clip Studio Brush"));
    KisPaintOpPresetSP preset = KisPaintOpRegistry::instance()->defaultPreset(paintOpId, KisGlobalResourcesInterface::instance());
    if (!preset || !preset->settings()) {
        result.errorMessage = QStringLiteral("Native Clip Studio Brush engine (cspbrush) is not available.");
        return result;
    }

    KisPaintOpSettingsSP s = preset->settings();
    const QString stem = KisSutToKritaConverter::sanitizeFilenameStem(b.name);

    // 1. Brush size + Anti-aliasing
    s->setProperty(QStringLiteral("Csp/BrushSize"), b.brushSize);
    writeCspEffectorProps(s.data(), QStringLiteral("Csp/SizeDyn/"), b.sizeEffector);
    s->setProperty(QStringLiteral("Csp/AntiAlias"), b.antiAlias);

    // 2. Ink & Color Mixing
    bool isEraser = false;
    const QString compId = mapCspCompositeMode(b.compositeMode, &isEraser);
    s->setProperty(QStringLiteral("Csp/Opacity"), double(b.opacity));
    writeCspEffectorProps(s.data(), QStringLiteral("Csp/OpacityDyn/"), b.opacityEffector);
    s->setProperty(QStringLiteral("CompositeOp"), compId);
    s->setProperty(QStringLiteral("Csp/CompositeOp"), compId);
    s->setProperty(QStringLiteral("EraserMode"), isEraser);
    s->setProperty(QStringLiteral("Csp/EraserMode"), isEraser);

    s->setProperty(QStringLiteral("Csp/ColorMixEnabled"), b.useWaterColor);
    s->setProperty(QStringLiteral("Csp/ColorMixMode"), qBound(0, b.waterColorMode, 2));
    s->setProperty(QStringLiteral("Csp/AmountOfPaint"), double(b.mixColor));
    writeCspEffectorProps(s.data(), QStringLiteral("Csp/AmountOfPaintDyn/"), b.mixColorEffector);
    s->setProperty(QStringLiteral("Csp/DensityOfPaint"), double(b.mixAlpha));
    writeCspEffectorProps(s.data(), QStringLiteral("Csp/DensityOfPaintDyn/"), b.mixAlphaEffector);
    s->setProperty(QStringLiteral("Csp/ColorStretch"), double(b.mixColorExtension));
    s->setProperty(QStringLiteral("Csp/PerceptualMixing"), b.colorMixingMode != 0);

    // 3. Brush Tip (Circle vs Material)
    const bool hasCustomTips = !b.tipImages.isEmpty() && (b.usePatternImage || !b.tipImages.first().image.isNull());
    if (hasCustomTips) {
        bool isColorful = false;
        const double sp = qBound(0.01, b.interval / 100.0, 10.0);
        KisBrushSP tipRes = buildTipBrushResource(stem, b.tipImages, b.patternOrderType, sp, &isColorful);
        if (tipRes) {
            result.extractedBrushes.append(tipRes);
            s->setProperty(QStringLiteral("Csp/TipMode"), 1);
            s->setProperty(QStringLiteral("Csp/TipFilename"), tipRes->filename());
            s->setProperty(QStringLiteral("Csp/TipMd5"), tipRes->md5Sum());
        } else {
            s->setProperty(QStringLiteral("Csp/TipMode"), 0);
        }
    } else {
        s->setProperty(QStringLiteral("Csp/TipMode"), 0);
    }

    s->setProperty(QStringLiteral("Csp/Hardness"), double(b.hardness));
    s->setProperty(QStringLiteral("Csp/Thickness"), double(b.thickness));
    s->setProperty(QStringLiteral("Csp/VerticalThickness"), b.verticalThickness);
    writeCspEffectorProps(s.data(), QStringLiteral("Csp/ThicknessDyn/"), b.thicknessEffector);

    s->setProperty(QStringLiteral("Csp/Angle"), b.rotation);
    s->setProperty(QStringLiteral("Csp/AngleDynamicsMode"), b.rotationEffector);
    s->setProperty(QStringLiteral("Csp/AngleRandomScale"), double(b.rotationRandomScale));

    s->setProperty(QStringLiteral("Csp/BrushDensity"), double(b.brushFlow));
    writeCspEffectorProps(s.data(), QStringLiteral("Csp/BrushDensityDyn/"), b.flowEffector);
    s->setProperty(QStringLiteral("Csp/AdjustDensityByGap"), b.adjustFlowByInterval);
    s->setProperty(QStringLiteral("Csp/DualColorTint"), false);
    s->setProperty(QStringLiteral("Csp/TipOrderMode"), qBound(0, b.patternOrderType, 3));
    s->setProperty(QStringLiteral("Csp/FlipHorizontal"), qBound(0, b.patternReverseHorizontal, 3));
    s->setProperty(QStringLiteral("Csp/FlipVertical"), qBound(0, b.patternReverseVertical, 3));

    // 4. Spraying Effect
    s->setProperty(QStringLiteral("Csp/SprayEnabled"), b.useSpray);
    s->setProperty(QStringLiteral("Csp/SprayParticleSize"), b.spraySize);
    writeCspEffectorProps(s.data(), QStringLiteral("Csp/SprayParticleSizeDyn/"), b.spraySizeEffector);
    s->setProperty(QStringLiteral("Csp/SprayParticleDensity"), b.sprayDensity);
    writeCspEffectorProps(s.data(), QStringLiteral("Csp/SprayParticleDensityDyn/"), b.sprayDensityEffector);
    s->setProperty(QStringLiteral("Csp/SprayDeviation"), double(b.sprayBias));
    s->setProperty(QStringLiteral("Csp/SprayAngle"), b.rotationInSpray);
    s->setProperty(QStringLiteral("Csp/SprayAngleDynamicsMode"), b.rotationEffectorInSpray);
    s->setProperty(QStringLiteral("Csp/SprayAngleRandomScale"), double(b.rotationRandomInSpray));

    // 5. Stroke (Gap, Ribbon, Continuous Spray, Darken)
    s->setProperty(QStringLiteral("Csp/GapMode"), qBound(0, b.autoIntervalType, 3));
    s->setProperty(QStringLiteral("Csp/GapPercent"), b.interval);
    writeCspEffectorProps(s.data(), QStringLiteral("Csp/GapDyn/"), b.intervalEffector);
    s->setProperty(QStringLiteral("Csp/RibbonEnabled"), b.ribbon);
    s->setProperty(QStringLiteral("Csp/ContinuousSpray"), b.continuousPlot);
    s->setProperty(QStringLiteral("Csp/BlendTipsWithDarken"), b.blendPatternByDarken);

    // 6. Paper Texture
    if (b.hasTexture && !b.textureImage.image.isNull()) {
        QImage texImg = b.textureImage.image.convertToFormat(QImage::Format_ARGB32);
        const QString patFile = QStringLiteral("csp_%1_tex.pat").arg(stem);
        KoPatternSP pattern(new KoPattern(texImg, QStringLiteral("CSP %1 Texture").arg(b.name), patFile));
        pattern->setMD5Sum(computeResourceMd5(pattern));
        pattern->setValid(true);
        result.extractedPatterns.append(pattern);

        s->setProperty(QStringLiteral("Csp/TextureEnabled"), true);
        s->setProperty(QStringLiteral("Csp/TextureFilename"), pattern->filename());
        s->setProperty(QStringLiteral("Csp/TextureMd5"), pattern->md5Sum());
    } else {
        s->setProperty(QStringLiteral("Csp/TextureEnabled"), false);
    }
    s->setProperty(QStringLiteral("Csp/TextureDensity"), double(b.textureDensity));
    writeCspEffectorProps(s.data(), QStringLiteral("Csp/TextureDensityDyn/"), b.textureDensityEffector);
    s->setProperty(QStringLiteral("Csp/TextureScale"), b.textureScale);
    s->setProperty(QStringLiteral("Csp/TextureRotation"), b.textureRotate);
    s->setProperty(QStringLiteral("Csp/TextureMode"), mapCspTextureModeToEngine(b.textureCompositeMode));
    s->setProperty(QStringLiteral("Csp/TextureInvert"), b.textureReverseDensity);
    s->setProperty(QStringLiteral("Csp/TextureStressDensity"), b.textureStressDensity);
    s->setProperty(QStringLiteral("Csp/TextureBrightness"), double(b.textureBrightness));
    s->setProperty(QStringLiteral("Csp/TextureContrast"), double(b.textureContrast));
    s->setProperty(QStringLiteral("Csp/TextureApplyPerDab"), b.textureForPlot);

    // 7. 2-Brush Shape (Dual Brush — natively supported!)
    s->setProperty(QStringLiteral("Csp/DualEnabled"), b.dualEnabled);
    if (b.dualEnabled) {
        s->setProperty(QStringLiteral("Csp/DualCombineMode"), mapCspTextureModeToEngine(b.dualCompositeMode));
        s->setProperty(QStringLiteral("Csp/DualSize"), qMax(0.5, b.dualSize));
        s->setProperty(QStringLiteral("Csp/DualSizeSync"), b.dualSizeSync);
        writeCspEffectorProps(s.data(), QStringLiteral("Csp/DualSizeDyn/"), b.dualSizeEffector);
        s->setProperty(QStringLiteral("Csp/DualHardness"), double(qBound(1, b.dualHardness, 100)));
        s->setProperty(QStringLiteral("Csp/DualThickness"), double(qBound(1, b.dualThickness, 1000)));
        writeCspEffectorProps(s.data(), QStringLiteral("Csp/DualThicknessDyn/"), b.dualThicknessEffector);
        s->setProperty(QStringLiteral("Csp/DualAngle"), b.dualRotation);
        s->setProperty(QStringLiteral("Csp/DualAngleDynamicsMode"), b.dualRotationEffector);
        s->setProperty(QStringLiteral("Csp/DualAngleRandomScale"), double(b.dualRotationRandomScale));
        s->setProperty(QStringLiteral("Csp/DualDensity"), double(qBound(1, b.dualFlow, 100)));
        writeCspEffectorProps(s.data(), QStringLiteral("Csp/DualDensityDyn/"), b.dualFlowEffector);
        s->setProperty(QStringLiteral("Csp/DualGapMode"), b.dualAutoIntervalType);
        s->setProperty(QStringLiteral("Csp/DualGapPercent"), b.dualInterval);
        s->setProperty(QStringLiteral("Csp/DualTipOrderMode"), qBound(0, b.dualPatternOrderType, 3));

        if (b.dualUsePatternImage && !b.dualTipImages.isEmpty()) {
            bool dualColorful = false;
            const double dualSp = qBound(0.01, b.dualInterval / 100.0, 5.0);
            KisBrushSP dualBrush = buildTipBrushResource(stem + QStringLiteral("_dual"),
                                                         b.dualTipImages,
                                                         b.dualPatternOrderType,
                                                         dualSp,
                                                         &dualColorful);
            if (dualBrush) {
                result.extractedBrushes.append(dualBrush);
                s->setProperty(QStringLiteral("Csp/DualTipMode"), 1);
                s->setProperty(QStringLiteral("Csp/DualTipFilename"), dualBrush->filename());
                s->setProperty(QStringLiteral("Csp/DualTipMd5"), dualBrush->md5Sum());
            } else {
                s->setProperty(QStringLiteral("Csp/DualTipMode"), 0);
            }
        } else {
            s->setProperty(QStringLiteral("Csp/DualTipMode"), 0);
        }
    }

    // 8. Watercolor Edge (natively supported!)
    s->setProperty(QStringLiteral("Csp/WatercolorEdgeEnabled"), b.useWaterEdge);
    s->setProperty(QStringLiteral("Csp/WatercolorEdgeRadius"), b.waterEdgeRadius);
    s->setProperty(QStringLiteral("Csp/WatercolorEdgeAlpha"), double(b.waterEdgeAlpha));
    s->setProperty(QStringLiteral("Csp/WatercolorEdgeDarkness"), double(b.waterEdgeDarkness));
    s->setProperty(QStringLiteral("Csp/WatercolorEdgeBlur"), b.waterEdgeBlur);
    s->setProperty(QStringLiteral("Csp/WatercolorEdgeAfterDrag"), b.waterEdgeAfterDrag);

    // 9. Starting & Ending Taper (natively supported!)
    s->setProperty(QStringLiteral("Csp/TaperInEnabled"), b.useTaperIn);
    s->setProperty(QStringLiteral("Csp/TaperInLength"), b.taperInLength);
    s->setProperty(QStringLiteral("Csp/TaperOutEnabled"), b.useTaperOut);
    s->setProperty(QStringLiteral("Csp/TaperOutLength"), b.taperOutLength);
    s->setProperty(QStringLiteral("Csp/TaperMinPercent"), 0.0);
    s->setProperty(QStringLiteral("Csp/TaperAffectsSize"), true);
    s->setProperty(QStringLiteral("Csp/TaperAffectsDensity"), false);

    // 10. Color Jitter
    s->setProperty(QStringLiteral("Csp/JitterPerTipEnabled"), b.changePatternColor || b.subColorMix > 0);
    s->setProperty(QStringLiteral("Csp/SubColorMix"), double(b.subColorMix));
    writeCspEffectorProps(s.data(), QStringLiteral("Csp/SubColorMixDyn/"), b.subColorMixEffector);
    s->setProperty(QStringLiteral("Csp/TipHueJitter"), double(qAbs(b.hueChange)));
    writeCspEffectorProps(s.data(), QStringLiteral("Csp/TipHueDyn/"), b.hueChangeEffector);
    s->setProperty(QStringLiteral("Csp/TipSatJitter"), double(qAbs(b.saturationChange)));
    writeCspEffectorProps(s.data(), QStringLiteral("Csp/TipSatDyn/"), b.saturationChangeEffector);
    s->setProperty(QStringLiteral("Csp/TipLumJitter"), double(qAbs(b.valueChange)));
    writeCspEffectorProps(s.data(), QStringLiteral("Csp/TipLumDyn/"), b.valueChangeEffector);
    s->setProperty(QStringLiteral("Csp/JitterPerStrokeEnabled"), b.changeStrokeColor);
    s->setProperty(QStringLiteral("Csp/StrokeHueJitter"), double(qAbs(b.strokeHueChange)));
    s->setProperty(QStringLiteral("Csp/StrokeSatJitter"), double(qAbs(b.strokeSaturationChange)));
    s->setProperty(QStringLiteral("Csp/StrokeLumJitter"), double(qAbs(b.strokeValueChange)));

    preset->setName(b.name);
    preset->setFilename(QStringLiteral("csp_%1.kpp").arg(stem));
    preset->setImage(generatePresetThumbnail(b, b.useWaterColor));
    preset->setValid(true);
    preset->setDirty(false);

    result.preset = preset;
    result.ok = true;
    return result;
}

KisSutConvertedBrush KisSutToKritaConverter::convert(const KisSutBrush &b, TargetEngine targetEngine)
{
    if (targetEngine == AutoNativeCsp
        && KisPaintOpRegistry::instance()->contains(QStringLiteral("cspbrush"))) {
        return convertToNativeCspEngine(b);
    }

    KisSutConvertedBrush result;

    const bool useColorSmudge = b.useWaterColor;
    const KoID paintOpId = useColorSmudge
        ? KoID(QStringLiteral("colorsmudge"), QStringLiteral("Color Smudge"))
        : KoID(QStringLiteral("paintbrush"), QStringLiteral("Pixel Brush"));

    KisPaintOpPresetSP preset = KisPaintOpRegistry::instance()->defaultPreset(paintOpId, KisGlobalResourcesInterface::instance());
    if (!preset || !preset->settings()) {
        result.errorMessage = QStringLiteral("Could not create default Krita preset for engine '%1'").arg(paintOpId.id());
        return result;
    }

    KisPaintOpSettingsSP settings = preset->settings();
    const QString stem = KisSutToKritaConverter::sanitizeFilenameStem(b.name);

    // 1. Primary brush tip (auto, single PNG, or multi-tip GIH image pipe)
    const double effectiveTipSize = b.useSpray ? qMax(1.0, b.spraySize) : qMax(1.0, b.brushSize);
    KisBrushModel::BrushData primaryBrush = buildBrushModelData(
        stem,
        effectiveTipSize,
        b.hardness,
        b.thickness,
        b.verticalThickness,
        b.antiAlias,
        b.interval,
        b.autoIntervalType,
        b.rotation,
        b.usePatternImage,
        b.patternOrderType,
        b.tipImages,
        result.extractedBrushes);
    primaryBrush.write(settings.data());

    // 2. Composite mode / eraser
    bool isEraser = false;
    KisCompositeOpOptionData compOpt;
    compOpt.compositeOpId = mapCspCompositeMode(b.compositeMode, &isEraser);
    compOpt.eraserMode = isEraser;
    compOpt.write(settings.data());

    // 3. Opacity & Flow
    KisOpacityOptionData opacityOpt;
    opacityOpt.strengthValue = qBound(0.01, b.opacity / 100.0, 1.0);
    applyEffectorToCurveOption(opacityOpt, b.opacityEffector, true);
    opacityOpt.write(settings.data());

    KisFlowOptionData flowOpt;
    flowOpt.strengthValue = qBound(0.01, b.brushFlow / 100.0, 1.0);
    applyEffectorToCurveOption(flowOpt, b.flowEffector, true);
    flowOpt.write(settings.data());

    // 4. Size dynamics
    KisSizeOptionData sizeOpt;
    sizeOpt.strengthValue = 1.0;
    applyEffectorToCurveOption(sizeOpt, b.useSpray ? b.spraySizeEffector : b.sizeEffector, false);
    sizeOpt.write(settings.data());

    // 5. Ratio (thickness dynamics)
    if (b.thicknessEffector.valid && b.thicknessEffector.hasAnyEnabled()) {
        KisRatioOptionData ratioOpt;
        ratioOpt.strengthValue = 1.0;
        applyEffectorToCurveOption(ratioOpt, b.thicknessEffector, false);
        ratioOpt.write(settings.data());
    }

    // 6. Spacing dynamics
    if (b.intervalEffector.valid && b.intervalEffector.hasAnyEnabled()) {
        KisSpacingOptionData spacingOpt;
        spacingOpt.strengthValue = 1.0;
        applyEffectorToCurveOption(spacingOpt, b.intervalEffector, false);
        spacingOpt.write(settings.data());
    }

    // 7. Rotation dynamics
    KisRotationOptionData rotOpt;
    rotOpt.strengthValue = 1.0;
    applyRotationEffector(rotOpt,
                          b.useSpray ? b.rotationEffectorInSpray : b.rotationEffector,
                          b.useSpray ? b.rotationRandomInSpray : b.rotationRandomScale);
    rotOpt.write(settings.data());

    // 8. Mirror / flip randomization
    if (b.patternReverseHorizontal > 0 || b.patternReverseVertical > 0) {
        KisMirrorOptionData mirrorOpt;
        mirrorOpt.isChecked = true;
        mirrorOpt.enableHorizontalMirror = (b.patternReverseHorizontal > 0);
        mirrorOpt.enableVerticalMirror = (b.patternReverseVertical > 0);
        mirrorOpt.useCurve = (b.patternReverseHorizontal >= 2 || b.patternReverseVertical >= 2);
        if (mirrorOpt.useCurve) {
            auto &ms = mirrorOpt.sensorStruct();
            ms.sensorPressure.isActive = false;
            ms.sensorFuzzyPerDab.isActive = true;
            ms.sensorFuzzyPerDab.curve = QStringLiteral("0,0;1,1;");
        }
        mirrorOpt.write(settings.data());
    }

    // 9. Spray / Scatter
    if (b.useSpray) {
        KisScatterOptionData scatterOpt;
        scatterOpt.isChecked = true;
        scatterOpt.axisX = true;
        scatterOpt.axisY = true;
        // Scatter amount in Krita is a multiplier of brush diameter
        const double ratio = qBound(0.25, b.brushSize / qMax(1.0, b.spraySize) * 0.35, 5.0);
        scatterOpt.strengthValue = ratio;
        scatterOpt.useCurve = true;
        auto &ss = scatterOpt.sensorStruct();
        ss.sensorPressure.isActive = false;
        ss.sensorFuzzyPerDab.isActive = true;
        ss.sensorFuzzyPerDab.curve = QStringLiteral("0,0;1,1;");
        scatterOpt.write(settings.data());
    }

    // 10. Color Jitter (Hue / Saturation / Value)
    if (b.changePatternColor || b.changeStrokeColor) {
        const bool perDab = b.changePatternColor;
        const int hAmt = perDab ? qAbs(b.hueChange) : qAbs(b.strokeHueChange);
        const int sAmt = perDab ? qAbs(b.saturationChange) : qAbs(b.strokeSaturationChange);
        const int vAmt = perDab ? qAbs(b.valueChange) : qAbs(b.strokeValueChange);

        auto configureJitter = [&](KisCurveOptionData &opt, double normalizedRange) {
            if (normalizedRange <= 0.001) {
                return;
            }
            opt.isChecked = true;
            opt.useCurve = true;
            opt.strengthValue = qBound(0.01, normalizedRange, 1.0);
            auto &js = opt.sensorStruct();
            js.sensorPressure.isActive = false;
            if (perDab) {
                js.sensorFuzzyPerDab.isActive = true;
                js.sensorFuzzyPerDab.curve = QStringLiteral("0,0;1,1;");
            } else {
                js.sensorFuzzyPerStroke.isActive = true;
                js.sensorFuzzyPerStroke.curve = QStringLiteral("0,0;1,1;");
            }
            opt.write(settings.data());
        };

        if (hAmt > 0) {
            KisHueOptionData hueOpt;
            configureJitter(hueOpt, hAmt / 180.0);
        }
        if (sAmt > 0) {
            KisSaturationOptionData satOpt;
            configureJitter(satOpt, sAmt / 100.0);
        }
        if (vAmt > 0) {
            KisValueOptionData valOpt;
            configureJitter(valOpt, vAmt / 100.0);
        }
    }

    // 11. Engine-specific options
    if (useColorSmudge) {
        // Color Smudge engine: map CSP's Amount of paint (mixColor),
        // Density of paint (mixAlpha), and Color stretch (mixColorExtension)
        const double colorRate = qBound(0.0, b.mixColor / 100.0, 1.0);
        const double smudgeLen = qBound(0.05,
                                        qMax(b.mixColorExtension / 100.0, (100 - b.mixColor) / 100.0),
                                        0.98);

        KisCurveOptionData smudgeOpt(KoID(QStringLiteral("SmudgeRate"), QStringLiteral("Smudge Length")));
        smudgeOpt.isChecked = true;
        smudgeOpt.strengthValue = smudgeLen;
        applyEffectorToCurveOption(smudgeOpt, b.mixAlphaEffector, true);
        smudgeOpt.write(settings.data());
        // Mode: 0 = SMEARING_MODE, 1 = DULLING_MODE
        settings->setProperty("SmudgeRateMode", (b.waterColorMode == 2) ? 0 : 1);
        settings->setProperty("SmudgeRateSmearAlpha", true);
        settings->setProperty("SmudgeRateUseNewEngine", true);

        KisCurveOptionData colorRateOpt(KoID(QStringLiteral("ColorRate"), QStringLiteral("Color Rate")));
        colorRateOpt.isChecked = (colorRate > 0.001);
        colorRateOpt.strengthValue = colorRate;
        applyEffectorToCurveOption(colorRateOpt, b.mixColorEffector, colorRate > 0.001);
        colorRateOpt.write(settings.data());
    } else {
        // Pixel Brush engine: Wash vs Buildup + Sharpness when anti-aliasing is off
        KisPaintingModeOptionData modeOpt;
        modeOpt.hasPaintingModeProperty = true;
        modeOpt.paintingMode = (b.blendPatternByDarken || b.brushFlow < 100)
            ? enumPaintingMode::BUILDUP
            : enumPaintingMode::WASH;
        modeOpt.write(settings.data());

        if (b.antiAlias == 0) {
            KisSharpnessOptionData sharpOpt;
            sharpOpt.isChecked = true;
            sharpOpt.useCurve = false;
            sharpOpt.strengthValue = 1.0;
            sharpOpt.alignOutlinePixels = true;
            sharpOpt.softness = 0;
            sharpOpt.write(settings.data());
        }
    }

    // 12. Paper Texture
    if (b.hasTexture && !b.textureImage.image.isNull()) {
        QImage texImg = b.textureImage.image.convertToFormat(QImage::Format_ARGB32);
        const QString patFile = QStringLiteral("csp_%1_tex.pat").arg(stem);
        KoPatternSP pattern(new KoPattern(texImg, QStringLiteral("CSP %1 Texture").arg(b.name), patFile));
        pattern->setMD5Sum(computeResourceMd5(pattern));
        pattern->setValid(true);
        result.extractedPatterns.append(pattern);

        KisTextureOptionData texOpt;
        texOpt.isEnabled = true;
        texOpt.textureData = KisEmbeddedTextureData::fromPattern(pattern);
        texOpt.scale = qBound(0.01, b.textureScale / 100.0, 10.0);
        texOpt.brightness = qBound(-1.0, b.textureBrightness / 100.0, 1.0);
        texOpt.contrast = qBound(0.0, 1.0 + b.textureContrast / 100.0, 2.0);
        texOpt.invert = b.textureReverseDensity;
        texOpt.texturingMode = mapCspTextureMode(b.textureCompositeMode);
        texOpt.useSoftTexturing = true;
        texOpt.write(settings.data());

        KisStrengthOptionData strengthOpt;
        strengthOpt.strengthValue = qBound(0.01, b.textureDensity / 100.0, 1.0);
        applyEffectorToCurveOption(strengthOpt, b.textureDensityEffector, true);
        strengthOpt.write(settings.data());
    }

    // 13. Dual Brush -> Krita Masking Brush (supported by paintbrush)
    if (b.dualEnabled && !useColorSmudge) {
        KisBrushModel::MaskingBrushData maskData;
        maskData.isEnabled = true;
        maskData.useMasterSize = b.dualSizeSync;
        maskData.masterSizeCoeff = qBound(0.05, b.dualSize / qMax(1.0, b.brushSize), 10.0);
        maskData.compositeOpId = mapCspCompositeMode(b.dualCompositeMode);
        maskData.brush = buildBrushModelData(
            stem + QStringLiteral("_dual"),
            b.dualSize,
            b.dualHardness,
            b.dualThickness,
            true,
            b.antiAlias,
            b.dualInterval,
            b.dualAutoIntervalType,
            b.dualRotation,
            b.dualUsePatternImage,
            b.dualPatternOrderType,
            b.dualTipImages,
            result.extractedBrushes);
        maskData.write(settings.data());

        const QString maskPrefix = QStringLiteral("MaskingBrush/");
        KisSizeOptionData mSize(maskPrefix);
        applyEffectorToCurveOption(mSize, b.dualSizeEffector, false);
        mSize.write(settings.data());

        KisFlowOptionData mFlow(maskPrefix);
        mFlow.strengthValue = qBound(0.01, b.dualFlow / 100.0, 1.0);
        applyEffectorToCurveOption(mFlow, b.dualFlowEffector, true);
        mFlow.write(settings.data());

        KisRotationOptionData mRot(maskPrefix);
        applyRotationEffector(mRot, b.dualRotationEffector, b.dualRotationRandomScale);
        mRot.write(settings.data());
    } else if (b.dualEnabled && useColorSmudge) {
        result.warnings << QStringLiteral("%1: Dual Brush is not supported on Krita's Color Smudge engine and was skipped.").arg(b.name);
    }

    // 14. Record transparent warnings for CSP-only features that have no exact 1:1 Krita equivalent
    if (b.ribbon) {
        result.warnings << QStringLiteral("%1: CSP 'Ribbon' continuous stroke mode is approximated with stamp spacing.").arg(b.name);
    }
    if (b.useWaterEdge) {
        result.warnings << QStringLiteral("%1: CSP 'Watercolor Edge' post-stroke fringe is not natively supported by Krita.").arg(b.name);
    }
    if (b.useTaperIn || b.useTaperOut) {
        result.warnings << QStringLiteral("%1: CSP post-stroke 'Starting and Ending' taper is not natively supported by Krita.").arg(b.name);
    }

    // 15. Finalize preset identity & thumbnail
    preset->setName(b.name);
    preset->setFilename(QStringLiteral("csp_%1.kpp").arg(stem));
    preset->setImage(generatePresetThumbnail(b, useColorSmudge));
    preset->setValid(true);
    preset->setDirty(false);

    result.preset = preset;
    result.ok = true;
    return result;
}

bool KisSutToKritaConverter::exportToBundle(const QVector<KisSutBrush> &sutBrushes,
                                            const QString &bundlePath,
                                            const QString &bundleName,
                                            const QString &tagName,
                                            int *outExportedCount,
                                            QString *outError)
{
    if (outExportedCount) {
        *outExportedCount = 0;
    }
    if (sutBrushes.isEmpty()) {
        if (outError) {
            *outError = QStringLiteral("No brushes to export.");
        }
        return false;
    }

    QScopedPointer<KoStore> store(
        KoStore::createStore(bundlePath, KoStore::Write, "application/x-krita-resourcebundle", KoStore::Zip));
    if (!store || store->bad()) {
        if (outError) {
            *outError = QStringLiteral("Could not create bundle store at %1").arg(bundlePath);
        }
        return false;
    }

    KoResourceBundle bundle(bundlePath);
    bundle.setMetaData(KisResourceStorage::s_meta_name, bundleName);
    bundle.setMetaData(KisResourceStorage::s_meta_author, QStringLiteral("Clip Studio Paint Import"));
    bundle.setMetaData(KisResourceStorage::s_meta_description,
                       QStringLiteral("Imported Clip Studio Paint brushes converted to Krita presets."));
    bundle.setMetaData(KisResourceStorage::s_meta_license, QStringLiteral("Custom"));
    const QString today = QLocale::c().toString(QDate::currentDate(), QStringLiteral("dd/MM/yyyy"));
    bundle.setMetaData(KisResourceStorage::s_meta_creation_date, today);
    bundle.setMetaData(KisResourceStorage::s_meta_dc_date, today);

    KisTagSP mainTag(new KisTag());
    mainTag->setUrl(tagName);
    mainTag->setName(tagName);
    mainTag->setComment(QStringLiteral("Imported from Clip Studio Paint"));
    mainTag->setResourceType(ResourceType::PaintOpPresets);

    // Count duplicate names so we can disambiguate with groupName or suffix
    QHash<QString, int> nameCounts;
    for (const KisSutBrush &b : sutBrushes) {
        nameCounts[b.name]++;
    }

    QSet<QString> writtenBrushes;
    QSet<QString> writtenPatterns;
    QSet<QString> writtenPresets;

    auto writeResourceToStore = [&](const QString &resType,
                                    const KoResourceSP &res,
                                    const QVector<KisTagSP> &tags,
                                    QSet<QString> &dedupSet) -> bool {
        const QString fname = res->filename();
        if (fname.isEmpty() || dedupSet.contains(fname)) {
            return true;
        }
        QByteArray bytes;
        {
            QBuffer buf(&bytes);
            buf.open(QIODevice::WriteOnly);
            if (!res->saveToDevice(&buf)) {
                return false;
            }
        }
        const QString md5 = QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Md5).toHex());
        const QString storePath = resType + QLatin1Char('/') + fname;
        if (!store->open(storePath)) {
            return false;
        }
        const qint64 written = store->write(bytes);
        store->close();
        if (written != bytes.size()) {
            return false;
        }
        dedupSet.insert(fname);
        bundle.addResource(resType, storePath, tags, md5, -1, fname);
        return true;
    };

    int exported = 0;
    for (const KisSutBrush &orig : sutBrushes) {
        KisSutBrush b = orig;
        if (nameCounts.value(b.name) > 1 && !b.groupName.isEmpty()) {
            b.name = QStringLiteral("%1 (%2)").arg(b.name, b.groupName);
        }

        KisSutConvertedBrush conv = convert(b);
        if (!conv.ok || !conv.preset) {
            continue;
        }

        // Ensure unique preset filename even if same name & groupName
        QString presetFile = conv.preset->filename();
        if (writtenPresets.contains(presetFile)) {
            const QString stem = KisSutToKritaConverter::sanitizeFilenameStem(b.name);
            int idx = 2;
            do {
                presetFile = QStringLiteral("csp_%1_%2.kpp").arg(stem).arg(idx++);
            } while (writtenPresets.contains(presetFile));
            conv.preset->setFilename(presetFile);
        }

        for (const KisBrushSP &tip : conv.extractedBrushes) {
            writeResourceToStore(ResourceType::Brushes, tip, {}, writtenBrushes);
        }
        for (const KoPatternSP &pat : conv.extractedPatterns) {
            writeResourceToStore(ResourceType::Patterns, pat, {}, writtenPatterns);
        }

        QVector<KisTagSP> presetTags;
        presetTags.append(mainTag);
        if (!b.groupName.isEmpty()) {
            KisTagSP grpTag(new KisTag());
            const QString grpLabel = QStringLiteral("CSP: %1").arg(b.groupName);
            grpTag->setUrl(grpLabel);
            grpTag->setName(grpLabel);
            grpTag->setComment(grpLabel);
            grpTag->setResourceType(ResourceType::PaintOpPresets);
            presetTags.append(grpTag);
        }

        if (writeResourceToStore(ResourceType::PaintOpPresets, conv.preset, presetTags, writtenPresets)) {
            exported++;
        }
    }

    // Generate bundle preview thumbnail
    QImage preview(256, 256, QImage::Format_ARGB32);
    preview.fill(QColor(36, 40, 50));
    {
        QPainter p(&preview);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::white);
        QFont f = p.font();
        f.setPixelSize(28);
        f.setBold(true);
        p.setFont(f);
        p.drawText(QRect(16, 60, 224, 60), Qt::AlignCenter, QStringLiteral("Clip Studio"));
        f.setPixelSize(18);
        f.setBold(false);
        p.setFont(f);
        p.drawText(QRect(16, 125, 224, 40), Qt::AlignCenter, QStringLiteral("%1 Brushes").arg(exported));
        p.end();
    }
    QByteArray prevBytes;
    {
        QBuffer buf(&prevBytes);
        buf.open(QIODevice::WriteOnly);
        preview.save(&buf, "PNG");
    }
    if (store->open(QStringLiteral("preview.png"))) {
        store->write(prevBytes);
        store->close();
    }

    bundle.saveManifest(store);
    bundle.saveMetadata(store);
    store->finalize();

    if (outExportedCount) {
        *outExportedCount = exported;
    }
    if (exported == 0 && outError && outError->isEmpty()) {
        *outError = QStringLiteral("No brushes could be converted (check that Krita paintop plugins are loaded via KRITA_PLUGIN_PATH).");
    }
    return exported > 0;
}
