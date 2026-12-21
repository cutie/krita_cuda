/*
 *  SPDX-FileCopyrightText: 2026
 *  SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "BrushBrowserDock.h"

#include <kpluginfactory.h>
#include <KoDockFactoryBase.h>
#include <KoDockRegistry.h>

class BrushBrowserDockFactory : public KoDockFactoryBase
{
public:
    BrushBrowserDockFactory() = default;

    QString id() const override
    {
        return QStringLiteral("BrushBrowserDocker");
    }

    DockPosition defaultDockPosition() const override
    {
        return DockRight;
    }

    QDockWidget *createDockWidget() override
    {
        auto *dock = new BrushBrowserDock();
        dock->setObjectName(id());
        return dock;
    }
};

class BrushBrowserPlugin : public QObject
{
    Q_OBJECT
public:
    BrushBrowserPlugin(QObject *parent, const QVariantList &)
        : QObject(parent)
    {
        KoDockRegistry::instance()->add(new BrushBrowserDockFactory());
    }
};

K_PLUGIN_FACTORY_WITH_JSON(BrushBrowserPluginFactory,
                           "krita_brushbrowser.json",
                           registerPlugin<BrushBrowserPlugin>();)

#include "BrushBrowserPlugin.moc"
