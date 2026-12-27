/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <QObject>
#include <QVariant>

#include <klocalizedstring.h>
#include <kpluginfactory.h>
#include <KoCompositeOpRegistry.h>
#include <brushengine/kis_paintop_registry.h>
#include <kis_simple_paintop_factory.h>

#include "kis_celwarp_paintop.h"
#include "kis_celwarp_paintop_settings.h"
#include "KisCelWarpSession.h"

class CelWarpPaintOpPlugin : public QObject
{
    Q_OBJECT
public:
    CelWarpPaintOpPlugin(QObject *parent, const QVariantList &)
        : QObject(parent)
    {
        KisPaintOpRegistry::instance()->add(
            new KisSimplePaintOpFactory<KisCelWarpPaintOp, KisCelWarpPaintOpSettings, KisCelWarpPaintOpSettingsWidget>(
                "celwarpbrush", i18n("Cel Warp"), KisPaintOpFactory::categoryStable(), "krita-deform.png",
                QString(), QStringList(COMPOSITE_COPY), 17, false));
    }

    ~CelWarpPaintOpPlugin() override
    {
        KisCelWarpSession::commitAll();
    }
};

K_PLUGIN_FACTORY_WITH_JSON(CelWarpPaintOpPluginFactory, "kritacelwarppaintop.json", registerPlugin<CelWarpPaintOpPlugin>();)

#include "celwarp_paintop_plugin.moc"
