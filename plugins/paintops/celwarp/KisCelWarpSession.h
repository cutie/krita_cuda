#include <QPolygonF>
/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_CEL_WARP_SESSION_H
#define KIS_CEL_WARP_SESSION_H

#include <QMutex>
#include <QRegion>
#include <QSharedPointer>
#include <QVector>
#include <functional>

#include <kis_types.h>

#include <KisCelSampler.h>
#include "KisCelTrace.h"
#include "KisCelLines.h"

class KisLiquifyTransformWorker;
class KisPainter;

/**
 * The warp piled up on one paint device across Cel Warp strokes.
 *
 * Strokes never resample pixels that an earlier stroke produced. They
 * move points of a Liquify grid (the composed warp); each dab then
 * re-renders the rect it affected from the device's pixels as they were
 * before the warp started (the snapshot) through the whole grid, so every
 * pixel is resampled exactly once however many strokes went over it.
 *
 * The snapshot is filled lazily: a rect is copied from the device the
 * first time a dab reaches it ("touched"), so edits made elsewhere before
 * the warp gets there are warped too.
 *
 * Commit = forget the session: the next stroke starts from the device as
 * it is. That happens explicitly (commitAll), and implicitly when the
 * touched pixels no longer match any state this session left them in
 * (another tool painted there). Undo/redo of Cel Warp strokes is
 * recognised by a content hash of the touched area and restores the
 * matching grid, so warping continues from the right state.
 */
class KisCelWarpSession
{
public:
    /// The session for `dev` at stroke start (may restore or commit, see above).
    static QSharedPointer<KisCelWarpSession> acquire(KisPaintDeviceSP dev);
    /// Acquire sessions for a multi-layer stroke, keeping their warp grids
    /// synchronized (if any layer diverged, restores a common history epoch or
    /// resets all layers in the group together so they deform identically).
    static QVector<QSharedPointer<KisCelWarpSession>> acquireGroup(const QVector<KisPaintDeviceSP> &devs);
    /// Monotonic epoch stamped on every layer warped together in one stroke.
    static quint64 nextGroupEpoch();
    /// Drop every session: the next stroke on any layer starts fresh.
    static void commitAll();

    ~KisCelWarpSession();

    /**
     * Apply `op` to the grid and write the rect it changed into the device
     * through `painter` (COPY, respects the selection).
     */
    void applyAndRender(const std::function<void(KisLiquifyTransformWorker *)> &op,
                        KisPainter *painter, const KisCelSampler::Params &params);

    /// Remember the state a stroke left (for undo/redo detection).
    void strokeFinished(quint64 groupEpoch = 0);

    /// Render `rc` of the warped result into `dst` (exposed for tests).
    void render(const QRect &rc, KisPaintDeviceSP dst, const KisCelSampler::Params &params);
    /// render() through a given pinned grid (applyAndRender keeps one up to date)
    void renderWith(const QRect &rc, KisPaintDeviceSP dst, const KisCelSampler::Params &params,
                    const QVector<QPointF> &pinned);
    KisLiquifyTransformWorker *worker() const;
    void ensureSnapshot(const QRect &rc);

private:
    explicit KisCelWarpSession(KisPaintDeviceSP dev);
    static QSharedPointer<KisCelWarpSession> acquireOneLocked(KisPaintDeviceSP dev);
    bool refreshBounds(KisPaintDeviceSP dev);
    void reset();
    QVector<QPointF> pinnedPoints() const;
    /// The part of `subGrid` whose cells, warped by `points`, meet `rc`.
    QRect cellsMeeting(const QRect &rc, const QRect &subGrid, const QVector<QPointF> &points) const;
    /// Where row `y` crosses the polygon's edges, by QPolygonF::containsPoint's
    /// odd-even rule: (x, y) is inside when an odd number of them are <= x.
    static int rowCrossings(const QPolygonF &poly, qreal y, qreal *xs);
    bool restoreMatching();
    bool canRestoreEpoch(quint64 epoch) const;
    bool restoreEpoch(quint64 epoch);
    quint64 hashTouched(const QRegion &region) const;

    struct Entry {
        quint64 hash;
        QRegion touched;
        QSharedPointer<KisLiquifyTransformWorker> worker;
        int seqNo;
        quint64 groupEpoch {0};
    };

    KisPaintDeviceWSP m_device;
    KisPaintDeviceSP m_snapshot;
    KisPaintDeviceSP m_scratch;
    QRect m_srcBounds;
    int m_precision {8};
    QScopedPointer<KisLiquifyTransformWorker> m_worker;
    QScopedPointer<KisCelTraceCache> m_trace;
    QScopedPointer<KisCelLines> m_lines;           ///< Centreline: lines + fill-only source
    QScopedPointer<KisCelTraceCache> m_fillTrace;  ///< Centreline: traced fill-only source   ///< traced snapshot, made on first traced render
    QRegion m_touched;
    QVector<Entry> m_history;
    quint64 m_currentEpoch {0};
    quint64 m_lastUsedOrder {0};
    QMutex m_mutex;
    // the grid as of the last dab, and its pinned form; rebuilt for a new worker
    QVector<QPointF> m_synced;
    QVector<QPointF> m_pinned;
    const KisLiquifyTransformWorker *m_syncedWorker {nullptr};

    friend class KisCelWarpTest;
};

#endif
