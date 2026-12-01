/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_CELWARP_PAINTOP_SETTINGS_H
#define KIS_CELWARP_PAINTOP_SETTINGS_H

#include <brushengine/kis_paintop_settings.h>
#include <kis_outline_generation_policy.h>
#include <kis_paintop_settings_widget.h>

class KisCelWarpPaintOpSettings : public KisOutlineGenerationPolicy<KisPaintOpSettings>
{
public:
    KisCelWarpPaintOpSettings(KisResourcesInterfaceSP resourcesInterface);

    void setPaintOpSize(qreal value) override;
    qreal paintOpSize() const override;
    void setPaintOpAngle(qreal value) override { Q_UNUSED(value); }
    qreal paintOpAngle() const override { return 0.0; }
    bool paintIncremental() override { return true; }
    bool isAirbrushing() const override { return false; }
    bool paintsSelectedLayers() const override { return true; }
    KisOptimizedBrushOutline brushOutline(const KisPaintInformation &info, const OutlineMode &mode,
                                          qreal alignForZoom) override;
};

class KisCelWarpPaintOpSettingsWidget : public KisPaintOpSettingsWidget
{
    Q_OBJECT
public:
    KisCelWarpPaintOpSettingsWidget(QWidget *parent = nullptr);
    KisPropertiesConfigurationSP configuration() const override;
};

#endif
