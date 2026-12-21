/*
 * SPDX-FileCopyrightText: 2026 Krita Contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef KIS_SUT_PARSER_H
#define KIS_SUT_PARSER_H

#include <QByteArray>
#include <QImage>
#include <QString>
#include <QStringList>
#include <QVector>

struct KisSutCurvePoint {
    double x = 0.0;
    double y = 0.0;
};

struct KisSutEffector {
    bool valid = false;

    bool pressureEnabled = false;
    bool tiltEnabled = false;
    bool velocityEnabled = false;
    bool randomEnabled = false;

    int pressureMin = 0; // 0..100
    int tiltMin = 0;     // 0..100
    int velocityMin = 0; // 0..100
    int randomMin = 0;   // 0..100
    int tiltMaxScale = 100;

    QVector<KisSutCurvePoint> pressureCurve;
    QVector<KisSutCurvePoint> tiltCurve;
    QVector<KisSutCurvePoint> velocityCurve;

    bool hasAnyEnabled() const
    {
        return pressureEnabled || tiltEnabled || velocityEnabled || randomEnabled;
    }
};

struct KisSutMaterialImage {
    QString cspPath;
    QString name;
    QImage image;
    bool fromThumbnailFallback = false;
};

struct KisSutBrush {
    int nodeId = 0;
    int variantId = 0;
    QString name;
    QString groupName;
    QImage customIcon;

    // Core stroke properties
    double brushSize = 10.0;
    int opacity = 100; // 0..100
    int compositeMode = 0;
    int antiAlias = 2; // 0=none, 1=weak, 2=medium, 3=strong

    // Ink / flow / hardness / tip geometry
    int brushFlow = 100; // 0..100 ("Brush density")
    bool adjustFlowByInterval = false;
    bool blendPatternByDarken = false; // CSP "Blend brush tips with darken" / buildup vs wash
    int hardness = 100;                // 1..100
    double interval = 10.0;            // spacing %
    int autoIntervalType = 0;          // 0=fixed, 1=narrow, 2=normal, 3=wide
    bool continuousPlot = false;
    int thickness = 100;               // 1..1000 (100 = 1:1 aspect ratio)
    bool verticalThickness = true;
    double rotation = 0.0;             // degrees
    int rotationEffector = 0;          // bitmask: 0x10=line dir, 0x20=pen tilt dir, 0x40=pen rot/init dir, 0x80=random
    int rotationRandomScale = 100;     // 0..100

    // Brush tips
    bool usePatternImage = false;
    int patternOrderType = 0; // 0=repeat, 1=reverse, 2=random, 3=random(no repeat) / stroke
    int patternReverseHorizontal = 0; // 0=none, 1=flip, 2=random, 3=alternate
    int patternReverseVertical = 0;
    QStringList tipPaths;
    QVector<KisSutMaterialImage> tipImages;

    // Paper texture
    bool hasTexture = false;
    QString texturePath;
    KisSutMaterialImage textureImage;
    int textureCompositeMode = 0;
    bool textureReverseDensity = false;
    double textureScale = 100.0; // %
    double textureRotate = 0.0;  // degrees
    int textureBrightness = 0;   // -100..100
    int textureContrast = 0;     // -100..100
    int textureDensity = 50;     // 0..100
    bool textureForPlot = false;
    bool textureStressDensity = false;

    // Color mixing (Watercolor / Paint & Apply)
    bool useWaterColor = false;
    int waterColorMode = 0; // 0=Blend, 1=Running color, 2=Smear
    int mixColor = 50;      // Amount of paint (0..100)
    int mixAlpha = 50;      // Density of paint (0..100)
    int mixColorExtension = 10; // Color stretch (0..100)
    int colorMixingMode = 0;    // 0=Standard, 1=Perceptual

    // Spray / Scatter
    bool useSpray = false;
    double spraySize = 5.0; // particle size
    int sprayDensity = 5;   // 1..10
    int sprayBias = 0;      // -100..100
    double rotationInSpray = 0.0;
    int rotationEffectorInSpray = 0;
    int rotationRandomInSpray = 100;

    // Color jitter
    bool changePatternColor = false;
    int subColorMix = 0;
    int hueChange = 0;
    int saturationChange = 0;
    int valueChange = 0;
    bool changeStrokeColor = false;
    int strokeHueChange = 0;
    int strokeSaturationChange = 0;
    int strokeValueChange = 0;

    // Dual brush
    bool dualEnabled = false;
    int dualCompositeMode = 0;
    double dualSize = 10.0;
    bool dualSizeSync = true;
    int dualFlow = 100;
    int dualHardness = 100;
    double dualInterval = 10.0;
    int dualAutoIntervalType = 0;
    int dualThickness = 100;
    double dualRotation = 0.0;
    int dualRotationEffector = 0;
    int dualRotationRandomScale = 100;
    bool dualUsePatternImage = false;
    int dualPatternOrderType = 0;
    QStringList dualTipPaths;
    QVector<KisSutMaterialImage> dualTipImages;

    // CSP-specific features (Ribbon, Watercolor Edge, Starting & Ending Taper)
    bool ribbon = false;
    bool useWaterEdge = false;
    double waterEdgeRadius = 3.0;
    int waterEdgeAlpha = 25;
    int waterEdgeDarkness = 30;
    double waterEdgeBlur = 2.0;
    bool waterEdgeAfterDrag = true;
    bool useTaperIn = false;
    double taperInLength = 40.0;
    bool useTaperOut = false;
    double taperOutLength = 40.0;

    // Dynamics effectors
    KisSutEffector sizeEffector;
    KisSutEffector opacityEffector;
    KisSutEffector flowEffector;
    KisSutEffector thicknessEffector;
    KisSutEffector intervalEffector;
    KisSutEffector textureDensityEffector;
    KisSutEffector mixColorEffector;
    KisSutEffector mixAlphaEffector;
    KisSutEffector spraySizeEffector;
    KisSutEffector sprayDensityEffector;
    KisSutEffector subColorMixEffector;
    KisSutEffector hueChangeEffector;
    KisSutEffector saturationChangeEffector;
    KisSutEffector valueChangeEffector;

    KisSutEffector dualSizeEffector;
    KisSutEffector dualFlowEffector;
    KisSutEffector dualThicknessEffector;
    KisSutEffector dualIntervalEffector;
};

struct KisSutParseResult {
    bool ok = false;
    QString errorMessage;
    QVector<KisSutBrush> brushes;
    QStringList warnings;
};

class KisSutParser
{
public:
    /**
     * Parses a Clip Studio Paint .sut file (single/multi subtool) or
     * EditImageTool.todb database.
     *
     * @param filePath Path to the .sut or .todb SQLite file.
     * @param extraMaterialSearchRoots Optional directories to search for external
     *        material UUIDs (e.g. CSP ProgramData Material/Install directories).
     */
    static KisSutParseResult parseFile(const QString &filePath,
                                       const QStringList &extraMaterialSearchRoots = QStringList());

    /**
     * Parses a CSP big-endian Effector binary blob (Pressure/Tilt/Velocity/Random + curves).
     */
    static KisSutEffector parseEffectorBlob(const QByteArray &blob);

    /**
     * Parses a CSP BrushPatternImageArray / TextureImage / DualPatternImageArray binary blob
     * into its list of material paths (UTF-16LE entries).
     */
    static QStringList parsePatternImageArray(const QByteArray &blob);

    /**
     * Extracts a tip or texture QImage from a MaterialFile.FileData blob
     * (raw PNG, uncompressed TAR archive containing PNG / unencrypted CSFCHUNK .layer / thumbnail.png).
     */
    static QImage extractImageFromMaterialData(const QByteArray &fileData,
                                               bool *usedThumbnailFallback = nullptr);

    /**
     * Decodes an unencrypted CSFCHUNK (.layer / .clip) raster blob if present.
     * Returns a null QImage if not a CSFCHUNK or if unsupported/protected.
     */
    static QImage decodeCsfChunkLayer(const QByteArray &data);

    /**
     * Infers local Clip Studio Material directories adjacent to a .todb file
     * (e.g. inside a Windows or Wine CELSYS prefix).
     */
    static QStringList inferMaterialRootsForFile(const QString &filePath);
};

#endif // KIS_SUT_PARSER_H
