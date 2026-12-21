/*
 * SPDX-FileCopyrightText: 2026 Krita Contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef KIS_CSP_BRUSH_OPTION_DATA_H
#define KIS_CSP_BRUSH_OPTION_DATA_H

#include <QPointF>
#include <QString>
#include <QStringList>
#include <QVector>

class KisPropertiesConfiguration;
class KisPaintInformation;

/**
 * Clip Studio Paint per-parameter Dynamics (Effector):
 * Mirrors CSP's [Dynamics] popup attached to individual brush sliders
 * (Pen Pressure, Tilt, Velocity, Random + Min % + Curve).
 */
struct KisCspDynamics {
    bool pressureEnabled = false;
    bool tiltEnabled = false;
    bool velocityEnabled = false;
    bool randomEnabled = false;

    double pressureMin = 0.0;  // 0..100 %
    double tiltMin = 0.0;      // 0..100 %
    double velocityMin = 0.0;  // 0..100 %
    double randomMin = 0.0;    // 0..100 %
    double tiltMaxScale = 100.0;

    // Curve strings in KisCubicCurve format ("0,0;1,1;")
    QString pressureCurve = QStringLiteral("0,0;1,1;");
    QString tiltCurve = QStringLiteral("0,0;1,1;");
    QString velocityCurve = QStringLiteral("0,0;1,1;");

    bool hasAnyEnabled() const
    {
        return pressureEnabled || tiltEnabled || velocityEnabled || randomEnabled;
    }

    /**
     * Evaluates the combined dynamics multiplier in [0, 1] (or slightly above if tiltMaxScale > 100)
     * given the current stylus input and a uniform random value in [0, 1].
     */
    double evaluate(const KisPaintInformation &info, double rand01) const;

    void read(const KisPropertiesConfiguration *cfg, const QString &prefix);
    void write(KisPropertiesConfiguration *cfg, const QString &prefix) const;

    static double evalCurveString(const QString &curveStr, double x);
};

/**
 * Complete Clip Studio Paint brush engine configuration (Sub Tool Detail model).
 */
struct KisCspBrushData {
    // --- 1. Brush Size ---
    double brushSize = 20.0; // px
    KisCspDynamics sizeDynamics;

    // --- 2. Ink & Color Mixing ---
    double opacity = 100.0; // 0..100 %
    KisCspDynamics opacityDynamics;
    QString compositeOpId = QStringLiteral("normal");
    bool eraserMode = false;

    bool colorMixEnabled = false;
    int colorMixMode = 0; // 0=Blend, 1=Running color, 2=Smear
    double amountOfPaint = 50.0; // 0..100 %
    KisCspDynamics amountOfPaintDynamics;
    double densityOfPaint = 50.0; // 0..100 %
    KisCspDynamics densityOfPaintDynamics;
    double colorStretch = 20.0; // 0..100 %
    bool perceptualMixing = false; // CSP v2+ perceptual (OKLab) mixing

    // --- 3. Anti-aliasing ---
    int antiAlias = 2; // 0=None, 1=Weak, 2=Medium, 3=Strong

    // --- 4. Brush Tip ---
    int tipMode = 0; // 0=Circle, 1=Material
    QString tipFilename; // linked Krita brush filename (.png or .gih)
    QString tipMd5;
    double hardness = 100.0; // 1..100 %
    double thickness = 100.0; // 1..1000 % (100 = 1:1)
    bool verticalThickness = true;
    KisCspDynamics thicknessDynamics;

    double angle = 0.0; // degrees 0..360
    int angleDynamicsMode = 0; // bitmask: 0x10=LineDir, 0x20=TiltDir, 0x40=PenRot, 0x80=Random
    double angleRandomScale = 100.0; // 0..100 %

    double brushDensity = 100.0; // 1..100 % (flow)
    KisCspDynamics brushDensityDynamics;
    bool adjustDensityByGap = false;
    bool dualColorTint = false; // Map black->FG, white->BG on grayscale tips

    int tipOrderMode = 0; // 0=Repeat, 1=Reverse, 2=Random, 3=Random (no repeat)
    int flipHorizontal = 0; // 0=None, 1=Flip, 2=Random, 3=Alternate
    int flipVertical = 0;

    // --- 5. Spraying Effect ---
    bool sprayEnabled = false;
    double sprayParticleSize = 5.0; // px
    KisCspDynamics sprayParticleSizeDynamics;
    int sprayParticleDensity = 5; // 1..10
    KisCspDynamics sprayParticleDensityDynamics;
    double sprayDeviation = 0.0; // -100..+100 (radial bias)
    double sprayAngle = 0.0;
    int sprayAngleDynamicsMode = 0;
    double sprayAngleRandomScale = 100.0;

    // --- 6. Stroke ---
    int gapMode = 2; // 0=Fixed, 1=Narrow, 2=Normal, 3=Wide
    double gapPercent = 10.0; // % of brush diameter when Fixed
    KisCspDynamics gapDynamics;
    bool ribbonEnabled = false; // Continuous warped ribbon along stroke
    bool continuousSpray = false; // Airbrush-like timed spraying
    bool blendTipsWithDarken = false; // True=buildup per dab, False=CSP wash-like stroke alpha

    // --- 7. Texture ---
    bool textureEnabled = false;
    QString textureFilename;
    QString textureMd5;
    double textureDensity = 50.0; // 0..100 %
    KisCspDynamics textureDensityDynamics;
    double textureScale = 100.0; // %
    double textureRotation = 0.0; // degrees
    int textureMode = 0; // 0=Multiply, 1=Subtract, 2=CompareDensity, 3=Height, 4=Overlay, 5=ColorBurn
    bool textureInvert = false;
    bool textureStressDensity = false; // CSP "Emphasize density"
    double textureBrightness = 0.0; // -100..100
    double textureContrast = 0.0;   // -100..100
    bool textureApplyPerDab = false;

    // --- 8. 2-Brush Shape (Dual Brush, CSP v1.10+) ---
    bool dualEnabled = false;
    int dualCombineMode = 0; // 0=Multiply, 1=Subtract, 2=Darken, 3=Height, 4=Overlay, 5=ColorBurn
    int dualTipMode = 0; // 0=Circle, 1=Material
    QString dualTipFilename;
    QString dualTipMd5;
    double dualSize = 20.0; // px
    bool dualSizeSync = true; // Link to main brush size
    KisCspDynamics dualSizeDynamics;
    double dualHardness = 100.0; // 1..100 %
    double dualThickness = 100.0; // 1..1000 %
    KisCspDynamics dualThicknessDynamics;
    double dualAngle = 0.0; // degrees
    int dualAngleDynamicsMode = 0;
    double dualAngleRandomScale = 100.0;
    double dualDensity = 100.0; // 1..100 %
    KisCspDynamics dualDensityDynamics;
    int dualGapMode = 2; // 0=Fixed, 1=Narrow, 2=Normal, 3=Wide
    double dualGapPercent = 10.0;
    int dualTipOrderMode = 0;

    // --- 9. Watercolor Edge ---
    bool watercolorEdgeEnabled = false;
    double watercolorEdgeRadius = 3.0; // px
    double watercolorEdgeAlpha = 25.0; // 0..100 %
    double watercolorEdgeDarkness = 30.0; // 0..100 %
    double watercolorEdgeBlur = 2.0; // px
    bool watercolorEdgeAfterDrag = true;

    // --- 10. Starting and Ending Taper ---
    bool taperInEnabled = false;
    double taperInLength = 40.0; // px
    bool taperOutEnabled = false;
    double taperOutLength = 40.0; // px
    double taperMinPercent = 0.0; // 0..100 %
    bool taperAffectsSize = true;
    bool taperAffectsDensity = false;

    // --- 11. Color Jitter ---
    bool jitterPerTipEnabled = false;
    double subColorMix = 0.0; // 0..100 % ("Mix with sub color")
    KisCspDynamics subColorMixDynamics;
    double tipHueJitter = 0.0; // 0..180
    KisCspDynamics tipHueDynamics;
    double tipSatJitter = 0.0; // 0..100
    KisCspDynamics tipSatDynamics;
    double tipLumJitter = 0.0; // 0..100
    KisCspDynamics tipLumDynamics;
    bool jitterPerStrokeEnabled = false;
    double strokeHueJitter = 0.0;
    double strokeSatJitter = 0.0;
    double strokeLumJitter = 0.0;

    void read(const KisPropertiesConfiguration *cfg);
    void write(KisPropertiesConfiguration *cfg) const;

    static KisCspBrushData createDefault();
};

#endif // KIS_CSP_BRUSH_OPTION_DATA_H
