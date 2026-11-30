/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_CEL_LINES_H
#define KIS_CEL_LINES_H

#include <QByteArray>
#include <QPointF>
#include <QRect>
#include <QVector>
#include <functional>

#include <kis_paint_device.h>
#include <kis_types.h>

/**
 * The "centreline" resampling mode: thin lines (1-2 px) are taken out of the
 * art and kept as smooth centreline paths with a colour and a width. The
 * session warps the remaining fills (traced, see KisCelTraceCache over
 * fillOnly()), then redraws each line along its warped path as a
 * pixel-perfect line (no L-corners, no double pixels), in its own colour.
 *
 * A thin pixel is one no uniform 3x3 block of its colour covers. Runs of
 * thin pixels that mostly hug a fill of the same colour are that fill's
 * staircase edge, not a line, and stay in the fill.
 */
class KisCelLines
{
public:
    struct Line {
        QVector<QPointF> points;    ///< source pixel centres (integers = centres), smoothed
        QByteArray color;           ///< pixel bytes
        int width {1};
        bool closed {false};
    };

    KisCelLines(KisPaintDeviceSP source, const QRect &area);
    ~KisCelLines();

    /// The source with every line pixel replaced by the fill around it.
    KisPaintDeviceSP fillOnly() const { return m_fillOnly; }
    const QVector<Line> &lines() const { return m_lines; }

    /**
     * Draw every line through `forward` (source -> destination point) into
     * `out` (holds `rc`, row-major, `ps` bytes per pixel), only on pixels
     * whose `mask` byte is set.
     */
    void draw(const std::function<QPointF(const QPointF &)> &forward, const QRect &rc, quint8 *out,
              const quint8 *mask, int ps) const;

    /// Pixel-perfect raster of a polyline (destination pixel centres).
    static QVector<QPoint> rasterize(const QVector<QPointF> &points, bool closed);

private:
    KisPaintDeviceSP m_fillOnly;
    QVector<Line> m_lines;
};

#endif
