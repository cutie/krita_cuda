/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_CELWARP_PAINTOP_H
#define KIS_CELWARP_PAINTOP_H

#include <QSharedPointer>

#include <brushengine/kis_paintop.h>
#include <kis_types.h>
#include <KisStandardOptions.h>
#include <KisRotationOption.h>

#include "KisCelWarpOptionData.h"

class KisCelWarpSession;

/**
 * Cel Warp: a warp brush whose strokes pile up into one composed warp per
 * layer (see KisCelWarpSession), so the art is resampled once, with a
 * resampler built for flat colours (KisCelSampler).
 */
class KisCelWarpPaintOp : public KisPaintOp
{
public:
    KisCelWarpPaintOp(const KisPaintOpSettingsSP settings, KisPainter *painter, KisNodeSP node, KisImageSP image);
    ~KisCelWarpPaintOp() override;

protected:
    KisSpacingInformation paintAt(const KisPaintInformation &info) override;
    KisSpacingInformation updateSpacingImpl(const KisPaintInformation &info) const override;

private:
    KisCelWarpOptionData m_data;
    KisSizeOption m_sizeOption;
    KisRotationOption m_rotationOption;
    QSharedPointer<KisCelWarpSession> m_session;
    /// The other selected layers: their sessions and painters
    struct Linked {
        QSharedPointer<KisCelWarpSession> session;
        QSharedPointer<KisPainter> painter;
    };
    QVector<Linked> m_linked;
    quint64 m_strokeEpoch {0};
    bool m_hasPrev {false};
    QPointF m_prev;
};

#endif
