/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisCelWarpOptionData.h"

#include <kis_properties_configuration.h>

void KisCelWarpOptionData::read(const KisPropertiesConfiguration *s)
{
    const KisCelWarpOptionData d;
    mode = Mode(qBound(0, s->getInt("CelWarp/mode", d.mode), int(Knife)));
    amount = s->getDouble("CelWarp/amount", d.amount);
    diameter = s->getDouble("CelWarp/diameter", d.diameter);
    ratio = qBound<qreal>(0.01, s->getDouble("CelWarp/ratio", d.ratio), 1.0);
    spacing = s->getDouble("CelWarp/spacing", d.spacing);
    sampler = KisCelSampler::Kind(qBound(0, s->getInt("CelWarp/sampler", d.sampler), 5));
    smoothness = s->getDouble("CelWarp/smoothness", d.smoothness);
    lineBias = s->getDouble("CelWarp/lineBias", d.lineBias);
    antialias = s->getBool("CelWarp/antialias", d.antialias);
    cleanup = qBound(0, s->getInt("CelWarp/cleanup", d.cleanup), 3);
}

void KisCelWarpOptionData::write(KisPropertiesConfiguration *s) const
{
    s->setProperty("CelWarp/mode", int(mode));
    s->setProperty("CelWarp/amount", amount);
    s->setProperty("CelWarp/diameter", diameter);
    s->setProperty("CelWarp/ratio", ratio);
    s->setProperty("CelWarp/spacing", spacing);
    s->setProperty("CelWarp/sampler", int(sampler));
    s->setProperty("CelWarp/smoothness", smoothness);
    s->setProperty("CelWarp/lineBias", lineBias);
    s->setProperty("CelWarp/antialias", antialias);
    s->setProperty("CelWarp/cleanup", cleanup);
}
