/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_CEL_TRACE_H
#define KIS_CEL_TRACE_H

#include <QByteArray>
#include <QHash>
#include <QSharedPointer>
#include <QReadWriteLock>
#include <QImage>
#include <QPoint>
#include <QPointF>
#include <QRect>
#include <QVector>

#include <kis_types.h>

/**
 * The source (warp snapshot) traced into curves, for the "traced" resampling
 * modes: each flat colour of a tile is traced with potrace and the curves are
 * drawn, without antialiasing, into a label map at 8x resolution. A warped
 * pixel then asks which colour's curves contain its source point: smooth
 * boundaries, and only colours that exist in the source.
 *
 * Tiles are traced on demand (with a margin of context) and cached until the
 * snapshot under them changes (invalidate()).
 */
class KisCelTraceCache
{
public:
    static bool isAvailable();    ///< built with potrace

    explicit KisCelTraceCache(KisPaintDeviceSP snapshot);

    void invalidate(const QRect &rc);
    void clear();

    /// The colour whose traced shape contains source point `p` (Krita pixel
    /// coordinates: pixel centres on integers). Points to pixel bytes.
    const quint8 *colorAt(const QPointF &p);
    /// Share (0..1) of the colour `color` in the 5x5 source pixels around p.
    qreal localShare(const QPointF &p, const quint8 *color);

private:
    struct Tile {
        QImage labels8;                  ///< Grayscale8 label per 1/8 pixel
        QVector<QByteArray> palette;     ///< label -> pixel bytes
        QVector<quint8> labels1;         ///< label per pixel of tile + margin
    };
    Tile &tileFor(const QPoint &tilePos);
    void trace(Tile &tile, const QPoint &tilePos);

    KisPaintDeviceSP m_snapshot;
    int m_pixelSize;
    QHash<quint64, QSharedPointer<Tile>> m_tiles;   ///< pointers: an insert never moves a tile
    mutable QReadWriteLock m_lock;       ///< lookups may come from several render threads
    quint64 m_generation {0};            ///< bumped by invalidate / clear: per-thread tile memory expires
};

#endif
