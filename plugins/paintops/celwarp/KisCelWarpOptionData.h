/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_CEL_WARP_OPTION_DATA_H
#define KIS_CEL_WARP_OPTION_DATA_H

#include <QtGlobal>

#include <KisCelSampler.h>

class KisPropertiesConfiguration;

struct KisCelWarpOptionData
{
    enum Mode { Move = 0, Grow, Shrink, SwirlCW, SwirlCCW, Restore, Knife };

    Mode mode {Move};
    qreal amount {0.6};       // Move/Knife: share of the cursor motion; others: per-dab strength
    qreal diameter {120.0};
    qreal ratio {0.05};       // Knife: blade thickness as a share of the diameter
    qreal spacing {0.05};     // of the diameter (or blade thickness in Knife mode)
    KisCelSampler::Kind sampler {KisCelSampler::Cel};
    qreal smoothness {0.5};
    qreal lineBias {0.3};
    bool antialias {false};   // off: no new colours (palette-exact)
    int cleanup {0};          // mode-filter radius, 0 = off

    void read(const KisPropertiesConfiguration *setting);
    void write(KisPropertiesConfiguration *setting) const;

    KisCelSampler::Params samplerParams() const {
        return {sampler, smoothness, lineBias, antialias, cleanup};
    }
};

#endif
