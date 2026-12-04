/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "kis_celwarp_paintop_settings.h"

#include <QPainterPath>
#include <KisOptimizedBrushOutline.h>
#include <KisPaintOpOptionWidgetUtils.h>
#include <KisSizeOptionWidget.h>
#include <KisStandardOptionData.h>

#include "KisCelWarpOptionData.h"
#include "KisCelWarpOptionWidget.h"

KisCelWarpPaintOpSettings::KisCelWarpPaintOpSettings(KisResourcesInterfaceSP resourcesInterface)
    : KisOutlineGenerationPolicy<KisPaintOpSettings>(
          KisCurrentOutlineFetcher::SIZE_OPTION
          | KisCurrentOutlineFetcher::ROTATION_OPTION
          | KisCurrentOutlineFetcher::MIRROR_OPTION,
          resourcesInterface)
{
}

void KisCelWarpPaintOpSettings::setPaintOpSize(qreal value)
{
    KisCelWarpOptionData d;
    d.read(this);
    d.diameter = value;
    d.write(this);
}

qreal KisCelWarpPaintOpSettings::paintOpSize() const
{
    KisCelWarpOptionData d;
    d.read(this);
    return d.diameter;
}

KisOptimizedBrushOutline KisCelWarpPaintOpSettings::brushOutline(const KisPaintInformation &info,
                                                                 const OutlineMode &mode, qreal alignForZoom)
{
    KisOptimizedBrushOutline path;
    if (mode.isVisible) {
        KisCelWarpOptionData data;
        data.read(this);
        const qreal d = data.diameter;
        if (data.mode == KisCelWarpOptionData::Knife) {
            const qreal h = qMax<qreal>(2.0, d * data.ratio);
            QPainterPath blade;
            blade.addRect(QRectF(-0.5 * d, -0.5 * h, d, h));
            path = KisOptimizedBrushOutline(blade);
        } else {
            path = ellipseOutline(d, d, 1.0, 0.0);
        }
        path = outlineFetcher()->fetchOutline(info, this, path, mode, alignForZoom);
    }
    return path;
}

KisCelWarpPaintOpSettingsWidget::KisCelWarpPaintOpSettingsWidget(QWidget *parent)
    : KisPaintOpSettingsWidget(parent)
{
    namespace kpowu = KisPaintOpOptionWidgetUtils;
    addPaintOpOption(new KisCelWarpOptionWidget());
    addPaintOpOption(kpowu::createOptionWidget<KisSizeOptionWidget>());
    addPaintOpOption(kpowu::createRotationOptionWidget());
}

KisPropertiesConfigurationSP KisCelWarpPaintOpSettingsWidget::configuration() const
{
    KisCelWarpPaintOpSettings *config = new KisCelWarpPaintOpSettings(resourcesInterface());
    config->setProperty("paintop", "celwarpbrush");
    writeConfiguration(config);
    return config;
}
