/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "kis_celwarp_paintop.h"

#include <cmath>
#include "KisCelParallel.h"
#include <vector>

#include <brushengine/kis_paint_information.h>
#include <brushengine/kis_paintop_settings.h>
#include <kis_spacing_information.h>
#include <kis_default_bounds_base.h>
#include <kis_liquify_transform_worker.h>
#include <kis_paint_device.h>
#include <kis_painter.h>
#include <kis_image.h>
#include <kis_node.h>
#include <kis_selection.h>

#include "KisCelWarpSession.h"

KisCelWarpPaintOp::KisCelWarpPaintOp(const KisPaintOpSettingsSP settings, KisPainter *painter,
                                     KisNodeSP node, KisImageSP image)
    : KisPaintOp(painter)
    , m_sizeOption(settings.data())
    , m_rotationOption(settings.data())
{
    Q_UNUSED(node);
    Q_UNUSED(image);
    m_data.read(settings.data());

    KisPaintDeviceSP dev = painter->device();
    // Level-of-detail strokes are blocked in the option, but never warp a
    // scaled-down copy into the full-resolution session.
    if (dev && dev->defaultBounds()->currentLevelOfDetail() == 0) {
        const QVector<KisPaintDeviceSP> linkedDevs = painter->linkedDevices();
        QVector<KisPaintDeviceSP> allDevs;
        allDevs.reserve(linkedDevs.size() + 1);
        allDevs.append(dev);
        for (const KisPaintDeviceSP &other : linkedDevs) {
            allDevs.append(other);
        }

        const QVector<QSharedPointer<KisCelWarpSession>> sessions = KisCelWarpSession::acquireGroup(allDevs);
        m_strokeEpoch = KisCelWarpSession::nextGroupEpoch();
        m_session = sessions.first();
        for (int i = 0; i < linkedDevs.size(); ++i) {
            Linked l;
            l.session = sessions[i + 1];
            l.painter.reset(new KisPainter(linkedDevs[i], painter->selection()));
            m_linked << l;
        }
    }
}

KisCelWarpPaintOp::~KisCelWarpPaintOp()
{
    if (m_session) m_session->strokeFinished(m_strokeEpoch);
    for (const Linked &l : m_linked) l.session->strokeFinished(m_strokeEpoch);
}

KisSpacingInformation KisCelWarpPaintOp::paintAt(const KisPaintInformation &info)
{
    if (!m_session || !painter()) return updateSpacingImpl(info);

    const QPointF pos = info.pos();
    if (!m_hasPrev) {           // Move and Knife need a previous position
        m_prev = pos;
        m_hasPrev = true;
        if (m_data.mode == KisCelWarpOptionData::Move || m_data.mode == KisCelWarpOptionData::Knife) {
            return updateSpacingImpl(info);
        }
    }

    const qreal radius = 0.5 * m_data.diameter * m_sizeOption.apply(info);
    if (radius < 0.5) return updateSpacingImpl(info);
    const qreal sigma = radius / 3.0;      // the grid's gaussian reaches 3 sigma
    const qreal a = m_data.amount;
    const QPointF prev = m_prev;
    const qreal rawAngle = m_rotationOption.apply(info);
    // Match KisCurrentOutlineFetcher: rotate(-rawAngle) then scale(xFlip, yFlip)
    const qreal bladeAngle = (info.canvasMirroredH() != info.canvasMirroredV()) ? rawAngle : -rawAngle;
    const qreal halfThickness = qMax<qreal>(1.0, radius * m_data.ratio);

    auto op = [&](KisLiquifyTransformWorker *w) {
        switch (m_data.mode) {
        case KisCelWarpOptionData::Move:
            w->translatePoints(prev, (pos - prev) * a, sigma, false, 1.0);
            break;
        case KisCelWarpOptionData::Grow:
            w->scalePoints(pos, 0.1 * a, sigma, false, 1.0);
            break;
        case KisCelWarpOptionData::Shrink:
            w->scalePoints(pos, -0.1 * a, sigma, false, 1.0);
            break;
        case KisCelWarpOptionData::SwirlCW:
            w->rotatePoints(pos, -0.2 * a, sigma, false, 1.0);
            break;
        case KisCelWarpOptionData::SwirlCCW:
            w->rotatePoints(pos, 0.2 * a, sigma, false, 1.0);
            break;
        case KisCelWarpOptionData::Restore:
            w->undoPoints(pos, 0.3 * a, sigma);
            break;
        case KisCelWarpOptionData::Knife:
            w->translatePointsBlade(prev, (pos - prev) * a, radius, halfThickness, bladeAngle);
            break;
        }
    };
    // the linked layers warp alongside the active one, each on its own thread
    celParallelFor(m_linked.size() + 1, [&](int i) {
        if (i == 0) m_session->applyAndRender(op, painter(), m_data.samplerParams());
        else m_linked[i - 1].session->applyAndRender(op, m_linked[i - 1].painter.data(), m_data.samplerParams());
    });
    for (const Linked &l : m_linked) {
        // the active layer is redrawn by the stroke; the linked ones by us
        const QVector<QRect> dirty = l.painter->takeDirtyRegion();
        if (!dirty.isEmpty()) l.painter->device()->setDirty(dirty);
    }
    m_prev = pos;

    return updateSpacingImpl(info);
}

KisSpacingInformation KisCelWarpPaintOp::updateSpacingImpl(const KisPaintInformation &info) const
{
    qreal base = m_data.diameter;
    if (m_data.mode == KisCelWarpOptionData::Knife) {
        base = qMax<qreal>(8.0, m_data.diameter * m_data.ratio);
    }
    const qreal spacing = qMax<qreal>(1.0, base * m_data.spacing);
    Q_UNUSED(info);
    return KisSpacingInformation(spacing);
}
