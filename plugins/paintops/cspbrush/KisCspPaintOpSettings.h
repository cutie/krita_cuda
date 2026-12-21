/*
 * SPDX-FileCopyrightText: 2026 Krita Contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef KIS_CSP_PAINTOP_SETTINGS_H
#define KIS_CSP_PAINTOP_SETTINGS_H

#include <KoResourceLoadResult.h>
#include <kis_outline_generation_policy.h>
#include <kis_paintop_settings.h>

class KisCspPaintOpSettings : public KisOutlineGenerationPolicy<KisPaintOpSettings>
{
public:
    explicit KisCspPaintOpSettings(KisResourcesInterfaceSP resourcesInterface);
    ~KisCspPaintOpSettings() override = default;

    void setPaintOpSize(qreal value) override;
    qreal paintOpSize() const override;

    void setPaintOpAngle(qreal value) override;
    qreal paintOpAngle() const override;

    void setPaintOpOpacity(qreal value) override;
    bool paintIncremental() override;

    KisOptimizedBrushOutline brushOutline(const KisPaintInformation &info,
                                          const OutlineMode &mode,
                                          qreal alignForZoom) override;

    QList<KoResourceLoadResult> prepareLinkedResources(KisResourcesInterfaceSP resourcesInterface) const;
};

#endif // KIS_CSP_PAINTOP_SETTINGS_H
