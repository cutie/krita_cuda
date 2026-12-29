/*
 *  SPDX-FileCopyrightText: 2021 Dmitry Kazakov <dimula73@gmail.com>
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "KisColorSmudgeStrategyMask.h"

#include "kis_image.h"
#include "kis_fixed_paint_device.h"

KisColorSmudgeStrategyMask::KisColorSmudgeStrategyMask(KisPainter *painter, KisImageSP image, bool smearAlpha,
                                                       bool useDullingMode, bool useOverlayMode)
        : KisColorSmudgeStrategyWithOverlay(painter, image, smearAlpha, useDullingMode, useOverlayMode)
{
}

KisColorSmudgeStrategyBase::DabColoringStrategy &KisColorSmudgeStrategyMask::coloringStrategy()
{
    return m_coloringStrategy;
}

void KisColorSmudgeStrategyMask::updateMask(KisDabCache *dabCache, const KisPaintInformation &info, const KisDabShape &shape,
                                       const QPointF &cursorPoint, QRect *dstDabRect, qreal lightnessStrength)
{
    static const KoColorSpace* cs = KoColorSpaceRegistry::instance()->alpha8();
    static KoColor color(Qt::black, cs);

    m_maskDab = dabCache->fetchDab(cs,
                                   color,
                                   cursorPoint,
                                   shape,
                                   info,
                                   1.0,
                                   dstDabRect,
                                   lightnessStrength);

    m_shouldPreserveMaskDab = !dabCache->needSeparateOriginal();

    if (crispEdge() && m_maskDab && !m_maskDab->bounds().isEmpty()) {
        if (!m_crispMaskDab) {
            m_crispMaskDab = new KisFixedPaintDevice(cs, m_memoryAllocator);
        }
        m_crispMaskDab->setRect(m_maskDab->bounds());
        m_crispMaskDab->lazyGrowBufferWithoutInitialization();
        const int numPx = m_maskDab->bounds().width() * m_maskDab->bounds().height();
        const quint8 *src = m_maskDab->constData();
        quint8 *dst = m_crispMaskDab->data();
        for (int i = 0; i < numPx; ++i) {
            dst[i] = (src[i] >= 128) ? 255 : 0;
        }
        m_maskDab = m_crispMaskDab;
        m_shouldPreserveMaskDab = false;
    }
}
