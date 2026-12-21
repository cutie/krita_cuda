/*
 * SPDX-FileCopyrightText: 2026 Krita Contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <QObject>
#include <QVariant>

#include <KoCompositeOpRegistry.h>
#include <KoResourceLoadResult.h>
#include <brushengine/kis_paintop_registry.h>
#include <kis_simple_paintop_factory.h>
#include <klocalizedstring.h>
#include <kpluginfactory.h>

#include "KisCspPaintOp.h"
#include "KisCspPaintOpSettings.h"
#include "KisCspPaintOpSettingsWidget.h"

class KisCspPaintOpFactory
    : public KisSimplePaintOpFactory<KisCspPaintOp, KisCspPaintOpSettings, KisCspPaintOpSettingsWidget>
{
public:
    KisCspPaintOpFactory()
        : KisSimplePaintOpFactory<KisCspPaintOp, KisCspPaintOpSettings, KisCspPaintOpSettingsWidget>(
              "cspbrush",
              i18n("Clip Studio Brush"),
              KisPaintOpFactory::categoryStable(),
              "krita-paintbrush.png",
              QString(),
              QStringList(),
              18,
              true)
    {
    }

    QList<KoResourceLoadResult> prepareLinkedResources(const KisPaintOpSettingsSP settings,
                                                       KisResourcesInterfaceSP resourcesInterface) override
    {
        const auto *cspSettings = dynamic_cast<const KisCspPaintOpSettings *>(settings.data());
        if (cspSettings) {
            return cspSettings->prepareLinkedResources(resourcesInterface);
        }
        return {};
    }
};

class KisCspPaintOpPlugin : public QObject
{
    Q_OBJECT
public:
    KisCspPaintOpPlugin(QObject *parent, const QVariantList &)
        : QObject(parent)
    {
        KisPaintOpRegistry::instance()->add(new KisCspPaintOpFactory());
    }
};

K_PLUGIN_FACTORY_WITH_JSON(KisCspPaintOpPluginFactory, "kritacspbrushpaintop.json", registerPlugin<KisCspPaintOpPlugin>();)

#include "KisCspPaintOpPlugin.moc"
