/*
 * SPDX-FileCopyrightText: 2026 Krita Contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "KisCspPaintOpSettings.h"
#include "KisCspBrushOptionData.h"

#include <KisOptimizedBrushOutline.h>
#include <KisResourceTypes.h>
#include <KisResourcesInterface.h>
#include <KoCompositeOpRegistry.h>
#include <KoPattern.h>
#include <KoResourceLoadResult.h>
#include <kis_brush.h>

#include <QtMath>

KisCspPaintOpSettings::KisCspPaintOpSettings(KisResourcesInterfaceSP resourcesInterface)
    : KisOutlineGenerationPolicy<KisPaintOpSettings>(
          KisCurrentOutlineFetcher::SIZE_OPTION
          | KisCurrentOutlineFetcher::ROTATION_OPTION
          | KisCurrentOutlineFetcher::MIRROR_OPTION,
          resourcesInterface)
{
}

void KisCspPaintOpSettings::setPaintOpSize(qreal value)
{
    setProperty(QStringLiteral("Csp/BrushSize"), qMax<qreal>(0.5, value));
}

qreal KisCspPaintOpSettings::paintOpSize() const
{
    return qMax<qreal>(0.5, getDouble(QStringLiteral("Csp/BrushSize"), 20.0));
}

void KisCspPaintOpSettings::setPaintOpAngle(qreal value)
{
    setProperty(QStringLiteral("Csp/Angle"), value);
}

qreal KisCspPaintOpSettings::paintOpAngle() const
{
    return getDouble(QStringLiteral("Csp/Angle"), 0.0);
}

void KisCspPaintOpSettings::setPaintOpOpacity(qreal value)
{
    KisPaintOpSettings::setPaintOpOpacity(value);
    setProperty(QStringLiteral("Csp/Opacity"), qBound<qreal>(1.0, value * 100.0, 100.0));
}

bool KisCspPaintOpSettings::paintIncremental()
{
    // Color mixing, Spray, Watercolor Edge, Eraser, and Darken-buildup paint directly
    // onto the layer; standard non-buildup CSP ink uses Krita's indirect stroke buffer
    // (ALPHA_DARKEN) so overlapping semi-transparent dabs match CSP's smooth wash behavior.
    if (getBool(QStringLiteral("Csp/ColorMixEnabled"), false)
        || getBool(QStringLiteral("Csp/BlendTipsWithDarken"), false)
        || getBool(QStringLiteral("Csp/WatercolorEdgeEnabled"), false)
        || getBool(QStringLiteral("Csp/SprayEnabled"), false)
        || getBool(QStringLiteral("EraserMode"), false)
        || getBool(QStringLiteral("Csp/EraserMode"), false)) {
        return true;
    }
    return false;
}

KisOptimizedBrushOutline KisCspPaintOpSettings::brushOutline(const KisPaintInformation &info,
                                                             const OutlineMode &mode,
                                                             qreal alignForZoom)
{
    KisOptimizedBrushOutline path;
    if (mode.isVisible) {
        KisCspBrushData d = KisCspBrushData::createDefault();
        d.read(this);
        const qreal sz = qMax<qreal>(1.0, d.brushSize);
        qreal ratio = d.thickness / 100.0;
        qreal angleRad = qDegreesToRadians(d.angle);
        if (ratio > 1.0) {
            ratio = 1.0 / ratio;
            angleRad += M_PI_2;
        }
        if (!d.verticalThickness && ratio < 0.999) {
            angleRad += M_PI_2;
        }
        path = ellipseOutline(sz, sz * qBound<qreal>(0.05, ratio, 1.0), 1.0, angleRad);
        path = outlineFetcher()->fetchOutline(info, this, path, mode, alignForZoom);
    }
    return path;
}

QList<KoResourceLoadResult> KisCspPaintOpSettings::prepareLinkedResources(KisResourcesInterfaceSP resourcesInterface) const
{
    QList<KoResourceLoadResult> list;
    if (!resourcesInterface) {
        return list;
    }
    const QString tipFile = getString(QStringLiteral("Csp/TipFilename"));
    const QString tipMd5 = getString(QStringLiteral("Csp/TipMd5"));
    if (!tipFile.isEmpty() || !tipMd5.isEmpty()) {
        list << resourcesInterface->source<KisBrush>(ResourceType::Brushes).bestMatchLoadResult(tipMd5, tipFile, QString());
    }
    const QString texFile = getString(QStringLiteral("Csp/TextureFilename"));
    const QString texMd5 = getString(QStringLiteral("Csp/TextureMd5"));
    if (!texFile.isEmpty() || !texMd5.isEmpty()) {
        list << resourcesInterface->source<KoPattern>(ResourceType::Patterns).bestMatchLoadResult(texMd5, texFile, QString());
    }
    const QString dualFile = getString(QStringLiteral("Csp/DualTipFilename"));
    const QString dualMd5 = getString(QStringLiteral("Csp/DualTipMd5"));
    if (!dualFile.isEmpty() || !dualMd5.isEmpty()) {
        list << resourcesInterface->source<KisBrush>(ResourceType::Brushes).bestMatchLoadResult(dualMd5, dualFile, QString());
    }
    return list;
}
