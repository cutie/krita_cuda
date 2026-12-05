/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "GpuPreviewDock.h"

#include <kpluginfactory.h>
#include <KoDockFactoryBase.h>
#include <KoDockRegistry.h>

class GpuPreviewDockFactory : public KoDockFactoryBase
{
public:
    explicit GpuPreviewDockFactory(int slot)
        : m_slot(slot)
    {
    }

    QString id() const override
    {
        return m_slot == 1
                   ? QStringLiteral("GpuPreviewDocker")
                   : QStringLiteral("GpuPreviewDocker%1").arg(m_slot);
    }

    DockPosition defaultDockPosition() const override
    {
        return DockRight;
    }

    QDockWidget *createDockWidget() override
    {
        auto *dock = new GpuPreviewDock(m_slot);
        dock->setObjectName(id());
        return dock;
    }

private:
    int m_slot;
};

class GpuPreviewPlugin : public QObject
{
    Q_OBJECT
public:
    GpuPreviewPlugin(QObject *parent, const QVariantList &)
        : QObject(parent)
    {
        for (int slot = 1; slot <= 3; ++slot) {
            KoDockRegistry::instance()->add(new GpuPreviewDockFactory(slot));
        }
    }
};

K_PLUGIN_FACTORY_WITH_JSON(GpuPreviewPluginFactory,
                           "krita_gpupreview.json",
                           registerPlugin<GpuPreviewPlugin>();)

#include "GpuPreviewPlugin.moc"
