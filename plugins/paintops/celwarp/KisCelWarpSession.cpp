/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisCelWarpSession.h"

#include <climits>
#include "KisCelParallel.h"
#include <vector>
#include <algorithm>
#include <cmath>

#include <QCoreApplication>
#include <KoCompositeOpRegistry.h>
#include <kis_algebra_2d.h>
#include <kis_default_bounds_base.h>
#include <kis_four_point_interpolator_backward.h>
#include <kis_grid_interpolation_tools.h>
#include <kis_liquify_transform_worker.h>
#include <kis_paint_device.h>
#include <kis_painter.h>

namespace {
QMutex s_registryMutex;
QVector<QSharedPointer<KisCelWarpSession>> s_registry;
quint64 s_nextEpoch = 0;
quint64 s_useCounter = 0;
bool s_cleanupRegistered = false;

const int MAX_HISTORY = 6;           // undo steps that keep the grid (bounds RAM per layer)
const int MAX_SESSIONS = 12;         // LRU cap on active sessions across layers/docs
const int MAX_GRID_POINTS = 300000;  // bounds the grid's memory per state
}

quint64 KisCelWarpSession::nextGroupEpoch()
{
    QMutexLocker l(&s_registryMutex);
    return ++s_nextEpoch;
}

QSharedPointer<KisCelWarpSession> KisCelWarpSession::acquireOneLocked(KisPaintDeviceSP dev)
{
    for (int i = s_registry.size() - 1; i >= 0; --i) {
        if (!s_registry[i]->m_device) s_registry.removeAt(i);
    }
    for (const auto &s : s_registry) {
        if (s->m_device.data() != dev.data()) continue;

        QMutexLocker sl(&s->m_mutex);
        s->m_lastUsedOrder = ++s_useCounter;
        if (s->refreshBounds(dev)) {
            s->reset();
            return s;
        }
        const bool untouched = !s->m_history.isEmpty()
            && s->m_history.last().seqNo == dev->sequenceNumber();
        if (!untouched && !s->restoreMatching()) {
            s->reset();      // the warped area was edited by something else: commit
        }
        return s;
    }

    QSharedPointer<KisCelWarpSession> s(new KisCelWarpSession(dev));
    s->m_lastUsedOrder = ++s_useCounter;
    if (!s_cleanupRegistered) {
        s_cleanupRegistered = true;
        // Release cached KisPaintDeviceSP snapshots inside ~QCoreApplication(),
        // before static destruction tears down KisTileDataStore.
        qAddPostRoutine(KisCelWarpSession::commitAll);
    }
    s_registry.append(s);
    return s;
}

QSharedPointer<KisCelWarpSession> KisCelWarpSession::acquire(KisPaintDeviceSP dev)
{
    QMutexLocker l(&s_registryMutex);
    auto s = acquireOneLocked(dev);
    // Evict oldest inactive sessions beyond MAX_SESSIONS so closed/idle layers
    // cannot pin gigabytes of snapshots and liquify grids.
    while (s_registry.size() > MAX_SESSIONS) {
        int oldestIdx = -1;
        quint64 oldestOrder = ULLONG_MAX;
        for (int i = 0; i < s_registry.size(); ++i) {
            if (s_registry[i] == s) continue;
            if (s_registry[i]->m_lastUsedOrder < oldestOrder) {
                oldestOrder = s_registry[i]->m_lastUsedOrder;
                oldestIdx = i;
            }
        }
        if (oldestIdx < 0) break;
        s_registry.removeAt(oldestIdx);
    }
    return s;
}

QVector<QSharedPointer<KisCelWarpSession>> KisCelWarpSession::acquireGroup(const QVector<KisPaintDeviceSP> &devs)
{
    QMutexLocker l(&s_registryMutex);
    QVector<QSharedPointer<KisCelWarpSession>> sessions;
    sessions.reserve(devs.size());
    for (const KisPaintDeviceSP &dev : devs) {
        sessions.append(acquireOneLocked(dev));
    }
    // Evict oldest sessions not participating in this stroke if over MAX_SESSIONS.
    const int cap = qMax(MAX_SESSIONS, sessions.size());
    while (s_registry.size() > cap) {
        int oldestIdx = -1;
        quint64 oldestOrder = ULLONG_MAX;
        for (int i = 0; i < s_registry.size(); ++i) {
            if (sessions.contains(s_registry[i])) continue;
            if (s_registry[i]->m_lastUsedOrder < oldestOrder) {
                oldestOrder = s_registry[i]->m_lastUsedOrder;
                oldestIdx = i;
            }
        }
        if (oldestIdx < 0) break;
        s_registry.removeAt(oldestIdx);
    }
    if (sessions.size() <= 1) {
        return sessions;
    }

    // Check whether every layer in the stroke is already on the exact same warp
    // grid (same bounds, precision, and group epoch).
    bool inSync = true;
    const QRect refBounds = sessions.first()->m_srcBounds;
    const int refPrec = sessions.first()->m_precision;
    const quint64 refEpoch = sessions.first()->m_currentEpoch;
    quint64 minNonZeroEpoch = 0;

    for (const auto &s : sessions) {
        QMutexLocker sl(&s->m_mutex);
        if (s->m_srcBounds != refBounds || s->m_precision != refPrec || s->m_currentEpoch != refEpoch) {
            inSync = false;
        }
        if (s->m_currentEpoch != 0 && (minNonZeroEpoch == 0 || s->m_currentEpoch < minNonZeroEpoch)) {
            minNonZeroEpoch = s->m_currentEpoch;
        }
    }
    if (inSync) {
        return sessions;
    }

    // If an undo rolled some layers back to an earlier epoch while a sparse /
    // transparent layer false-matched a newer history entry, try aligning the
    // whole group to that common epoch before falling back to a group reset.
    bool allSameGrid = true;
    bool allHaveNonZero = true;
    for (const auto &s : sessions) {
        QMutexLocker sl(&s->m_mutex);
        if (s->m_srcBounds != refBounds || s->m_precision != refPrec) {
            allSameGrid = false;
        }
        if (s->m_currentEpoch == 0) {
            allHaveNonZero = false;
        }
    }
    if (allSameGrid && allHaveNonZero && minNonZeroEpoch != 0) {
        bool canAlign = true;
        for (const auto &s : sessions) {
            QMutexLocker sl(&s->m_mutex);
            if (s->m_currentEpoch != minNonZeroEpoch && !s->canRestoreEpoch(minNonZeroEpoch)) {
                canAlign = false;
                break;
            }
        }
        if (canAlign) {
            for (const auto &s : sessions) {
                QMutexLocker sl(&s->m_mutex);
                if (s->m_currentEpoch != minNonZeroEpoch) {
                    s->restoreEpoch(minNonZeroEpoch);
                }
            }
            return sessions;
        }
    }

    // Otherwise the layers have genuinely diverged (one was warped separately,
    // edited by another tool, or newly added to the selection): commit/reset all
    // of them together so every layer starts this stroke from the same identity grid.
    for (const auto &s : sessions) {
        QMutexLocker sl(&s->m_mutex);
        s->reset();
    }
    return sessions;
}

void KisCelWarpSession::commitAll()
{
    QMutexLocker l(&s_registryMutex);
    s_registry.clear();
}

KisCelWarpSession::KisCelWarpSession(KisPaintDeviceSP dev)
    : m_device(dev)
    , m_snapshot(new KisPaintDevice(dev->colorSpace()))
    , m_scratch(new KisPaintDevice(dev->colorSpace()))
{
    refreshBounds(dev);
    m_snapshot->setDefaultPixel(dev->defaultPixel());
    reset();
}

bool KisCelWarpSession::refreshBounds(KisPaintDeviceSP dev)
{
    QRect bounds = dev->defaultBounds()->bounds();
    if (bounds.isEmpty()) {
        bounds = dev->extent() | QRect(0, 0, 1, 1);
    }
    const qreal area = qreal(bounds.width()) * bounds.height();
    // The grid code aligns with a bitmask (calcGridDimension): the spacing
    // must be a power of two, or KisLiquifyTransformWorker asserts.
    const int wanted = qMax(4, int(std::ceil(std::sqrt(area / MAX_GRID_POINTS))));
    int prec = 4;
    while (prec < wanted) prec *= 2;
    if (bounds == m_srcBounds && prec == m_precision) {
        return false;
    }
    m_srcBounds = bounds;
    m_precision = prec;
    return true;
}

KisCelWarpSession::~KisCelWarpSession()
{
}

KisLiquifyTransformWorker *KisCelWarpSession::worker() const
{
    return m_worker.data();
}

void KisCelWarpSession::reset()
{
    m_worker.reset(new KisLiquifyTransformWorker(m_srcBounds, nullptr, m_precision));
    m_syncedWorker = nullptr;
    m_touched = QRegion();
    m_history.clear();
    m_currentEpoch = 0;
    m_snapshot->clear();
    if (m_trace) m_trace->clear();
    m_lines.reset();
    m_fillTrace.reset();
}

bool KisCelWarpSession::restoreMatching()
{
    for (int i = m_history.size() - 1; i >= 0; --i) {
        const Entry &e = m_history[i];
        if (hashTouched(e.touched) != e.hash) continue;

        m_worker.reset(new KisLiquifyTransformWorker(*e.worker));
        m_syncedWorker = nullptr;
        m_touched = e.touched;     // outside it the snapshot is refilled lazily
        m_currentEpoch = e.groupEpoch;
        m_history.resize(i + 1);
        return true;
    }
    return false;
}

bool KisCelWarpSession::canRestoreEpoch(quint64 epoch) const
{
    if (epoch == 0) return false;
    for (int i = m_history.size() - 1; i >= 0; --i) {
        const Entry &e = m_history[i];
        if (e.groupEpoch == epoch) {
            return hashTouched(e.touched) == e.hash;
        }
    }
    return false;
}

bool KisCelWarpSession::restoreEpoch(quint64 epoch)
{
    if (epoch == 0) return false;
    for (int i = m_history.size() - 1; i >= 0; --i) {
        const Entry &e = m_history[i];
        if (e.groupEpoch != epoch) continue;
        if (hashTouched(e.touched) != e.hash) return false;

        m_worker.reset(new KisLiquifyTransformWorker(*e.worker));
        m_syncedWorker = nullptr;
        m_touched = e.touched;
        m_currentEpoch = e.groupEpoch;
        m_history.resize(i + 1);
        return true;
    }
    return false;
}

quint64 KisCelWarpSession::hashTouched(const QRegion &region) const
{
    KisPaintDeviceSP dev = m_device.toStrongRef();
    if (!dev) return 0;

    const int ps = int(dev->pixelSize());
    quint64 h = 1469598103934665603ull;          // FNV-1a, 8 bytes at a time
    QVector<quint8> row;
    for (const QRect &rc : region) {
        row.resize(rc.width() * ps + 8);
        std::fill(row.end() - 8, row.end(), 0);
        for (int y = rc.top(); y <= rc.bottom(); ++y) {
            dev->readBytes(row.data(), rc.x(), y, rc.width(), 1);
            const int words = (rc.width() * ps + 7) / 8;
            for (int i = 0; i < words; ++i) {
                quint64 w;
                std::memcpy(&w, row.constData() + i * 8, 8);
                h = (h ^ w) * 1099511628211ull;
            }
        }
        h = (h ^ quint64(rc.x() * 31 + rc.y())) * 1099511628211ull;
    }
    return h;
}

void KisCelWarpSession::ensureSnapshot(const QRect &rc)
{
    KisPaintDeviceSP dev = m_device.toStrongRef();
    if (!dev) return;

    const QRegion fresh = QRegion(rc) - m_touched;
    for (const QRect &r : fresh) {
        KisPainter::copyAreaOptimized(r.topLeft(), dev, m_snapshot, r);
        if (m_trace) m_trace->invalidate(r);
        if (m_lines && (dev->extent() & r).isValid()) {     // new content: extract again
            m_lines.reset();
            m_fillTrace.reset();
        }
    }
    m_touched += rc;
}

void KisCelWarpSession::strokeFinished(quint64 groupEpoch)
{
    QMutexLocker l(&m_mutex);
    KisPaintDeviceSP dev = m_device.toStrongRef();
    if (!dev) return;

    const quint64 epoch = groupEpoch ? groupEpoch : nextGroupEpoch();
    m_currentEpoch = epoch;
    m_history.append({hashTouched(m_touched), m_touched,
                      QSharedPointer<KisLiquifyTransformWorker>(new KisLiquifyTransformWorker(*m_worker)),
                      dev->sequenceNumber(),
                      epoch});
    if (m_history.size() > MAX_HISTORY) m_history.removeFirst();
    // Release scratch tiles between strokes (re-populated lazily on the next dab)
    if (m_scratch) m_scratch->clear();
}

QVector<QPointF> KisCelWarpSession::pinnedPoints() const
{
    // Rendered with the grid's border points at rest: pushing content inwards
    // stretches the edge instead of leaving a transparent strip behind. (A
    // copy: moving points behind the worker's back would desync its spatial
    // index.)
    const QSize gs = m_worker->gridSize();
    const QVector<QPointF> &orig = m_worker->originalPoints();
    QVector<QPointF> pts = m_worker->transformedPoints();
    for (int r = 0; r < gs.height(); ++r) {
        for (int c = 0; c < gs.width(); ++c) {
            if (r != 0 && c != 0 && r != gs.height() - 1 && c != gs.width() - 1) continue;
            const int i = r * gs.width() + c;
            pts[i] = orig[i];
        }
    }
    return pts;
}

void KisCelWarpSession::applyAndRender(const std::function<void(KisLiquifyTransformWorker *)> &op,
                                       KisPainter *painter, const KisCelSampler::Params &params)
{
    QMutexLocker l(&m_mutex);

    if (m_syncedWorker != m_worker.data() || m_synced.size() != m_worker->transformedPoints().size()) {
        m_synced = m_worker->transformedPoints();
        m_pinned = pinnedPoints();
        m_syncedWorker = m_worker.data();
    }
    op(m_worker.data());
    const QVector<QPointF> &after = m_worker->transformedPoints();

    // The destination area that changed: every cell around a moved point,
    // before and after the move.
    const QSize gs = m_worker->gridSize();
    qreal x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30;
    auto grow = [&](const QPointF &p) {
        x0 = qMin(x0, p.x()); y0 = qMin(y0, p.y());
        x1 = qMax(x1, p.x()); y1 = qMax(y1, p.y());
    };
    QPointF *synced = m_synced.data();
    QPointF *pinnedOut = m_pinned.data();
    for (int i = 0; i < after.size(); ++i) {
        if (after[i].x() == synced[i].x() && after[i].y() == synced[i].y()) continue;
        const QPointF before = synced[i];
        synced[i] = after[i];
        const int c = i % gs.width(), r = i / gs.width();
        // border points render at rest (see pinnedPoints)
        if (r != 0 && c != 0 && r != gs.height() - 1 && c != gs.width() - 1) pinnedOut[i] = after[i];
        if (after[i] == before) continue;          // fuzzy-equal: not a visible move
        grow(before);
        for (int dr = -1; dr <= 1; ++dr) {
            for (int dc = -1; dc <= 1; ++dc) {
                const int cc = c + dc, rr = r + dr;
                if (cc < 0 || rr < 0 || cc >= gs.width() || rr >= gs.height()) continue;
                grow(after[rr * gs.width() + cc]);
            }
        }
    }
    if (x0 > x1) return;

    const QRect rc = QRectF(QPointF(x0, y0), QPointF(x1, y1)).toAlignedRect()
        .adjusted(-2, -2, 2, 2) & m_srcBounds;
    if (rc.isEmpty()) return;

    const int margin = m_precision + 3 + qMax(0, params.cleanup);
    ensureSnapshot(rc.adjusted(-margin, -margin, margin, margin) & m_srcBounds);
    renderWith(rc, m_scratch, params, m_pinned);

    painter->setCompositeOpId(COMPOSITE_COPY);
    painter->setOpacityU8(OPACITY_OPAQUE_U8);
    painter->bitBlt(rc.topLeft(), m_scratch, rc);
}

int KisCelWarpSession::rowCrossings(const QPolygonF &poly, qreal y, qreal *xs)
{
    // QPolygonF::containsPoint's rule (qt_polygon_isect_line), per edge:
    // horizontal edges (fuzzy) are skipped; an edge counts for a point at
    // (px, y) when y1 <= y < y2 and its crossing x <= px. The crossing does
    // not depend on px, so one pass serves the whole row.
    int n = 0;
    auto edge = [&](const QPointF &p1, const QPointF &p2) {
        qreal x1 = p1.x(), y1 = p1.y(), x2 = p2.x(), y2 = p2.y();
        if (qFuzzyCompare(y1, y2)) return;
        if (y2 < y1) {
            std::swap(x1, x2);
            std::swap(y1, y2);
        }
        if (y >= y1 && y < y2 && n < 16) xs[n++] = x1 + ((x2 - x1) / (y2 - y1)) * (y - y1);
    };
    if (poly.isEmpty()) return 0;
    for (int i = 1; i < poly.size(); ++i) edge(poly[i - 1], poly[i]);
    if (poly.last() != poly.first()) edge(poly.last(), poly.first());
    return n;
}

QRect KisCelWarpSession::cellsMeeting(const QRect &rc, const QRect &subGrid, const QVector<QPointF> &points) const
{
    // iterateThroughGrid visits cells (row, col) for row in [top, bottomRight.y)
    // and col in [left, bottomRight.x); a cell whose warped corners' aligned
    // bounds miss rc draws nothing (Op returns on an empty bb), so skipping
    // it here changes no pixel, only saves building its polygons
    const int gw = m_worker->gridSize().width();
    const QPoint end = subGrid.bottomRight();
    int c0 = INT_MAX, r0 = INT_MAX, c1 = -1, r1 = -1;
    for (int r = subGrid.top(); r < end.y(); ++r) {
        for (int c = subGrid.left(); c < end.x(); ++c) {
            const QPointF &a = points[r * gw + c], &b = points[r * gw + c + 1];
            const QPointF &d = points[(r + 1) * gw + c], &e = points[(r + 1) * gw + c + 1];
            const QRectF box(QPointF(qMin(qMin(a.x(), b.x()), qMin(d.x(), e.x())), qMin(qMin(a.y(), b.y()), qMin(d.y(), e.y()))),
                             QPointF(qMax(qMax(a.x(), b.x()), qMax(d.x(), e.x())), qMax(qMax(a.y(), b.y()), qMax(d.y(), e.y()))));
            // a little wider than Qt's toAlignedRect: a superset of cells is harmless
            if (std::floor(box.left()) - 1 > rc.right() || std::ceil(box.right()) + 1 < rc.left()
                || std::floor(box.top()) - 1 > rc.bottom() || std::ceil(box.bottom()) + 1 < rc.top()) continue;
            c0 = qMin(c0, c); c1 = qMax(c1, c);
            r0 = qMin(r0, r); r1 = qMax(r1, r);
        }
    }
    if (c1 < 0) return QRect();
    return QRect(QPoint(c0, r0), QSize(c1 - c0 + 2, r1 - r0 + 2));
}

void KisCelWarpSession::render(const QRect &rc, KisPaintDeviceSP dst, const KisCelSampler::Params &params)
{
    renderWith(rc, dst, params, pinnedPoints());
}

void KisCelWarpSession::renderWith(const QRect &rc, KisPaintDeviceSP dst, const KisCelSampler::Params &params,
                                   const QVector<QPointF> &pinned)
{
    using namespace GridIterationTools;

    const KoColorSpace *cs = m_snapshot->colorSpace();
    const int ps = int(cs->pixelSize());
    const int w = rc.width();

    QVector<quint8> out(w * rc.height() * ps, 0);      // holes stay transparent
    QVector<quint8> snap(w * rc.height() * ps);
    m_snapshot->readBytes(snap.data(), rc);

    struct Op {
        KisCelWarpSession *s;
        const QRect &rc;
        int ps;
        quint8 *out;
        const quint8 *snap;
        KisCelSampler sampler;
        QVector<quint8> cell;
        const KoMixColorsOp *mix;
        QVector<quint8> subPixels;
        bool palette;          // no new colours
        KisCelTraceCache *trace;   // traced modes, else null
        bool coverage;         // TracedCoverage: always 4x4, thin features weighted up
        quint8 *warped;        // per pixel of rc: resampled (not copied)
        QRect clip;            // the band of rc this Op writes (out / warped still index rc)
        QRect sourceArea;      // read + indexed once per render (empty: per cell)
        KisCelSampler local;   // per-cell source, when the shared one can't serve
        const KisCelSampler *active;

        void point(const QPointF &p, const qreal *jj, quint8 *dst)
        {
            if (trace) std::memcpy(dst, trace->colorAt(p), size_t(ps));
            else active->sample(p, jj, dst);
        }

        void operator()(const QPolygonF &srcP, const QPolygonF &dstP)
        {
            const QRect bb = dstP.boundingRect().toAlignedRect() & clip;
            if (bb.isEmpty()) return;

            const qreal eps = 1e-3;
            if (KisAlgebra2D::fuzzyPointCompare(srcP, dstP, eps)
                && KisAlgebra2D::isPolygonPixelAlignedRect(dstP, eps)) {
                for (int y = bb.top(); y <= bb.bottom(); ++y) {
                    const size_t o = (size_t(y - rc.y()) * rc.width() + (bb.x() - rc.x())) * ps;
                    std::memcpy(out + o, snap + o, size_t(bb.width()) * ps);
                }
                return;
            }

            // d(source)/d(destination), constant over the cell: the inverse
            // of the cell's mean forward derivative.
            qreal j[4] = {0, 0, 0, 0};
            const qreal sw = srcP[1].x() - srcP[0].x();
            const qreal sh = srcP[3].y() - srcP[0].y();
            if (qAbs(sw) > 1e-6 && qAbs(sh) > 1e-6) {
                const QPointF fu = ((dstP[1] - dstP[0]) + (dstP[2] - dstP[3])) / (2 * sw);
                const QPointF fv = ((dstP[3] - dstP[0]) + (dstP[2] - dstP[1])) / (2 * sh);
                const qreal det = fu.x() * fv.y() - fv.x() * fu.y();
                if (qAbs(det) > 1e-9) {
                    j[0] = fv.y() / det;  j[1] = -fv.x() / det;
                    j[2] = -fu.y() / det; j[3] = fu.x() / det;
                }
            }

            const int m = sampler.margin();
            const QRect sb = srcP.boundingRect().toAlignedRect().adjusted(-m, -m, m, m);
            if (trace) {
                // traced modes read the trace, never the sampler
            } else if (sourceArea.contains(sb)) {
                sampler.clipTo(sb);              // the same pixels this cell used to read alone
                active = &sampler;
            } else {
                cell.resize(sb.width() * sb.height() * ps);
                s->m_snapshot->readBytes(cell.data(), sb);
                local.setSource(cell.constData(), sb);
                active = &local;
            }

            // how many source pixels one destination pixel spans, per axis
            const int nx = coverage ? 4 : qBound(1, int(std::ceil(std::hypot(j[0], j[2]) - 0.25)), 4);
            const int ny = coverage ? 4 : qBound(1, int(std::ceil(std::hypot(j[1], j[3]) - 0.25)), 4);
            const qreal jSub[4] = {j[0] / nx, j[1] / ny, j[2] / nx, j[3] / ny};
            if (nx * ny > 1) subPixels.resize(nx * ny * ps);

            KisFourPointInterpolatorBackward interp(srcP, dstP);
            const bool valid = interp.isValid(0.1);
            const qreal noAA[4] = {0, 0, 0, 0};
            qreal xs[16];
            for (int y = bb.top(); y <= bb.bottom(); ++y) {
                if (valid) interp.setY(y);
                const int nxs = KisCelWarpSession::rowCrossings(dstP, y, xs);
                for (int x = bb.left(); x <= bb.right(); ++x) {
                    // odd-even: inside when an odd number of crossings lie at or left of x
                    int left = 0;
                    for (int k = 0; k < nxs; ++k) left += xs[k] <= x;
                    if (!(left & 1)) continue;
                    const size_t pi = size_t(y - rc.y()) * rc.width() + (x - rc.x());
                    quint8 *px = out + pi * ps;
                    warped[pi] = 1;
                    if (valid) {
                        interp.setX(x);
                        const QPointF c = interp.getValue();
                        if (nx * ny == 1) {
                            point(c, j, px);
                        } else {
                            // Squeezed: one source point can't stand for the
                            // several source pixels this pixel covers. Average
                            // a grid of samples over its footprint (J maps the
                            // pixel square to it), each antialiased for its
                            // own sub-pixel size.
                            int k = 0;
                            for (int sy = 0; sy < ny; ++sy) {
                                for (int sx = 0; sx < nx; ++sx, ++k) {
                                    const qreal dx = (sx + 0.5) / nx - 0.5, dy = (sy + 0.5) / ny - 0.5;
                                    const QPointF sp(c.x() + j[0] * dx + j[1] * dy, c.y() + j[2] * dx + j[3] * dy);
                                    point(sp, jSub, subPixels.data() + k * ps);
                                }
                            }
                            if (palette) {
                                // exact palette: no averaging; the colour most
                                // samples landed on (ties: the earliest, which
                                // is nearest the top-left; fine at this scale)
                                const int n = nx * ny;
                                int best = 0;
                                qreal bestCount = 0;
                                for (int a = 0; a < n; ++a) {
                                    bool repeat = false;      // scored already, as an earlier sample
                                    for (int b = 0; b < a && !repeat; ++b) {
                                        repeat = std::memcmp(subPixels.constData() + a * ps,
                                                             subPixels.constData() + b * ps, size_t(ps)) == 0;
                                    }
                                    if (repeat) continue;
                                    qreal count = 0;
                                    for (int b = 0; b < n; ++b) {
                                        count += std::memcmp(subPixels.constData() + a * ps,
                                                             subPixels.constData() + b * ps, size_t(ps)) == 0;
                                    }
                                    // coverage: a colour that is rare around
                                    // here (a thin line) counts up to double
                                    if (coverage) count *= 2.0 - trace->localShare(c, subPixels.constData() + a * ps);
                                    if (count > bestCount) { bestCount = count; best = a; }
                                }
                                std::memcpy(px, subPixels.constData() + best * ps, size_t(ps));
                            } else {
                                mix->mixColors(subPixels.constData(), nx * ny, px);
                            }
                        }
                    } else {
                        point(interp.fallbackSourcePoint(), noAA, px);
                    }
                }
            }
        }

        void finalize() {}
    };

    KisCelTraceCache *trace = nullptr;
    if (KisCelSampler::isTraced(params.kind)) {
        if (!m_trace) m_trace.reset(new KisCelTraceCache(m_snapshot));
        trace = m_trace.data();
    } else if (params.kind == KisCelSampler::Centreline) {
        if (!m_lines) {
            // lines must be whole: snapshot (and so watch) all the content
            // ponytail: whole-layer extraction per session; per-tile if big layers stall the first dab
            if (KisPaintDeviceSP dev = m_device.toStrongRef()) ensureSnapshot(dev->exactBounds() & m_srcBounds);
            m_lines.reset(new KisCelLines(m_snapshot, m_snapshot->exactBounds().adjusted(-2, -2, 2, 2) & m_srcBounds));
            m_fillTrace.reset(new KisCelTraceCache(m_lines->fillOnly()));
        }
        trace = m_fillTrace.data();
    }
    QVector<quint8> warped(size_t(w) * rc.height(), 0);
    Op op{this, rc, ps, out.data(), snap.constData(), KisCelSampler(cs, params), {}, cs->mixColorsOp(), {},
           KisCelSampler::isPaletteExact(params), trace, params.kind == KisCelSampler::TracedCoverage,
           warped.data(), rc, QRect(), KisCelSampler(cs, params), nullptr};
    const QRect subGrid = calculateCorrectSubGrid(m_srcBounds, m_precision,
                                                  m_worker->accumulatedStrokesBounds() | QRectF(rc),
                                                  m_worker->gridSize());
    // bands of rc on threads (each with its own sampler and buffers)
    const int bands = qBound(1, rc.height() / 24, 16);
    const QRect rcCells = cellsMeeting(rc, subGrid, pinned);

    // the source of every cell under the dab, read and indexed once
    QVector<quint8> sourceBytes;
    if (!trace && params.cleanup <= 0 && !rcCells.isEmpty()) {
        const QVector<QPointF> &orig = m_worker->originalPoints();
        const int gw = m_worker->gridSize().width(), m = op.sampler.margin();
        QRect area;
        const QPoint end = rcCells.bottomRight();
        for (int r = rcCells.top(); r < end.y(); ++r) {
            for (int c = rcCells.left(); c < end.x(); ++c) {
                const QPolygonF srcCell({orig[r * gw + c], orig[r * gw + c + 1],
                                         orig[(r + 1) * gw + c + 1], orig[(r + 1) * gw + c]});
                area |= srcCell.boundingRect().toAlignedRect().adjusted(-m, -m, m, m);
            }
        }
        sourceBytes.resize(size_t(area.width()) * area.height() * ps);
        m_snapshot->readBytes(sourceBytes.data(), area);
        op.sampler.setSource(sourceBytes.constData(), area);
        op.sourceArea = area;
    }
    auto renderBand = [&](int k) {
        const int y0 = rc.top() + rc.height() * k / bands, y1 = rc.top() + rc.height() * (k + 1) / bands;
        Op band = op;
        band.clip = QRect(rc.left(), y0, rc.width(), y1 - y0);
        if (rcCells.isEmpty()) return;
        const QRect cells = bands == 1 ? rcCells : cellsMeeting(band.clip, rcCells, pinned);
        if (cells.isEmpty()) return;
        RegularGridIndexesOp indexes(m_worker->gridSize());
        iterateThroughGrid<AlwaysCompletePolygonPolicy>(band, indexes, m_worker->gridSize(),
                                                        m_worker->originalPoints(), pinned, cells);
    };
    celParallelFor(bands, renderBand);

    if (params.kind == KisCelSampler::Centreline && m_lines) {
        // forward map: bilinear inside the (axis-aligned) source grid cell
        const QSize gs = m_worker->gridSize();
        const QVector<QPointF> &orig = m_worker->originalPoints();
        QVector<qreal> xs(gs.width()), ys(gs.height());
        for (int c = 0; c < gs.width(); ++c) xs[c] = orig[c].x();
        for (int r = 0; r < gs.height(); ++r) ys[r] = orig[r * gs.width()].y();
        auto cellOf = [](const QVector<qreal> &v, qreal t) {
            const int i = int(std::upper_bound(v.begin(), v.end(), t) - v.begin()) - 1;
            return qBound(0, i, v.size() - 2);
        };
        auto forward = [&](const QPointF &p) {
            if (gs.width() < 2 || gs.height() < 2) return p;
            const int c = cellOf(xs, p.x()), r = cellOf(ys, p.y());
            const qreal fx = qBound<qreal>(0, (p.x() - xs[c]) / qMax<qreal>(1e-9, xs[c + 1] - xs[c]), 1);
            const qreal fy = qBound<qreal>(0, (p.y() - ys[r]) / qMax<qreal>(1e-9, ys[r + 1] - ys[r]), 1);
            const int i = r * gs.width() + c;
            const QPointF d00 = pinned[i] - orig[i], d10 = pinned[i + 1] - orig[i + 1];
            const QPointF d01 = pinned[i + gs.width()] - orig[i + gs.width()];
            const QPointF d11 = pinned[i + gs.width() + 1] - orig[i + gs.width() + 1];
            return p + (d00 * (1 - fx) + d10 * fx) * (1 - fy) + (d01 * (1 - fx) + d11 * fx) * fy;
        };
        m_lines->draw(forward, rc, out.data(), warped.constData(), ps);
    }

    // Areas the grid doesn't cover (outside the image bounds) stay as they were.
    dst->clear(rc);
    dst->writeBytes(out.constData(), rc);
}
