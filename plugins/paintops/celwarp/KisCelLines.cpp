/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisCelLines.h"

#include <QHash>
#include <QPoint>
#include <QSet>
#include <cmath>
#include <cstring>

#include <KoColor.h>
#include <KoColorSpace.h>
#include <kis_paint_device.h>

namespace {
// 8 neighbours, clockwise from north (Zhang-Suen's P2..P9)
const int DX[8] = {0, 1, 1, 1, 0, -1, -1, -1};
const int DY[8] = {-1, -1, 0, 1, 1, 1, 0, -1};

inline quint64 edgeKey(int a, int b)
{
    return a < b ? (quint64(quint32(a)) << 32) | quint32(b) : (quint64(quint32(b)) << 32) | quint32(a);
}
}

KisCelLines::KisCelLines(KisPaintDeviceSP source, const QRect &area)
{
    const KoColorSpace *cs = source->colorSpace();
    const int ps = int(cs->pixelSize());
    m_fillOnly = new KisPaintDevice(cs);
    m_fillOnly->setDefaultPixel(source->defaultPixel());
    m_fillOnly->setDefaultBounds(source->defaultBounds());
    if (area.isEmpty()) return;

    const int W = area.width(), H = area.height(), n = W * H;
    QVector<quint8> raw(size_t(n) * ps);
    source->readBytes(raw.data(), area);
    auto px = [&](int i) { return raw.constData() + size_t(i) * ps; };

    // exact-colour labels; all fully transparent pixels share one label
    QVector<int> lab(n);
    QVector<QByteArray> palette;
    QHash<QByteArray, int> index;
    int transparent = -1;
    for (int i = 0; i < n; ++i) {
        const bool clear = cs->opacityU8(px(i)) == 0;
        if (clear && transparent >= 0) { lab[i] = transparent; continue; }
        const QByteArray k(reinterpret_cast<const char *>(px(i)), ps);
        auto f = index.constFind(k);
        if (f != index.constEnd() && !clear) { lab[i] = f.value(); continue; }
        lab[i] = palette.size();
        if (clear) transparent = lab[i];
        else index.insert(k, lab[i]);
        palette.append(k);
    }
    auto in = [&](int x, int y) { return x >= 0 && y >= 0 && x < W && y < H; };

    // fill = covered by some uniform 3x3 block of its colour
    QVector<quint8> fill(n, 0);
    for (int y = 1; y + 1 < H; ++y) {
        for (int x = 1; x + 1 < W; ++x) {
            const int l = lab[y * W + x];
            bool uniform = true;
            for (int k = 0; k < 8 && uniform; ++k) uniform = lab[(y + DY[k]) * W + x + DX[k]] == l;
            if (!uniform) continue;
            for (int k = 0; k < 8; ++k) fill[(y + DY[k]) * W + x + DX[k]] = 1;
            fill[y * W + x] = 1;
        }
    }

    // line components: 8-connected thin pixels of one colour
    QVector<int> comp(n, -1);
    QVector<quint8> line(n, 0);
    QVector<int> compSize;
    {
        QVector<int> stack, members;
        for (int s = 0; s < n; ++s) {
            if (fill[s] || comp[s] >= 0 || lab[s] == transparent) continue;
            const int id = compSize.size();
            stack = {s};
            members.clear();
            comp[s] = id;
            int touch = 0;
            while (!stack.isEmpty()) {
                const int i = stack.takeLast();
                members.append(i);
                const int x = i % W, y = i / W;
                bool hugs = false;
                for (int k = 0; k < 8; ++k) {
                    const int nx = x + DX[k], ny = y + DY[k];
                    if (!in(nx, ny)) continue;
                    const int j = ny * W + nx;
                    if (lab[j] != lab[i]) continue;
                    if (fill[j]) { hugs = hugs || (k % 2 == 0); continue; }   // 4-neighbour of own fill
                    if (comp[j] < 0) { comp[j] = id; stack.append(j); }
                }
                touch += hugs;
            }
            // ponytail: fixed thresholds; staircase edges of fills hug them
            const bool isLine = members.size() >= 4 && touch <= members.size() * 3 / 10;
            compSize.append(isLine ? members.size() : 0);
            if (isLine) for (int i : members) line[i] = 1;
        }
    }

    // Zhang-Suen thinning of the line pixels, neighbours = same colour
    QVector<quint8> skel = line;
    auto on = [&](int x, int y, int l) { return in(x, y) && skel[y * W + x] && lab[y * W + x] == l; };
    for (bool changed = true; changed;) {
        changed = false;
        for (int pass = 0; pass < 2; ++pass) {
            QVector<int> drop;
            for (int i = 0; i < n; ++i) {
                if (!skel[i]) continue;
                const int x = i % W, y = i / W, l = lab[i];
                int p[8], b = 0, a = 0;
                for (int k = 0; k < 8; ++k) { p[k] = on(x + DX[k], y + DY[k], l); b += p[k]; }
                for (int k = 0; k < 8; ++k) a += !p[k] && p[(k + 1) % 8];
                if (b < 2 || b > 6 || a != 1) continue;
                if (pass == 0 ? (p[0] && p[2] && p[4]) || (p[2] && p[4] && p[6])
                              : (p[0] && p[2] && p[6]) || (p[0] && p[4] && p[6])) continue;
                drop.append(i);
            }
            for (int i : drop) skel[i] = 0;
            changed = changed || !drop.isEmpty();
        }
    }
    QVector<int> skelCount(compSize.size(), 0);
    for (int i = 0; i < n; ++i) if (skel[i]) skelCount[comp[i]]++;

    // skeleton graph: 4-neighbours, diagonals only where no 4-path exists
    auto neighbours = [&](int i, int out[8]) {
        const int x = i % W, y = i / W, l = lab[i];
        int m = 0;
        for (int k = 0; k < 8; ++k) {
            const int nx = x + DX[k], ny = y + DY[k];
            if (!on(nx, ny, l)) continue;
            if (k % 2 == 1 && (on(x + DX[k], y, l) || on(x, y + DY[k], l))) continue;
            out[m++] = ny * W + nx;
        }
        return m;
    };
    QSet<quint64> usedEdges;
    QVector<quint8> seen(n, 0);
    auto addLine = [&](QVector<int> chain, bool closed) {
        if (chain.size() < 2) return;
        Line L;
        L.closed = closed;
        const int c = comp[chain.first()];
        L.width = qBound(1, int(std::lround(qreal(compSize[c]) / qMax(1, skelCount[c]))), 2);
        L.color = palette[lab[chain.first()]];
        for (int i : chain) L.points.append(QPointF(area.x() + i % W, area.y() + i / W));
        // light smoothing, ends pinned (they meet other lines or stop)
        const int m = L.points.size();
        for (int it = 0; it < 3; ++it) {
            QVector<QPointF> s = L.points;
            for (int k = 0; k < m; ++k) {
                if (!closed && (k == 0 || k == m - 1)) continue;
                s[k] = 0.25 * L.points[(k + m - 1) % m] + 0.5 * L.points[k] + 0.25 * L.points[(k + 1) % m];
            }
            L.points = s;
        }
        m_lines.append(L);
    };
    auto walk = [&](int from, int next) {
        QVector<int> chain = {from};
        int prev = from, cur = next;
        usedEdges.insert(edgeKey(from, next));
        while (true) {
            chain.append(cur);
            seen[cur] = 1;
            int nb[8];
            const int d = neighbours(cur, nb);
            if (d != 2 || cur == from) break;
            const int nxt = nb[0] == prev ? nb[1] : nb[0];
            if (usedEdges.contains(edgeKey(cur, nxt))) break;
            usedEdges.insert(edgeKey(cur, nxt));
            prev = cur;
            cur = nxt;
        }
        return chain;
    };
    // open chains between endpoints / junctions
    for (int i = 0; i < n; ++i) {
        if (!skel[i]) continue;
        int nb[8];
        const int d = neighbours(i, nb);
        if (d == 2) continue;
        seen[i] = 1;
        if (d == 0) { addLine({i, i}, false); continue; }          // a dot
        for (int k = 0; k < d; ++k) {
            if (!usedEdges.contains(edgeKey(i, nb[k]))) addLine(walk(i, nb[k]), false);
        }
    }
    // what's left are loops
    for (int i = 0; i < n; ++i) {
        if (!skel[i] || seen[i]) continue;
        int nb[8];
        if (neighbours(i, nb) != 2) continue;
        seen[i] = 1;
        QVector<int> chain = walk(i, nb[0]);
        if (chain.last() == i) chain.removeLast();
        addLine(chain, true);
    }

    // fill-only: line pixels take the most common fill colour next to them
    QVector<int> lab2 = lab;
    QVector<quint8> pending = line;
    for (int pass = 0; pass < 16; ++pass) {
        QVector<QPair<int, int>> resolved;
        for (int i = 0; i < n; ++i) {
            if (!pending[i]) continue;
            const int x = i % W, y = i / W;
            int cand[8], cnt[8], m = 0;
            for (int k = 0; k < 8; ++k) {
                const int nx = x + DX[k], ny = y + DY[k];
                if (!in(nx, ny) || pending[ny * W + nx]) continue;
                const int l = lab2[ny * W + nx];
                int c = 0;
                while (c < m && cand[c] != l) ++c;
                if (c == m) { cand[m] = l; cnt[m++] = 0; }
                cnt[c]++;
            }
            if (!m) continue;
            int best = 0;
            for (int c = 1; c < m; ++c) if (cnt[c] > cnt[best]) best = c;
            resolved.append({i, cand[best]});
        }
        if (resolved.isEmpty()) break;
        for (const auto &r : resolved) { lab2[r.first] = r.second; pending[r.first] = 0; }
    }
    QVector<quint8> out(raw.size());
    for (int i = 0; i < n; ++i) {
        std::memcpy(out.data() + size_t(i) * ps, palette[lab2[i]].constData(), size_t(ps));
    }
    m_fillOnly->writeBytes(out.constData(), area);
}

KisCelLines::~KisCelLines() = default;

QVector<QPoint> KisCelLines::rasterize(const QVector<QPointF> &points, bool closed)
{
    QVector<QPoint> r;
    auto push = [&](const QPoint &c) {
        if (!r.isEmpty() && r.last() == c) return;
        // pixel-perfect: drop the corner of an L (a-b-c with a, c diagonal)
        if (r.size() >= 2) {
            const QPoint a = r[r.size() - 2], b = r.last();
            if (std::abs(a.x() - c.x()) == 1 && std::abs(a.y() - c.y()) == 1
                && (b.x() == a.x() || b.y() == a.y()) && (b.x() == c.x() || b.y() == c.y())) {
                r.removeLast();
            }
        }
        r.append(c);
    };
    const int m = points.size();
    const int segs = closed ? m : m - 1;
    if (m == 1 || segs <= 0) {
        if (m) push(QPoint(qRound(points[0].x()), qRound(points[0].y())));
        return r;
    }
    for (int s = 0; s < segs; ++s) {
        const QPoint a(qRound(points[s].x()), qRound(points[s].y()));
        const QPoint b(qRound(points[(s + 1) % m].x()), qRound(points[(s + 1) % m].y()));
        // Bresenham a -> b
        int x = a.x(), y = a.y();
        const int dx = std::abs(b.x() - x), dy = -std::abs(b.y() - y);
        const int sx = x < b.x() ? 1 : -1, sy = y < b.y() ? 1 : -1;
        int err = dx + dy;
        while (true) {
            push(QPoint(x, y));
            if (x == b.x() && y == b.y()) break;
            const int e2 = 2 * err;
            if (e2 >= dy) { err += dy; x += sx; }
            if (e2 <= dx) { err += dx; y += sy; }
        }
    }
    return r;
}

void KisCelLines::draw(const std::function<QPointF(const QPointF &)> &forward, const QRect &rc, quint8 *out,
                       const quint8 *mask, int ps) const
{
    QVector<QPointF> mapped;
    for (const Line &L : m_lines) {
        mapped.resize(L.points.size());
        QRectF bb;
        for (int k = 0; k < L.points.size(); ++k) {
            mapped[k] = forward(L.points[k]);
            bb |= QRectF(mapped[k], QSizeF(1e-3, 1e-3));
        }
        if (!bb.toAlignedRect().adjusted(-3, -3, 3, 3).intersects(rc)) continue;
        for (const QPoint &p : rasterize(mapped, L.closed)) {
            for (int oy = 0; oy < L.width; ++oy) {
                for (int ox = 0; ox < L.width; ++ox) {
                    const int x = p.x() + ox, y = p.y() + oy;
                    if (!rc.contains(x, y)) continue;
                    const size_t i = size_t(y - rc.y()) * rc.width() + (x - rc.x());
                    if (mask[i]) std::memcpy(out + i * ps, L.color.constData(), size_t(ps));
                }
            }
        }
    }
}
