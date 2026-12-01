/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisCelTrace.h"

#include <QPainter>
#include <QPainterPath>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <numeric>

#include <KoColorSpace.h>
#include <kis_paint_device.h>

#ifdef HAVE_POTRACE
extern "C" {
#include <potracelib.h>
}
#endif

namespace {
constexpr int TILE = 64;        // traced tile size (pixels)
constexpr int MARGIN = 8;       // context traced around a tile, so curves meet across tiles
constexpr int SUB = 8;          // label map resolution per pixel
constexpr int SPAN = TILE + 2 * MARGIN;

/// Unique across every cache, so a thread's tile memory never matches a
/// different (or since invalidated) cache.
QAtomicInteger<quint64> s_generations {0};

/// Per thread: the last tile looked up (most lookups hit it again).
struct LastTile {
    quint64 generation {0};
    quint64 key {0};
    void *tile {nullptr};
};
thread_local LastTile t_last;

inline quint64 key(const QPoint &p)
{
    return (quint64(quint32(p.x())) << 32) | quint32(p.y());
}

inline int floorDiv(int a, int b)
{
    return a >= 0 ? a / b : -((-a + b - 1) / b);
}
}

bool KisCelTraceCache::isAvailable()
{
#ifdef HAVE_POTRACE
    return true;
#else
    return false;
#endif
}

KisCelTraceCache::KisCelTraceCache(KisPaintDeviceSP snapshot)
    : m_snapshot(snapshot)
    , m_pixelSize(int(snapshot->pixelSize()))
    , m_generation(++s_generations)       // never matches another cache's tile memory
{
}

void KisCelTraceCache::clear()
{
    m_generation = ++s_generations;
    m_tiles.clear();
}

void KisCelTraceCache::invalidate(const QRect &rc)
{
    if (rc.isEmpty() || m_tiles.isEmpty()) return;
    m_generation = ++s_generations;
    // a tile depends on its margin too
    const QRect grown = rc.adjusted(-MARGIN, -MARGIN, MARGIN, MARGIN);
    const int c0 = floorDiv(grown.left(), TILE), c1 = floorDiv(grown.right(), TILE);
    const int r0 = floorDiv(grown.top(), TILE), r1 = floorDiv(grown.bottom(), TILE);
    for (int r = r0; r <= r1; ++r) {
        for (int c = c0; c <= c1; ++c) {
            m_tiles.remove(key(QPoint(c, r)));
        }
    }
}

KisCelTraceCache::Tile &KisCelTraceCache::tileFor(const QPoint &tilePos)
{
    const quint64 k = key(tilePos);
    if (t_last.tile && t_last.generation == m_generation && t_last.key == k) {
        return *static_cast<Tile *>(t_last.tile);
    }
    Tile *found = nullptr;
    {
        QReadLocker r(&m_lock);
        auto it = m_tiles.constFind(k);
        if (it != m_tiles.constEnd()) found = it.value().data();
    }
    if (!found) {
        QSharedPointer<Tile> fresh(new Tile);
        trace(*fresh, tilePos);            // outside the lock: tracing is the slow part
        QWriteLocker w(&m_lock);
        auto it = m_tiles.find(k);
        if (it == m_tiles.end()) it = m_tiles.insert(k, fresh);
        found = it.value().data();
    }
    t_last = {m_generation, k, found};
    return *found;
}

void KisCelTraceCache::trace(Tile &tile, const QPoint &tilePos)
{
    const QRect area(tilePos.x() * TILE - MARGIN, tilePos.y() * TILE - MARGIN, SPAN, SPAN);
    const KoColorSpace *cs = m_snapshot->colorSpace();
    QVector<quint8> raw(SPAN * SPAN * m_pixelSize);
    m_snapshot->readBytes(raw.data(), area);

    // labels: exact colours; every fully transparent pixel is one colour
    tile.labels1.resize(SPAN * SPAN);
    tile.palette.clear();
    QVector<int> counts;
    QHash<QByteArray, int> index;
    QByteArray transparentKey(m_pixelSize, char(0));
    for (int i = 0; i < SPAN * SPAN; ++i) {
        const quint8 *px = raw.constData() + i * m_pixelSize;
        QByteArray k = cs->opacityU8(px) == 0 ? transparentKey
                                              : QByteArray(reinterpret_cast<const char *>(px), m_pixelSize);
        auto f = index.find(k);
        int l;
        if (f == index.end()) {
            if (tile.palette.size() >= 255) {
                l = 0;                      // ponytail: >255 colours in a tile collapse into label 0 (not cel art)
            } else {
                l = tile.palette.size();
                index.insert(k, l);
                tile.palette.append(QByteArray(reinterpret_cast<const char *>(px), m_pixelSize));
                counts.append(0);
            }
        } else {
            l = f.value();
        }
        tile.labels1[i] = quint8(l);
        counts[l]++;
    }

    // fallback for any gap between traced shapes: nearest pixel, upscaled
    tile.labels8 = QImage(TILE * SUB, TILE * SUB, QImage::Format_Grayscale8);
    for (int y = 0; y < TILE * SUB; ++y) {
        uchar *row = tile.labels8.scanLine(y);
        const int sy = MARGIN + y / SUB;
        for (int x = 0; x < TILE * SUB; ++x) {
            row[x] = tile.labels1[sy * SPAN + MARGIN + x / SUB];
        }
    }

#ifdef HAVE_POTRACE
    // Trace each colour; draw big regions first so thin features end on top.
    QVector<int> order(tile.palette.size());
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), [&](int a, int b) { return counts[a] > counts[b]; });

    constexpr int BITS = 8 * int(sizeof(potrace_word));
    const int dy = (SPAN + BITS - 1) / BITS;
    QVector<potrace_word> words(dy * SPAN);
    potrace_param_t *param = potrace_param_default();
    param->turdsize = 0;
    param->alphamax = 1.0;
    param->opticurve = 1;
    param->opttolerance = 0.2;

    QPainter p(&tile.labels8);
    p.setRenderHint(QPainter::Antialiasing, false);
    p.scale(SUB, SUB);
    p.translate(-MARGIN, -MARGIN);
    p.setPen(Qt::NoPen);

    for (int l : order) {
        if (counts[l] == SPAN * SPAN) break;          // the tile is one colour
        std::fill(words.begin(), words.end(), potrace_word(0));
        for (int y = 0; y < SPAN; ++y) {
            for (int x = 0; x < SPAN; ++x) {
                if (tile.labels1[y * SPAN + x] == l) {
                    words[y * dy + x / BITS] |= potrace_word(1) << (BITS - 1 - x % BITS);
                }
            }
        }
        potrace_bitmap_t bm;
        bm.w = SPAN;
        bm.h = SPAN;
        bm.dy = dy;
        bm.map = words.data();
        potrace_state_t *st = potrace_trace(param, &bm);
        if (!st || st->status != POTRACE_STATUS_OK) {
            if (st) potrace_state_free(st);
            continue;
        }
        // potrace's y runs with the scanline index, so its coordinates are
        // our pixel-corner coordinates directly
        QPainterPath path;
        path.setFillRule(Qt::OddEvenFill);
        for (potrace_path_t *pp = st->plist; pp; pp = pp->next) {
            const potrace_curve_t &c = pp->curve;
            if (c.n <= 0) continue;
            path.moveTo(c.c[c.n - 1][2].x, c.c[c.n - 1][2].y);
            for (int i = 0; i < c.n; ++i) {
                if (c.tag[i] == POTRACE_CORNER) {
                    path.lineTo(c.c[i][1].x, c.c[i][1].y);
                    path.lineTo(c.c[i][2].x, c.c[i][2].y);
                } else {
                    path.cubicTo(c.c[i][0].x, c.c[i][0].y, c.c[i][1].x, c.c[i][1].y, c.c[i][2].x, c.c[i][2].y);
                }
            }
            path.closeSubpath();
        }
        potrace_state_free(st);
        p.setBrush(QColor(l, l, l));
        p.drawPath(path);
    }
    p.end();
    potrace_param_free(param);
#endif
}

const quint8 *KisCelTraceCache::colorAt(const QPointF &pt)
{
    // pixel centres on integers -> pixel-corner coordinates
    const qreal x = pt.x() + 0.5, y = pt.y() + 0.5;
    const int px = int(std::floor(x)), py = int(std::floor(y));
    const QPoint tilePos(floorDiv(px, TILE), floorDiv(py, TILE));
    Tile &t = tileFor(tilePos);
    const int lx = qBound(0, int(std::floor((x - tilePos.x() * TILE) * SUB)), TILE * SUB - 1);
    const int ly = qBound(0, int(std::floor((y - tilePos.y() * TILE) * SUB)), TILE * SUB - 1);
    const int l = t.labels8.constScanLine(ly)[lx];
    return reinterpret_cast<const quint8 *>(t.palette[qMin(l, t.palette.size() - 1)].constData());
}

qreal KisCelTraceCache::localShare(const QPointF &pt, const quint8 *color)
{
    const int cx = int(std::floor(pt.x() + 0.5)), cy = int(std::floor(pt.y() + 0.5));
    const QPoint tilePos(floorDiv(cx, TILE), floorDiv(cy, TILE));
    Tile &t = tileFor(tilePos);
    // the colour's label in this tile
    int label = -1;
    for (int l = 0; l < t.palette.size(); ++l) {
        if (std::memcmp(t.palette[l].constData(), color, size_t(m_pixelSize)) == 0) { label = l; break; }
    }
    if (label < 0) return 0.0;
    const int ox = cx - tilePos.x() * TILE + MARGIN, oy = cy - tilePos.y() * TILE + MARGIN;
    int n = 0, hit = 0;
    for (int y = oy - 2; y <= oy + 2; ++y) {
        for (int x = ox - 2; x <= ox + 2; ++x) {
            if (x < 0 || y < 0 || x >= SPAN || y >= SPAN) continue;
            ++n;
            hit += t.labels1[y * SPAN + x] == label;
        }
    }
    return n ? qreal(hit) / n : 0.0;
}
