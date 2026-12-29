/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef GMIC_CUDA_PLUGIN_H
#define GMIC_CUDA_PLUGIN_H

#include <KisActionPlugin.h>
#include <QVariant>

class KisAction;

class GmicCudaPlugin : public KisActionPlugin
{
    Q_OBJECT
public:
    GmicCudaPlugin(QObject *parent, const QVariantList &);
    ~GmicCudaPlugin() override = default;

private Q_SLOTS:
    void slotLaunchDialog();

private:
    KisAction *m_action = nullptr;
};

#endif // GMIC_CUDA_PLUGIN_H
