/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_CEL_SAMPLER_H
#define KIS_CEL_SAMPLER_H

#include <QRect>
#include <QPointF>
#include <QVector>
#include <cmath>
#include <cstring>

#include <KoColorSpace.h>
#include <KoMixColorsOp.h>

/**
 * Resampler for flat, cel-shaded art.
 *
 * Plain colour filters (bilinear, bicubic) blend neighbouring flat colours
 * into ramps, so a stretched cel edge turns into a blur. This sampler
 * treats every distinct colour as a region instead:
 *
 *  - each region's indicator (1 on its pixels, 0 elsewhere) is interpolated
 *    with a kernel blended between Catmull-Rom (faithful) and a cubic
 *    B-spline (smooth): `smoothness` in [0, 1];
 *  - the region with the highest score wins and its exact colour is used,
 *    so no colours are invented;
 *  - `lineBias` favours regions with fewer taps in the 4x4 neighbourhood:
 *    thin features (1-px outlines, glints) stay connected instead of
 *    breaking into dots at 2x2 saddles;
 *  - with `antialias`, the boundary between the winner and the runner-up
 *    gets a 1-destination-pixel ramp: the score gap divided by its
 *    gradient (mapped to destination pixels through the warp's Jacobian)
 *    is the distance to the boundary. Only those two colours are mixed.
 *
 * `cleanup` (radius, 0 = off) first runs a mode filter over the source:
 * each pixel takes the most common colour in its (2r+1)^2 neighbourhood
 * (ties keep the pixel). A pixel whose colour continues on two opposite
 * sides (N-S, E-W or a diagonal pair) is part of a line and is kept, so
 * 1-px outlines survive while specks and staircase corners are voted away.
 * It is the median's categorical cousin - a colour
 * median would invent colours at edges, this keeps the palette exact -
 * and it irons out staircases and 1-px noise at the cost of small details.
 *
 * Pixel centres are on integer coordinates (KisRandomSubAccessor's
 * convention). With smoothness <= 0.5 a sample on a pixel centre returns
 * that pixel exactly, so unwarped areas stay bit-identical.
 */
class KisCelSampler
{
public:
    /// Regions: each colour's area blurred (gaussian, sigma 1 px), the
    /// strongest wins. Traced / TracedCoverage are rendered through
    /// KisCelTraceCache by the session; here they fall back to Cel.
    enum Kind { Cel = 0, Bilinear = 1, Regions = 2, Traced = 3, TracedCoverage = 4, Centreline = 5 };
    static bool isTraced(Kind k) { return k == Traced || k == TracedCoverage; }

    struct Params {
        Kind kind {Cel};
        qreal smoothness {0.5};
        qreal lineBias {0.3};
        bool antialias {true};
        int cleanup {0};
    };
    /// Every output pixel is a colour of the source.
    static bool isPaletteExact(const Params &p)
    {
        return p.kind != Bilinear && !(p.kind == Cel && p.antialias);
    }

    KisCelSampler(const KoColorSpace *cs, const Params &p)
        : m_cs(cs)
        , m_mix(cs->mixColorsOp())
        , m_ps(int(cs->pixelSize()))
        , m_p(p)
        , m_transparent(m_ps, 0)
    {
        m_cs->setOpacity(m_transparent.data(), quint8(0), 1);
    }

    /// Source pixels for the following samples: `data` holds `rect`, row-major.
    void setSource(const quint8 *data, const QRect &rect)
    {
        m_data = data;
        m_rect = rect;
        m_base = rect;
        const int n = rect.width() * rect.height();
        m_keys.resize(n);
        for (int i = 0; i < n; ++i) {
            m_keys[i] = key(data + size_t(i) * m_ps);
        }
        if (m_p.cleanup > 0) modeFilter();
    }

    /// See only `clip` of the current source (inside it): taps outside read
    /// transparent, as if `clip` alone had been set. Not with cleanup (the
    /// filtered colours depend on where the source ends).
    void clipTo(const QRect &clip)
    {
        m_rect = clip & m_base;
    }

    /// Margin the source rect needs beyond the sampled area.
    int margin() const { return 3 + qMax(0, m_p.cleanup); }

    /**
     * Sample at source point `s`. `j` = d(source)/d(destination) as
     * {dsx/ddx, dsx/ddy, dsy/ddx, dsy/ddy}; all zeros disables antialiasing.
     */
    void sample(const QPointF &s, const qreal j[4], quint8 *dst) const
    {
        const int x0 = int(std::floor(s.x()));
        const int y0 = int(std::floor(s.y()));
        const qreal fx = s.x() - x0;
        const qreal fy = s.y() - y0;

        if (m_p.kind == Regions) {
            sampleRegions(s, x0, y0, dst);
            return;
        }
        if (m_p.kind == Bilinear) {
            const quint8 *px[4] = {tap(x0, y0), tap(x0 + 1, y0), tap(x0, y0 + 1), tap(x0 + 1, y0 + 1)};
            qint16 w[4] = {qint16(qRound((1 - fx) * (1 - fy) * 255)), qint16(qRound(fx * (1 - fy) * 255)),
                           qint16(qRound((1 - fx) * fy * 255)), 0};
            w[3] = qint16(255 - w[0] - w[1] - w[2]);
            m_mix->mixColors(px, w, 4, dst, 255);
            return;
        }

        // 4x4 taps around the sample, offsets -1..2
        quint64 keys[16];
        const quint8 *pix[16];
        bool uniform = true;
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 4; ++c) {
                const int t = r * 4 + c;
                pix[t] = tap(x0 - 1 + c, y0 - 1 + r, &keys[t]);
                uniform = uniform && keys[t] == keys[0];
            }
        }
        if (uniform) {
            std::memcpy(dst, pix[5], size_t(m_ps));
            return;
        }

        qreal wx[4], wy[4], dwx[4], dwy[4];
        kernel(fx, wx);
        kernel(fy, wy);

        // regions present among the taps
        quint64 lkey[16];
        qreal lscore[16];
        int lcount[16];
        int lfirst[16];
        int tapLabel[16];
        int nl = 0;
        for (int t = 0; t < 16; ++t) {
            const qreal w = wy[t / 4] * wx[t % 4];
            int l = 0;
            while (l < nl && lkey[l] != keys[t]) ++l;
            if (l == nl) {
                lkey[l] = keys[t];
                lscore[l] = 0;
                lcount[l] = 0;
                lfirst[l] = t;
                ++nl;
            }
            lscore[l] += w;
            lcount[l]++;
            tapLabel[t] = l;
        }

        int a = -1, b = -1;
        qreal adjA = -1e30, adjB = -1e30;
        for (int l = 0; l < nl; ++l) {
            const qreal adj = lscore[l] + m_p.lineBias * (1.0 - lcount[l] / 16.0) * qMax<qreal>(lscore[l], 0.0);
            if (adj > adjA) {
                b = a; adjB = adjA;
                a = l; adjA = adj;
            } else if (adj > adjB) {
                b = l; adjB = adj;
            }
        }

        const quint8 *cA = pix[lfirst[a]];
        if (!m_p.antialias || b < 0 || m_p.kind != Cel) {
            std::memcpy(dst, cA, size_t(m_ps));
            return;
        }

        // gap = indicator(A) - indicator(B), and its gradient in source space
        kernelDerivative(fx, dwx);
        kernelDerivative(fy, dwy);
        qreal gap = 0, gsx = 0, gsy = 0;
        for (int t = 0; t < 16; ++t) {
            const int ind = tapLabel[t] == a ? 1 : (tapLabel[t] == b ? -1 : 0);
            if (!ind) continue;
            const int r = t / 4, c = t % 4;
            gap += ind * wy[r] * wx[c];
            gsx += ind * wy[r] * dwx[c];
            gsy += ind * dwy[r] * wx[c];
        }
        // chain rule into destination pixels
        const qreal gdx = gsx * j[0] + gsy * j[2];
        const qreal gdy = gsx * j[1] + gsy * j[3];
        const qreal g = std::sqrt(gdx * gdx + gdy * gdy);
        const qreal cov = g > 1e-9 ? qBound<qreal>(0.5, 0.5 + gap / g, 1.0) : 1.0;

        const qint16 wA = qint16(qRound(cov * 255));
        if (wA >= 255) {
            std::memcpy(dst, cA, size_t(m_ps));
            return;
        }
        const quint8 *two[2] = {cA, pix[lfirst[b]]};
        const qint16 w2[2] = {wA, qint16(255 - wA)};
        m_mix->mixColors(two, w2, 2, dst, 255);
    }

private:
    /// Gaussian-blurred colour masks at `s` (6x6 taps), argmax; thin-line
    /// bias as in Cel. Never blends.
    void sampleRegions(const QPointF &s, int x0, int y0, quint8 *dst) const
    {
        quint64 lkey[36];
        qreal lscore[36];
        int lcount[36];
        const quint8 *lpix[36];
        int nl = 0;
        for (int r = -2; r <= 3; ++r) {
            const qreal dy = y0 + r - s.y();
            for (int c = -2; c <= 3; ++c) {
                const qreal dx = x0 + c - s.x();
                quint64 k;
                const quint8 *p = tap(x0 + c, y0 + r, &k);
                const qreal w = std::exp(-(dx * dx + dy * dy) / 2);
                int l = 0;
                while (l < nl && lkey[l] != k) ++l;
                if (l == nl) { lkey[l] = k; lscore[l] = 0; lcount[l] = 0; lpix[l] = p; ++nl; }
                lscore[l] += w;
                lcount[l]++;
            }
        }
        int best = 0;
        qreal bestAdj = -1;
        for (int l = 0; l < nl; ++l) {
            const qreal adj = lscore[l] * (1 + m_p.lineBias * (1.0 - lcount[l] / 36.0));
            if (adj > bestAdj) { bestAdj = adj; best = l; }
        }
        std::memcpy(dst, lpix[best], size_t(m_ps));
    }

    void modeFilter()
    {
        const int w = m_rect.width(), h = m_rect.height(), r = m_p.cleanup;
        m_filtered.resize(w * h * m_ps);
        QVector<quint64> keys(w * h);
        quint64 cand[49];
        int count[49];
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const int i = y * w + x;
                if (onLine(x, y, w, h)) {
                    keys[i] = m_keys[i];
                    std::memcpy(m_filtered.data() + size_t(i) * m_ps, m_data + size_t(i) * m_ps, size_t(m_ps));
                    continue;
                }
                int nc = 0, best = -1, bestCount = 0, bestSrc = i;
                for (int dy = -r; dy <= r; ++dy) {
                    const int yy = y + dy;
                    if (yy < 0 || yy >= h) continue;
                    for (int dx = -r; dx <= r; ++dx) {
                        const int xx = x + dx;
                        if (xx < 0 || xx >= w) continue;
                        const quint64 k = m_keys[yy * w + xx];
                        int c = 0;
                        while (c < nc && cand[c] != k) ++c;
                        if (c == nc) { cand[c] = k; count[c] = 0; ++nc; }
                        const int n = ++count[c];
                        // strictly more wins; a tie never unseats the pixel itself
                        if (n > bestCount || (n == bestCount && k == m_keys[i])) {
                            best = c; bestCount = n;
                            bestSrc = k == m_keys[i] ? i : yy * w + xx;
                        }
                    }
                }
                Q_UNUSED(best);
                keys[i] = m_keys[bestSrc];
                std::memcpy(m_filtered.data() + size_t(i) * m_ps, m_data + size_t(bestSrc) * m_ps, size_t(m_ps));
            }
        }
        m_keys = keys;
        m_data = m_filtered.constData();
    }

    bool onLine(int x, int y, int w, int h) const
    {
        if (x < 1 || y < 1 || x >= w - 1 || y >= h - 1) return false;
        const quint64 k = m_keys[y * w + x];
        auto at = [&](int dx, int dy) { return m_keys[(y + dy) * w + x + dx] == k; };
        return (at(-1, 0) && at(1, 0)) || (at(0, -1) && at(0, 1))
            || (at(-1, -1) && at(1, 1)) || (at(1, -1) && at(-1, 1));
    }

    /// Region identity of a pixel: all fully transparent pixels are one
    /// region whatever their colour bytes; others compare by exact bytes.
    quint64 key(const quint8 *px) const
    {
        if (m_cs->opacityU8(px) == 0) return 0;
        quint64 k = 0;
        if (m_ps <= 8) {
            std::memcpy(&k, px, size_t(m_ps));
        } else {
            k = 1469598103934665603ull;          // FNV-1a
            for (int i = 0; i < m_ps; ++i) {
                k = (k ^ px[i]) * 1099511628211ull;
            }
        }
        return k ? k : 1;
    }

    const quint8 *tap(int x, int y, quint64 *k = nullptr) const
    {
        // QRect::contains, inline: one unsigned compare per axis (hot: 16 taps a pixel)
        const unsigned dx = unsigned(x - m_rect.x()), dy = unsigned(y - m_rect.y());
        if (dx >= unsigned(m_rect.width()) || dy >= unsigned(m_rect.height())) {
            if (k) *k = 0;
            return m_transparent.constData();
        }
        const int i = (y - m_base.y()) * m_base.width() + (x - m_base.x());
        if (k) *k = m_keys[i];
        return m_data + size_t(i) * m_ps;
    }

    /// Catmull-Rom / B-spline blend: weights and derivatives for taps -1..2.
    void kernel(qreal t, qreal w[4]) const
    {
        const qreal s = m_p.smoothness;
        const qreal t2 = t * t, t3 = t2 * t, u = 1 - t;
        const qreal cr[4] = {(-t3 + 2 * t2 - t) / 2, (3 * t3 - 5 * t2 + 2) / 2,
                             (-3 * t3 + 4 * t2 + t) / 2, (t3 - t2) / 2};
        const qreal bs[4] = {u * u * u / 6, (3 * t3 - 6 * t2 + 4) / 6,
                             (-3 * t3 + 3 * t2 + 3 * t + 1) / 6, t3 / 6};
        for (int i = 0; i < 4; ++i) {
            w[i] = (1 - s) * cr[i] + s * bs[i];
        }
    }

    /// The weights' derivatives in t (only the antialias step needs them).
    void kernelDerivative(qreal t, qreal dw[4]) const
    {
        const qreal s = m_p.smoothness;
        const qreal t2 = t * t, u = 1 - t;
        const qreal dcr[4] = {(-3 * t2 + 4 * t - 1) / 2, (9 * t2 - 10 * t) / 2,
                              (-9 * t2 + 8 * t + 1) / 2, (3 * t2 - 2 * t) / 2};
        const qreal dbs[4] = {-u * u / 2, (9 * t2 - 12 * t) / 6,
                              (-9 * t2 + 6 * t + 3) / 6, t2 / 2};
        for (int i = 0; i < 4; ++i) {
            dw[i] = (1 - s) * dcr[i] + s * dbs[i];
        }
    }

    const KoColorSpace *m_cs;
    const KoMixColorsOp *m_mix;
    int m_ps;
    Params m_p;
    QVector<quint8> m_transparent;
    const quint8 *m_data {nullptr};
    QRect m_rect;                ///< what taps may read (clipTo narrows it)
    QRect m_base;                ///< what m_data / m_keys hold
    QVector<quint64> m_keys;
    QVector<quint8> m_filtered;
};

#endif
