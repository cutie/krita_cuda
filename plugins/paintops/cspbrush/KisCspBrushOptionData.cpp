/*
 * SPDX-FileCopyrightText: 2026 Krita Contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "KisCspBrushOptionData.h"

#include <brushengine/kis_paint_information.h>
#include <kis_cubic_curve.h>
#include <kis_properties_configuration.h>

#include <QtMath>
#include <algorithm>

double KisCspDynamics::evalCurveString(const QString &curveStr, double x)
{
    const double cx = qBound(0.0, x, 1.0);
    if (curveStr.isEmpty() || curveStr == QLatin1String("0,0;1,1;")) {
        return cx;
    }

    KisCubicCurve curve(curveStr);
    const QVector<qreal> lut = curve.floatTransfer(256);
    if (lut.size() < 2) {
        return cx;
    }
    const double fIdx = cx * double(lut.size() - 1);
    const int i0 = qBound(0, int(std::floor(fIdx)), lut.size() - 2);
    const double frac = fIdx - i0;
    return qBound(0.0, lut[i0] * (1.0 - frac) + lut[i0 + 1] * frac, 1.0);
}

double KisCspDynamics::evaluate(const KisPaintInformation &info, double rand01) const
{
    double mult = 1.0;

    if (pressureEnabled) {
        const double p = qBound(0.0, info.pressure(), 1.0);
        const double c = evalCurveString(pressureCurve, p);
        const double minF = qBound(0.0, pressureMin / 100.0, 1.0);
        mult *= (minF + (1.0 - minF) * c);
    }

    if (tiltEnabled) {
        // CSP tilt: 0 = pen vertical (90 deg elevation), 1 = pen completely tilted (0 deg elevation)
        const double elev = KisPaintInformation::tiltElevation(info, 60.0, 60.0, true);
        const double cspTilt = qBound(0.0, 1.0 - elev, 1.0);
        const double c = evalCurveString(tiltCurve, cspTilt);
        const double minF = qBound(0.0, tiltMin / 100.0, 1.0);
        const double maxF = qBound(0.1, tiltMaxScale / 100.0, 5.0);
        mult *= (minF + (maxF - minF) * c);
    }

    if (velocityEnabled) {
        const double spd = qMax(0.0, info.drawingSpeed());
        const double normSpd = qBound(0.0, spd / 2.5, 1.0);
        const double c = evalCurveString(velocityCurve, normSpd);
        const double minF = qBound(0.0, velocityMin / 100.0, 1.0);
        mult *= (minF + (1.0 - minF) * c);
    }

    if (randomEnabled) {
        const double minF = qBound(0.0, randomMin / 100.0, 1.0);
        mult *= (minF + (1.0 - minF) * qBound(0.0, rand01, 1.0));
    }

    return qMax(0.0, mult);
}

void KisCspDynamics::read(const KisPropertiesConfiguration *cfg, const QString &prefix)
{
    if (!cfg) {
        return;
    }
    pressureEnabled = cfg->getBool(prefix + QStringLiteral("PressureEnabled"), pressureEnabled);
    tiltEnabled     = cfg->getBool(prefix + QStringLiteral("TiltEnabled"), tiltEnabled);
    velocityEnabled = cfg->getBool(prefix + QStringLiteral("VelocityEnabled"), velocityEnabled);
    randomEnabled   = cfg->getBool(prefix + QStringLiteral("RandomEnabled"), randomEnabled);

    pressureMin  = cfg->getDouble(prefix + QStringLiteral("PressureMin"), pressureMin);
    tiltMin      = cfg->getDouble(prefix + QStringLiteral("TiltMin"), tiltMin);
    velocityMin  = cfg->getDouble(prefix + QStringLiteral("VelocityMin"), velocityMin);
    randomMin    = cfg->getDouble(prefix + QStringLiteral("RandomMin"), randomMin);
    tiltMaxScale = cfg->getDouble(prefix + QStringLiteral("TiltMaxScale"), tiltMaxScale);

    pressureCurve = cfg->getString(prefix + QStringLiteral("PressureCurve"), pressureCurve);
    tiltCurve     = cfg->getString(prefix + QStringLiteral("TiltCurve"), tiltCurve);
    velocityCurve = cfg->getString(prefix + QStringLiteral("VelocityCurve"), velocityCurve);
}

void KisCspDynamics::write(KisPropertiesConfiguration *cfg, const QString &prefix) const
{
    if (!cfg) {
        return;
    }
    cfg->setProperty(prefix + QStringLiteral("PressureEnabled"), pressureEnabled);
    cfg->setProperty(prefix + QStringLiteral("TiltEnabled"), tiltEnabled);
    cfg->setProperty(prefix + QStringLiteral("VelocityEnabled"), velocityEnabled);
    cfg->setProperty(prefix + QStringLiteral("RandomEnabled"), randomEnabled);

    cfg->setProperty(prefix + QStringLiteral("PressureMin"), pressureMin);
    cfg->setProperty(prefix + QStringLiteral("TiltMin"), tiltMin);
    cfg->setProperty(prefix + QStringLiteral("VelocityMin"), velocityMin);
    cfg->setProperty(prefix + QStringLiteral("RandomMin"), randomMin);
    cfg->setProperty(prefix + QStringLiteral("TiltMaxScale"), tiltMaxScale);

    cfg->setProperty(prefix + QStringLiteral("PressureCurve"), pressureCurve);
    cfg->setProperty(prefix + QStringLiteral("TiltCurve"), tiltCurve);
    cfg->setProperty(prefix + QStringLiteral("VelocityCurve"), velocityCurve);
}

KisCspBrushData KisCspBrushData::createDefault()
{
    KisCspBrushData d;
    d.brushSize = 20.0;
    d.sizeDynamics.pressureEnabled = true;
    d.sizeDynamics.pressureMin = 0.0;
    d.hardness = 100.0;
    d.antiAlias = 2;
    d.gapMode = 2;
    d.gapPercent = 10.0;
    return d;
}

void KisCspBrushData::read(const KisPropertiesConfiguration *cfg)
{
    if (!cfg) {
        return;
    }
    brushSize = qMax(0.5, cfg->getDouble(QStringLiteral("Csp/BrushSize"), brushSize));
    sizeDynamics.read(cfg, QStringLiteral("Csp/SizeDyn/"));

    opacity = qBound(1.0, cfg->getDouble(QStringLiteral("Csp/Opacity"), opacity), 100.0);
    opacityDynamics.read(cfg, QStringLiteral("Csp/OpacityDyn/"));
    compositeOpId = cfg->getString(QStringLiteral("CompositeOp"), cfg->getString(QStringLiteral("Csp/CompositeOp"), compositeOpId));
    eraserMode = cfg->getBool(QStringLiteral("EraserMode"), cfg->getBool(QStringLiteral("Csp/EraserMode"), eraserMode));

    colorMixEnabled = cfg->getBool(QStringLiteral("Csp/ColorMixEnabled"), colorMixEnabled);
    colorMixMode = cfg->getInt(QStringLiteral("Csp/ColorMixMode"), colorMixMode);
    amountOfPaint = qBound(0.0, cfg->getDouble(QStringLiteral("Csp/AmountOfPaint"), amountOfPaint), 100.0);
    amountOfPaintDynamics.read(cfg, QStringLiteral("Csp/AmountOfPaintDyn/"));
    densityOfPaint = qBound(0.0, cfg->getDouble(QStringLiteral("Csp/DensityOfPaint"), densityOfPaint), 100.0);
    densityOfPaintDynamics.read(cfg, QStringLiteral("Csp/DensityOfPaintDyn/"));
    colorStretch = qBound(0.0, cfg->getDouble(QStringLiteral("Csp/ColorStretch"), colorStretch), 100.0);
    perceptualMixing = cfg->getBool(QStringLiteral("Csp/PerceptualMixing"), perceptualMixing);

    antiAlias = qBound(0, cfg->getInt(QStringLiteral("Csp/AntiAlias"), antiAlias), 3);

    tipMode = qBound(0, cfg->getInt(QStringLiteral("Csp/TipMode"), tipMode), 1);
    tipFilename = cfg->getString(QStringLiteral("Csp/TipFilename"), tipFilename);
    tipMd5 = cfg->getString(QStringLiteral("Csp/TipMd5"), tipMd5);
    hardness = qBound(1.0, cfg->getDouble(QStringLiteral("Csp/Hardness"), hardness), 100.0);
    thickness = qBound(1.0, cfg->getDouble(QStringLiteral("Csp/Thickness"), thickness), 1000.0);
    verticalThickness = cfg->getBool(QStringLiteral("Csp/VerticalThickness"), verticalThickness);
    thicknessDynamics.read(cfg, QStringLiteral("Csp/ThicknessDyn/"));

    angle = cfg->getDouble(QStringLiteral("Csp/Angle"), angle);
    angleDynamicsMode = cfg->getInt(QStringLiteral("Csp/AngleDynamicsMode"), angleDynamicsMode);
    angleRandomScale = qBound(0.0, cfg->getDouble(QStringLiteral("Csp/AngleRandomScale"), angleRandomScale), 100.0);

    brushDensity = qBound(1.0, cfg->getDouble(QStringLiteral("Csp/BrushDensity"), brushDensity), 100.0);
    brushDensityDynamics.read(cfg, QStringLiteral("Csp/BrushDensityDyn/"));
    adjustDensityByGap = cfg->getBool(QStringLiteral("Csp/AdjustDensityByGap"), adjustDensityByGap);
    dualColorTint = cfg->getBool(QStringLiteral("Csp/DualColorTint"), dualColorTint);

    tipOrderMode = qBound(0, cfg->getInt(QStringLiteral("Csp/TipOrderMode"), tipOrderMode), 3);
    flipHorizontal = qBound(0, cfg->getInt(QStringLiteral("Csp/FlipHorizontal"), flipHorizontal), 3);
    flipVertical = qBound(0, cfg->getInt(QStringLiteral("Csp/FlipVertical"), flipVertical), 3);

    sprayEnabled = cfg->getBool(QStringLiteral("Csp/SprayEnabled"), sprayEnabled);
    sprayParticleSize = qMax(0.5, cfg->getDouble(QStringLiteral("Csp/SprayParticleSize"), sprayParticleSize));
    sprayParticleSizeDynamics.read(cfg, QStringLiteral("Csp/SprayParticleSizeDyn/"));
    sprayParticleDensity = qBound(1, cfg->getInt(QStringLiteral("Csp/SprayParticleDensity"), sprayParticleDensity), 10);
    sprayParticleDensityDynamics.read(cfg, QStringLiteral("Csp/SprayParticleDensityDyn/"));
    sprayDeviation = qBound(-100.0, cfg->getDouble(QStringLiteral("Csp/SprayDeviation"), sprayDeviation), 100.0);
    sprayAngle = cfg->getDouble(QStringLiteral("Csp/SprayAngle"), sprayAngle);
    sprayAngleDynamicsMode = cfg->getInt(QStringLiteral("Csp/SprayAngleDynamicsMode"), sprayAngleDynamicsMode);
    sprayAngleRandomScale = qBound(0.0, cfg->getDouble(QStringLiteral("Csp/SprayAngleRandomScale"), sprayAngleRandomScale), 100.0);

    gapMode = qBound(0, cfg->getInt(QStringLiteral("Csp/GapMode"), gapMode), 3);
    gapPercent = qBound(0.5, cfg->getDouble(QStringLiteral("Csp/GapPercent"), gapPercent), 1000.0);
    gapDynamics.read(cfg, QStringLiteral("Csp/GapDyn/"));
    ribbonEnabled = cfg->getBool(QStringLiteral("Csp/RibbonEnabled"), ribbonEnabled);
    continuousSpray = cfg->getBool(QStringLiteral("Csp/ContinuousSpray"), continuousSpray);
    blendTipsWithDarken = cfg->getBool(QStringLiteral("Csp/BlendTipsWithDarken"), blendTipsWithDarken);

    textureEnabled = cfg->getBool(QStringLiteral("Csp/TextureEnabled"), textureEnabled);
    textureFilename = cfg->getString(QStringLiteral("Csp/TextureFilename"), textureFilename);
    textureMd5 = cfg->getString(QStringLiteral("Csp/TextureMd5"), textureMd5);
    textureDensity = qBound(0.0, cfg->getDouble(QStringLiteral("Csp/TextureDensity"), textureDensity), 100.0);
    textureDensityDynamics.read(cfg, QStringLiteral("Csp/TextureDensityDyn/"));
    textureScale = qBound(1.0, cfg->getDouble(QStringLiteral("Csp/TextureScale"), textureScale), 1000.0);
    textureRotation = cfg->getDouble(QStringLiteral("Csp/TextureRotation"), textureRotation);
    textureMode = qBound(0, cfg->getInt(QStringLiteral("Csp/TextureMode"), textureMode), 5);
    textureInvert = cfg->getBool(QStringLiteral("Csp/TextureInvert"), textureInvert);
    textureStressDensity = cfg->getBool(QStringLiteral("Csp/TextureStressDensity"), textureStressDensity);
    textureBrightness = qBound(-100.0, cfg->getDouble(QStringLiteral("Csp/TextureBrightness"), textureBrightness), 100.0);
    textureContrast = qBound(-100.0, cfg->getDouble(QStringLiteral("Csp/TextureContrast"), textureContrast), 100.0);
    textureApplyPerDab = cfg->getBool(QStringLiteral("Csp/TextureApplyPerDab"), textureApplyPerDab);

    // 2-Brush Shape (Dual Brush)
    dualEnabled = cfg->getBool(QStringLiteral("Csp/DualEnabled"), dualEnabled);
    dualCombineMode = qBound(0, cfg->getInt(QStringLiteral("Csp/DualCombineMode"), dualCombineMode), 5);
    dualTipMode = qBound(0, cfg->getInt(QStringLiteral("Csp/DualTipMode"), dualTipMode), 1);
    dualTipFilename = cfg->getString(QStringLiteral("Csp/DualTipFilename"), dualTipFilename);
    dualTipMd5 = cfg->getString(QStringLiteral("Csp/DualTipMd5"), dualTipMd5);
    dualSize = qMax(0.5, cfg->getDouble(QStringLiteral("Csp/DualSize"), dualSize));
    dualSizeSync = cfg->getBool(QStringLiteral("Csp/DualSizeSync"), dualSizeSync);
    dualSizeDynamics.read(cfg, QStringLiteral("Csp/DualSizeDyn/"));
    dualHardness = qBound(1.0, cfg->getDouble(QStringLiteral("Csp/DualHardness"), dualHardness), 100.0);
    dualThickness = qBound(1.0, cfg->getDouble(QStringLiteral("Csp/DualThickness"), dualThickness), 1000.0);
    dualThicknessDynamics.read(cfg, QStringLiteral("Csp/DualThicknessDyn/"));
    dualAngle = cfg->getDouble(QStringLiteral("Csp/DualAngle"), dualAngle);
    dualAngleDynamicsMode = cfg->getInt(QStringLiteral("Csp/DualAngleDynamicsMode"), dualAngleDynamicsMode);
    dualAngleRandomScale = qBound(0.0, cfg->getDouble(QStringLiteral("Csp/DualAngleRandomScale"), dualAngleRandomScale), 100.0);
    dualDensity = qBound(1.0, cfg->getDouble(QStringLiteral("Csp/DualDensity"), dualDensity), 100.0);
    dualDensityDynamics.read(cfg, QStringLiteral("Csp/DualDensityDyn/"));
    dualGapMode = qBound(0, cfg->getInt(QStringLiteral("Csp/DualGapMode"), dualGapMode), 3);
    dualGapPercent = qBound(0.5, cfg->getDouble(QStringLiteral("Csp/DualGapPercent"), dualGapPercent), 1000.0);
    dualTipOrderMode = qBound(0, cfg->getInt(QStringLiteral("Csp/DualTipOrderMode"), dualTipOrderMode), 3);

    watercolorEdgeEnabled = cfg->getBool(QStringLiteral("Csp/WatercolorEdgeEnabled"), watercolorEdgeEnabled);
    watercolorEdgeRadius = qBound(0.5, cfg->getDouble(QStringLiteral("Csp/WatercolorEdgeRadius"), watercolorEdgeRadius), 30.0);
    watercolorEdgeAlpha = qBound(0.0, cfg->getDouble(QStringLiteral("Csp/WatercolorEdgeAlpha"), watercolorEdgeAlpha), 100.0);
    watercolorEdgeDarkness = qBound(0.0, cfg->getDouble(QStringLiteral("Csp/WatercolorEdgeDarkness"), watercolorEdgeDarkness), 100.0);
    watercolorEdgeBlur = qBound(0.0, cfg->getDouble(QStringLiteral("Csp/WatercolorEdgeBlur"), watercolorEdgeBlur), 20.0);
    watercolorEdgeAfterDrag = cfg->getBool(QStringLiteral("Csp/WatercolorEdgeAfterDrag"), watercolorEdgeAfterDrag);

    taperInEnabled = cfg->getBool(QStringLiteral("Csp/TaperInEnabled"), taperInEnabled);
    taperInLength = qBound(1.0, cfg->getDouble(QStringLiteral("Csp/TaperInLength"), taperInLength), 500.0);
    taperOutEnabled = cfg->getBool(QStringLiteral("Csp/TaperOutEnabled"), taperOutEnabled);
    taperOutLength = qBound(1.0, cfg->getDouble(QStringLiteral("Csp/TaperOutLength"), taperOutLength), 500.0);
    taperMinPercent = qBound(0.0, cfg->getDouble(QStringLiteral("Csp/TaperMinPercent"), taperMinPercent), 100.0);
    taperAffectsSize = cfg->getBool(QStringLiteral("Csp/TaperAffectsSize"), taperAffectsSize);
    taperAffectsDensity = cfg->getBool(QStringLiteral("Csp/TaperAffectsDensity"), taperAffectsDensity);

    jitterPerTipEnabled = cfg->getBool(QStringLiteral("Csp/JitterPerTipEnabled"), jitterPerTipEnabled);
    subColorMix = qBound(0.0, cfg->getDouble(QStringLiteral("Csp/SubColorMix"), subColorMix), 100.0);
    subColorMixDynamics.read(cfg, QStringLiteral("Csp/SubColorMixDyn/"));
    tipHueJitter = qBound(0.0, cfg->getDouble(QStringLiteral("Csp/TipHueJitter"), tipHueJitter), 180.0);
    tipHueDynamics.read(cfg, QStringLiteral("Csp/TipHueDyn/"));
    tipSatJitter = qBound(0.0, cfg->getDouble(QStringLiteral("Csp/TipSatJitter"), tipSatJitter), 100.0);
    tipSatDynamics.read(cfg, QStringLiteral("Csp/TipSatDyn/"));
    tipLumJitter = qBound(0.0, cfg->getDouble(QStringLiteral("Csp/TipLumJitter"), tipLumJitter), 100.0);
    tipLumDynamics.read(cfg, QStringLiteral("Csp/TipLumDyn/"));
    jitterPerStrokeEnabled = cfg->getBool(QStringLiteral("Csp/JitterPerStrokeEnabled"), jitterPerStrokeEnabled);
    strokeHueJitter = qBound(0.0, cfg->getDouble(QStringLiteral("Csp/StrokeHueJitter"), strokeHueJitter), 180.0);
    strokeSatJitter = qBound(0.0, cfg->getDouble(QStringLiteral("Csp/StrokeSatJitter"), strokeSatJitter), 100.0);
    strokeLumJitter = qBound(0.0, cfg->getDouble(QStringLiteral("Csp/StrokeLumJitter"), strokeLumJitter), 100.0);
}

void KisCspBrushData::write(KisPropertiesConfiguration *cfg) const
{
    if (!cfg) {
        return;
    }
    cfg->setProperty(QStringLiteral("Csp/BrushSize"), brushSize);
    sizeDynamics.write(cfg, QStringLiteral("Csp/SizeDyn/"));

    cfg->setProperty(QStringLiteral("Csp/Opacity"), opacity);
    opacityDynamics.write(cfg, QStringLiteral("Csp/OpacityDyn/"));
    cfg->setProperty(QStringLiteral("CompositeOp"), compositeOpId);
    cfg->setProperty(QStringLiteral("Csp/CompositeOp"), compositeOpId);
    cfg->setProperty(QStringLiteral("EraserMode"), eraserMode);
    cfg->setProperty(QStringLiteral("Csp/EraserMode"), eraserMode);

    cfg->setProperty(QStringLiteral("Csp/ColorMixEnabled"), colorMixEnabled);
    cfg->setProperty(QStringLiteral("Csp/ColorMixMode"), colorMixMode);
    cfg->setProperty(QStringLiteral("Csp/AmountOfPaint"), amountOfPaint);
    amountOfPaintDynamics.write(cfg, QStringLiteral("Csp/AmountOfPaintDyn/"));
    cfg->setProperty(QStringLiteral("Csp/DensityOfPaint"), densityOfPaint);
    densityOfPaintDynamics.write(cfg, QStringLiteral("Csp/DensityOfPaintDyn/"));
    cfg->setProperty(QStringLiteral("Csp/ColorStretch"), colorStretch);
    cfg->setProperty(QStringLiteral("Csp/PerceptualMixing"), perceptualMixing);

    cfg->setProperty(QStringLiteral("Csp/AntiAlias"), antiAlias);

    cfg->setProperty(QStringLiteral("Csp/TipMode"), tipMode);
    cfg->setProperty(QStringLiteral("Csp/TipFilename"), tipFilename);
    cfg->setProperty(QStringLiteral("Csp/TipMd5"), tipMd5);
    cfg->setProperty(QStringLiteral("Csp/Hardness"), hardness);
    cfg->setProperty(QStringLiteral("Csp/Thickness"), thickness);
    cfg->setProperty(QStringLiteral("Csp/VerticalThickness"), verticalThickness);
    thicknessDynamics.write(cfg, QStringLiteral("Csp/ThicknessDyn/"));

    cfg->setProperty(QStringLiteral("Csp/Angle"), angle);
    cfg->setProperty(QStringLiteral("Csp/AngleDynamicsMode"), angleDynamicsMode);
    cfg->setProperty(QStringLiteral("Csp/AngleRandomScale"), angleRandomScale);

    cfg->setProperty(QStringLiteral("Csp/BrushDensity"), brushDensity);
    brushDensityDynamics.write(cfg, QStringLiteral("Csp/BrushDensityDyn/"));
    cfg->setProperty(QStringLiteral("Csp/AdjustDensityByGap"), adjustDensityByGap);
    cfg->setProperty(QStringLiteral("Csp/DualColorTint"), dualColorTint);

    cfg->setProperty(QStringLiteral("Csp/TipOrderMode"), tipOrderMode);
    cfg->setProperty(QStringLiteral("Csp/FlipHorizontal"), flipHorizontal);
    cfg->setProperty(QStringLiteral("Csp/FlipVertical"), flipVertical);

    cfg->setProperty(QStringLiteral("Csp/SprayEnabled"), sprayEnabled);
    cfg->setProperty(QStringLiteral("Csp/SprayParticleSize"), sprayParticleSize);
    sprayParticleSizeDynamics.write(cfg, QStringLiteral("Csp/SprayParticleSizeDyn/"));
    cfg->setProperty(QStringLiteral("Csp/SprayParticleDensity"), sprayParticleDensity);
    sprayParticleDensityDynamics.write(cfg, QStringLiteral("Csp/SprayParticleDensityDyn/"));
    cfg->setProperty(QStringLiteral("Csp/SprayDeviation"), sprayDeviation);
    cfg->setProperty(QStringLiteral("Csp/SprayAngle"), sprayAngle);
    cfg->setProperty(QStringLiteral("Csp/SprayAngleDynamicsMode"), sprayAngleDynamicsMode);
    cfg->setProperty(QStringLiteral("Csp/SprayAngleRandomScale"), sprayAngleRandomScale);

    cfg->setProperty(QStringLiteral("Csp/GapMode"), gapMode);
    cfg->setProperty(QStringLiteral("Csp/GapPercent"), gapPercent);
    gapDynamics.write(cfg, QStringLiteral("Csp/GapDyn/"));
    cfg->setProperty(QStringLiteral("Csp/RibbonEnabled"), ribbonEnabled);
    cfg->setProperty(QStringLiteral("Csp/ContinuousSpray"), continuousSpray);
    cfg->setProperty(QStringLiteral("Csp/BlendTipsWithDarken"), blendTipsWithDarken);

    cfg->setProperty(QStringLiteral("Csp/TextureEnabled"), textureEnabled);
    cfg->setProperty(QStringLiteral("Csp/TextureFilename"), textureFilename);
    cfg->setProperty(QStringLiteral("Csp/TextureMd5"), textureMd5);
    cfg->setProperty(QStringLiteral("Csp/TextureDensity"), textureDensity);
    textureDensityDynamics.write(cfg, QStringLiteral("Csp/TextureDensityDyn/"));
    cfg->setProperty(QStringLiteral("Csp/TextureScale"), textureScale);
    cfg->setProperty(QStringLiteral("Csp/TextureRotation"), textureRotation);
    cfg->setProperty(QStringLiteral("Csp/TextureMode"), textureMode);
    cfg->setProperty(QStringLiteral("Csp/TextureInvert"), textureInvert);
    cfg->setProperty(QStringLiteral("Csp/TextureStressDensity"), textureStressDensity);
    cfg->setProperty(QStringLiteral("Csp/TextureBrightness"), textureBrightness);
    cfg->setProperty(QStringLiteral("Csp/TextureContrast"), textureContrast);
    cfg->setProperty(QStringLiteral("Csp/TextureApplyPerDab"), textureApplyPerDab);

    // 2-Brush Shape (Dual Brush)
    cfg->setProperty(QStringLiteral("Csp/DualEnabled"), dualEnabled);
    cfg->setProperty(QStringLiteral("Csp/DualCombineMode"), dualCombineMode);
    cfg->setProperty(QStringLiteral("Csp/DualTipMode"), dualTipMode);
    cfg->setProperty(QStringLiteral("Csp/DualTipFilename"), dualTipFilename);
    cfg->setProperty(QStringLiteral("Csp/DualTipMd5"), dualTipMd5);
    cfg->setProperty(QStringLiteral("Csp/DualSize"), dualSize);
    cfg->setProperty(QStringLiteral("Csp/DualSizeSync"), dualSizeSync);
    dualSizeDynamics.write(cfg, QStringLiteral("Csp/DualSizeDyn/"));
    cfg->setProperty(QStringLiteral("Csp/DualHardness"), dualHardness);
    cfg->setProperty(QStringLiteral("Csp/DualThickness"), dualThickness);
    dualThicknessDynamics.write(cfg, QStringLiteral("Csp/DualThicknessDyn/"));
    cfg->setProperty(QStringLiteral("Csp/DualAngle"), dualAngle);
    cfg->setProperty(QStringLiteral("Csp/DualAngleDynamicsMode"), dualAngleDynamicsMode);
    cfg->setProperty(QStringLiteral("Csp/DualAngleRandomScale"), dualAngleRandomScale);
    cfg->setProperty(QStringLiteral("Csp/DualDensity"), dualDensity);
    dualDensityDynamics.write(cfg, QStringLiteral("Csp/DualDensityDyn/"));
    cfg->setProperty(QStringLiteral("Csp/DualGapMode"), dualGapMode);
    cfg->setProperty(QStringLiteral("Csp/DualGapPercent"), dualGapPercent);
    cfg->setProperty(QStringLiteral("Csp/DualTipOrderMode"), dualTipOrderMode);

    cfg->setProperty(QStringLiteral("Csp/WatercolorEdgeEnabled"), watercolorEdgeEnabled);
    cfg->setProperty(QStringLiteral("Csp/WatercolorEdgeRadius"), watercolorEdgeRadius);
    cfg->setProperty(QStringLiteral("Csp/WatercolorEdgeAlpha"), watercolorEdgeAlpha);
    cfg->setProperty(QStringLiteral("Csp/WatercolorEdgeDarkness"), watercolorEdgeDarkness);
    cfg->setProperty(QStringLiteral("Csp/WatercolorEdgeBlur"), watercolorEdgeBlur);
    cfg->setProperty(QStringLiteral("Csp/WatercolorEdgeAfterDrag"), watercolorEdgeAfterDrag);

    cfg->setProperty(QStringLiteral("Csp/TaperInEnabled"), taperInEnabled);
    cfg->setProperty(QStringLiteral("Csp/TaperInLength"), taperInLength);
    cfg->setProperty(QStringLiteral("Csp/TaperOutEnabled"), taperOutEnabled);
    cfg->setProperty(QStringLiteral("Csp/TaperOutLength"), taperOutLength);
    cfg->setProperty(QStringLiteral("Csp/TaperMinPercent"), taperMinPercent);
    cfg->setProperty(QStringLiteral("Csp/TaperAffectsSize"), taperAffectsSize);
    cfg->setProperty(QStringLiteral("Csp/TaperAffectsDensity"), taperAffectsDensity);

    cfg->setProperty(QStringLiteral("Csp/JitterPerTipEnabled"), jitterPerTipEnabled);
    cfg->setProperty(QStringLiteral("Csp/SubColorMix"), subColorMix);
    subColorMixDynamics.write(cfg, QStringLiteral("Csp/SubColorMixDyn/"));
    cfg->setProperty(QStringLiteral("Csp/TipHueJitter"), tipHueJitter);
    tipHueDynamics.write(cfg, QStringLiteral("Csp/TipHueDyn/"));
    cfg->setProperty(QStringLiteral("Csp/TipSatJitter"), tipSatJitter);
    tipSatDynamics.write(cfg, QStringLiteral("Csp/TipSatDyn/"));
    cfg->setProperty(QStringLiteral("Csp/TipLumJitter"), tipLumJitter);
    tipLumDynamics.write(cfg, QStringLiteral("Csp/TipLumDyn/"));
    cfg->setProperty(QStringLiteral("Csp/JitterPerStrokeEnabled"), jitterPerStrokeEnabled);
    cfg->setProperty(QStringLiteral("Csp/StrokeHueJitter"), strokeHueJitter);
    cfg->setProperty(QStringLiteral("Csp/StrokeSatJitter"), strokeSatJitter);
    cfg->setProperty(QStringLiteral("Csp/StrokeLumJitter"), strokeLumJitter);
}
