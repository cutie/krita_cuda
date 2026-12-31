/*
 *  SPDX-FileCopyrightText: 2015 Jouni Pentikäinen <joupent@gmail.com>
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef KIS_ONION_SKIN_COMPOSITOR_H
#define KIS_ONION_SKIN_COMPOSITOR_H

#include "kis_types.h"
#include "kritaimage_export.h"

#include <QObject>
#include <QTransform>

class KRITAIMAGE_EXPORT KisOnionSkinCompositor : public QObject
{
    Q_OBJECT

public:
    enum class ShiftTraceFlipMode {
        None = 0,
        PrevGhost,
        NextGhost
    };

    KisOnionSkinCompositor();
    ~KisOnionSkinCompositor() override;
    static KisOnionSkinCompositor *instance();

    /// True when the OpenGL canvas renderer draws onion-skin ghosts directly
    /// from cached VRAM textures, bypassing CPU projection compositing.
    static bool gpuOverlayEnabled();
    static void setGpuOverlayEnabled(bool enabled);

    void composite(const KisPaintDeviceSP sourceDevice, KisPaintDeviceSP targetDevice, const QRect &rect);

    QRect calculateFullExtent(const KisPaintDeviceSP device);
    QRect calculateExtent(const KisPaintDeviceSP device, int time);
    QRect calculateExtent(const KisPaintDeviceSP device);

    QRect updateExtentOnAddition(const KisPaintDeviceSP device, int addedTime);

    int configSeqNo() const;

    bool wrapAround() const;

    void setColorLabelFilter(QSet<int> colors);
    QSet<int> colorLabelFilter();

    /// OpenToonz-style Shift & Trace: temporary viewport-only transforms on
    /// ghostIndex 0 (previous keyframe, offset -1) and 1 (next keyframe, offset +1).
    bool shiftTraceEnabled() const;
    void setShiftTraceEnabled(bool enabled);

    QTransform shiftTraceGhostTransform(int ghostIndex) const;
    void setShiftTraceGhostTransform(int ghostIndex, const QTransform &transform);
    void resetShiftTrace();
    bool hasShiftTraceOffsets() const;

    ShiftTraceFlipMode shiftTraceFlipMode() const;
    void setShiftTraceFlipMode(ShiftTraceFlipMode mode);

public Q_SLOTS:
    void configChanged();

Q_SIGNALS:
    void sigOnionSkinChanged();

private:
    struct Private;
    QScopedPointer<Private> m_d;

};

#endif
