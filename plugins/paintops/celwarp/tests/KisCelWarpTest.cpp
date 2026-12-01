/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <simpletest.h>
#include <functional>
#include <random>
#include <KoColorModelStandardIds.h>
#include <cstdio>
#include <QPainter>

#include <QRandomGenerator>
#include <QSet>

#include <KoColorSpaceRegistry.h>
#include <kis_default_bounds.h>
#include <kis_image.h>
#include <kis_liquify_transform_worker.h>
#include <kis_paint_device.h>
#include <kis_painter.h>

#include "KisCelWarpSession.h"

namespace {
const int N = 96;

KisPaintDeviceSP makeDevice(KisImageSP image)
{
    KisPaintDeviceSP dev = new KisPaintDevice(image->colorSpace());
    dev->setDefaultBounds(new KisDefaultBounds(image));
    return dev;
}

QVector<quint32> pixels(KisPaintDeviceSP dev)
{
    QVector<quint32> v(N * N);
    dev->readBytes(reinterpret_cast<quint8 *>(v.data()), 0, 0, N, N);
    return v;
}

/// Worst case for the sampler: every pixel an unrelated flat colour or hole.
void fillNoise(KisPaintDeviceSP dev)
{
    const quint32 palette[] = {0xff2a1e28, 0xfff0be96, 0xff8c3c5a, 0xffffffff, 0xff5a3c8c, 0x00000000};
    QVector<quint32> v(N * N);
    QRandomGenerator rng(7);
    for (auto &p : v) p = palette[rng.bounded(6)];
    dev->writeBytes(reinterpret_cast<const quint8 *>(v.constData()), 0, 0, N, N);
}

/// Flat cel art: a dark-outlined disc on a flat background.
void fillCel(KisPaintDeviceSP dev)
{
    QVector<quint32> v(N * N);
    for (int y = 0; y < N; ++y) {
        for (int x = 0; x < N; ++x) {
            const qreal r = std::hypot(x - 48.3, y - 46.7);
            v[y * N + x] = r < 20 ? 0xff3c64dc : (r < 22 ? 0xff141414 : 0xfff0e6c8);
        }
    }
    dev->writeBytes(reinterpret_cast<const quint8 *>(v.constData()), 0, 0, N, N);
}

/// a, b, and the colours on the segment between them (channel by channel)
bool isMixOf(quint32 p, quint32 a, quint32 b)
{
    qreal t = -1;
    for (int c = 0; c < 4; ++c) {
        const int pa = (a >> (8 * c)) & 0xff, pb = (b >> (8 * c)) & 0xff, pp = (p >> (8 * c)) & 0xff;
        if (pa == pb) {
            if (qAbs(pp - pa) > 1) return false;
            continue;
        }
        const qreal tc = qreal(pp - pa) / (pb - pa);
        if (tc < -0.01 || tc > 1.01) return false;
        if (t >= 0 && qAbs(t - tc) > 0.02) return false;
        t = tc;
    }
    return true;
}
}

class KisCelWarpTest : public QObject
{
    Q_OBJECT

    KisImageSP m_image;

    QSharedPointer<KisCelWarpSession> session(KisPaintDeviceSP dev)
    {
        return QSharedPointer<KisCelWarpSession>(new KisCelWarpSession(dev));
    }

private Q_SLOTS:
    /// The render's per-row inside test is QPolygonF::containsPoint's rule:
    /// warped grid cells (random, snapped to 1/4 px for exact edge / vertex
    /// hits, some folded), every pixel centre around them.
    void testRowCrossingsMatchQt()
    {
        std::mt19937 rng(7);
        std::uniform_real_distribution<qreal> d(-6, 6);
        int mismatches = 0, inside = 0;
        for (int cell = 0; cell < 4000; ++cell) {
            QPolygonF q;
            const QPointF corners[4] = {{0, 0}, {8, 0}, {8, 8}, {0, 8}};
            for (const QPointF &c : corners) {
                QPointF p = c + QPointF(d(rng), d(rng));
                if (cell % 2) p = QPointF(std::round(p.x() * 4) / 4, std::round(p.y() * 4) / 4);
                if (cell % 7 == 0) p.setY(std::round(p.y()));     // horizontal edges on rows
                q << p;
            }
            const QRect bb = q.boundingRect().toAlignedRect();
            qreal xs[16];
            for (int y = bb.top(); y <= bb.bottom(); ++y) {
                const int n = KisCelWarpSession::rowCrossings(q, y, xs);
                for (int x = bb.left(); x <= bb.right(); ++x) {
                    int left = 0;
                    for (int k = 0; k < n; ++k) left += xs[k] <= x;
                    const bool qt = q.containsPoint(QPointF(x, y), Qt::OddEvenFill);
                    mismatches += qt != bool(left & 1);
                    inside += qt;
                }
            }
        }
        QVERIFY(inside > 10000);
        QCOMPARE(mismatches, 0);
    }

    void initTestCase()
    {
        m_image = new KisImage(0, N, N, KoColorSpaceRegistry::instance()->rgb8(), "celwarp");
    }

    // Unwarped areas must come back bit-identical, even from noise and
    // with the strongest line bias.
    void testIdentityIsExact()
    {
        KisPaintDeviceSP dev = makeDevice(m_image);
        fillNoise(dev);
        for (qreal bias : {0.0, 0.3, 1.0}) {
            auto s = session(dev);
            s->ensureSnapshot(QRect(0, 0, N, N));
            KisPaintDeviceSP out = makeDevice(m_image);
            s->render(QRect(0, 0, N, N), out, {KisCelSampler::Cel, 0.5, bias, true});
            QCOMPARE(pixels(out), pixels(dev));
        }
    }

    // Not a check: CELWARP_STROKE_DUMP=prefix renders a realistic Move
    // stroke (preset settings) over cel art, for eyeballing artifacts.
    void testDumpMoveStroke()
    {
        if (qEnvironmentVariableIsEmpty("CELWARP_STROKE_DUMP")) QSKIP("set CELWARP_STROKE_DUMP");
        const QSize sz(400, 300);
        KisImageSP image = new KisImage(0, sz.width(), sz.height(), KoColorSpaceRegistry::instance()->rgb8(), "stroke");
        KisPaintDeviceSP dev = new KisPaintDevice(image->colorSpace());
        dev->setDefaultBounds(new KisDefaultBounds(image));
        {
            QImage art(sz, QImage::Format_ARGB32);
            art.fill(QColor(240, 230, 200));
            QPainter p(&art);
            p.setRenderHint(QPainter::Antialiasing, qEnvironmentVariableIsSet("CELWARP_AA_ART"));
            p.setPen(QPen(QColor(30, 25, 30), 3));
            p.setBrush(QColor(80, 120, 220));
            p.drawEllipse(QPointF(140, 150), 90, 90);
            p.setBrush(QColor(230, 90, 80));
            p.drawRect(240, 60, 120, 180);
            p.setPen(QPen(QColor(30, 25, 30), 1));
            for (int i = 0; i < 12; ++i) p.drawLine(250, 80 + i * 13, 350, 72 + i * 13);
            p.end();
            dev->convertFromQImage(art, nullptr);
        }
        const QImage before = dev->convertToQImage(nullptr, 0, 0, sz.width(), sz.height());
        KisCelWarpSession s(dev);
        KisPainter painter(dev);
        const int kind = qEnvironmentVariableIntValue("CELWARP_KIND");     // default Cel
        const KisCelSampler::Params params{KisCelSampler::Kind(kind), 0.5, 0.3,
                                           qEnvironmentVariableIsSet("CELWARP_AA"), 0};
        // three strokes: a drag across the circle, a push into the rect, a swirl-like curve
        const QVector<QVector<QPointF>> strokes = {
            {QPointF(60, 150), QPointF(230, 120)},
            {QPointF(300, 260), QPointF(300, 150)},
            {QPointF(120, 230), QPointF(200, 260), QPointF(260, 200)},
        };
        const qreal radius = 40, sigma = radius / 3.0, amount = 0.6, spacing = 4;
        for (const auto &path : strokes) {
            QPointF prev = path.first();
            for (int seg = 0; seg + 1 < path.size(); ++seg) {
                const QPointF a = path[seg], b = path[seg + 1];
                const int steps = int(std::ceil(QLineF(a, b).length() / spacing));
                for (int i = 1; i <= steps; ++i) {
                    const QPointF pos = a + (b - a) * (qreal(i) / steps);
                    s.applyAndRender([&](KisLiquifyTransformWorker *w) {
                        w->translatePoints(prev, (pos - prev) * amount, sigma, false, 1.0);
                    }, &painter, params);
                    prev = pos;
                }
            }
        }
        const QImage after = dev->convertToQImage(nullptr, 0, 0, sz.width(), sz.height());
        QImage both(sz.width() * 2 + 10, sz.height(), QImage::Format_ARGB32);
        both.fill(Qt::white);
        QPainter bp(&both);
        bp.drawImage(0, 0, before);
        bp.drawImage(sz.width() + 10, 0, after);
        bp.end();
        both.scaled(both.size() * 2).save(qEnvironmentVariable("CELWARP_STROKE_DUMP") + ".png");
        // transparent holes are an obvious artifact: the art is opaque
        int holes = 0;
        for (int y = 0; y < sz.height(); ++y)
            for (int x = 0; x < sz.width(); ++x) holes += qAlpha(after.pixel(x, y)) < 255;
        std::printf("    non-opaque pixels after the strokes: %d\n", holes);
    }

    // Not a check: CELWARP_IDEAL_DUMP=prefix scores sampler settings against
    // the ideal (the same vector art and warp rendered at 8x, box-downsampled).
    void testCompareWithIdeal()
    {
        if (qEnvironmentVariableIsEmpty("CELWARP_IDEAL_DUMP")) QSKIP("set CELWARP_IDEAL_DUMP");
        const QSize sz(400, 300);
        auto drawArt = [](QPainter &p) {
            p.setPen(QPen(QColor(30, 25, 30), 3));
            p.setBrush(QColor(80, 120, 220));
            p.drawEllipse(QPointF(140, 150), 90, 90);
            p.setBrush(QColor(230, 90, 80));
            p.drawRect(240, 60, 120, 180);
            p.setPen(QPen(QColor(30, 25, 30), 1));
            for (int i = 0; i < 12; ++i) p.drawLine(250, 80 + i * 13, 350, 72 + i * 13);
        };
        // warp a device whose art is drawn at `scale`, strokes scaled to match
        auto run = [&](int scale, bool aaArt, const KisCelSampler::Params &params) {
            const QSize s2 = sz * scale;
            KisImageSP image = new KisImage(0, s2.width(), s2.height(), KoColorSpaceRegistry::instance()->rgb8(), "ideal");
            KisPaintDeviceSP dev = new KisPaintDevice(image->colorSpace());
            dev->setDefaultBounds(new KisDefaultBounds(image));
            QImage art(s2, QImage::Format_ARGB32);
            art.fill(QColor(240, 230, 200));
            QPainter p(&art);
            p.setRenderHint(QPainter::Antialiasing, aaArt);
            p.scale(scale, scale);
            drawArt(p);
            p.end();
            dev->convertFromQImage(art, nullptr);
            KisCelWarpSession s(dev);
            KisPainter painter(dev);
            const QVector<QVector<QPointF>> strokes = {
                {QPointF(60, 150), QPointF(230, 120)},
                {QPointF(300, 260), QPointF(300, 150)},
                {QPointF(120, 230), QPointF(200, 260), QPointF(260, 200)},
            };
            const qreal sigma = 40.0 / 3.0 * scale, amount = 0.6, spacing = 4.0 * scale;
            // Krita pixel x has its centre at painter x + 0.5; at `scale` that
            // centre is pixel scale*x + (scale-1)/2, so map stroke points the
            // same way or the ideal's warp is offset by ~0.44 px
            const qreal off = (scale - 1) / 2.0;
            const QPointF o(off, off);
            for (const auto &path : strokes) {
                QPointF prev = path.first() * scale + o;
                for (int seg = 0; seg + 1 < path.size(); ++seg) {
                    const QPointF a = path[seg] * scale + o, b = path[seg + 1] * scale + o;
                    const int steps = int(std::ceil(QLineF(a, b).length() / spacing));
                    for (int i = 1; i <= steps; ++i) {
                        const QPointF pos = a + (b - a) * (qreal(i) / steps);
                        s.applyAndRender([&](KisLiquifyTransformWorker *w) {
                            w->translatePoints(prev, (pos - prev) * amount, sigma, false, 1.0);
                        }, &painter, params);
                        prev = pos;
                    }
                }
            }
            QImage out = dev->convertToQImage(nullptr, 0, 0, s2.width(), s2.height());
            if (scale == 1) return out;
            QImage down(sz, QImage::Format_ARGB32);            // box filter
            for (int y = 0; y < sz.height(); ++y) {
                for (int x = 0; x < sz.width(); ++x) {
                    int acc[4] = {0, 0, 0, 0};
                    for (int j = 0; j < scale; ++j) for (int i = 0; i < scale; ++i) {
                        const QRgb c = out.pixel(x * scale + i, y * scale + j);
                        acc[0] += qRed(c); acc[1] += qGreen(c); acc[2] += qBlue(c); acc[3] += qAlpha(c);
                    }
                    const int n = scale * scale;
                    down.setPixel(x, y, qRgba(acc[0] / n, acc[1] / n, acc[2] / n, acc[3] / n));
                }
            }
            return down;
        };
        auto score = [&](const QImage &a, const QImage &b) {
            double sum = 0; int bad = 0;
            for (int y = 0; y < sz.height(); ++y) for (int x = 0; x < sz.width(); ++x) {
                const QRgb p = a.pixel(x, y), q = b.pixel(x, y);
                const int d = qMax(qMax(qAbs(qRed(p) - qRed(q)), qAbs(qGreen(p) - qGreen(q))),
                                   qMax(qAbs(qBlue(p) - qBlue(q)), qAbs(qAlpha(p) - qAlpha(q))));
                sum += d; bad += d > 40;
            }
            return std::make_pair(sum / (sz.width() * sz.height()), bad);
        };
        const bool aaArt = qEnvironmentVariableIsSet("CELWARP_AA_ART");
        const QImage ideal = run(8, true, {KisCelSampler::Bilinear, 0.5, 0.3, true, 0});
        struct V { const char *name; KisCelSampler::Params p; };
        const V variants[] = {
            {"bilinear", {KisCelSampler::Bilinear, 0.5, 0.3, true, 0}},
            {"cel default", {KisCelSampler::Cel, 0.5, 0.3, true, 0}},
            {"cel no-AA", {KisCelSampler::Cel, 0.5, 0.3, false, 0}},
            {"cel smooth0", {KisCelSampler::Cel, 0.0, 0.3, true, 0}},
            {"cel bias0", {KisCelSampler::Cel, 0.5, 0.0, true, 0}},
            {"cel cleanup1", {KisCelSampler::Cel, 0.5, 0.3, true, 1}},
        };
        QImage sheet(sz.width() * 4, sz.height() * 2, QImage::Format_ARGB32);
        sheet.fill(Qt::white);
        QPainter sp(&sheet);
        sp.drawImage(0, 0, ideal);
        sp.drawText(5, 15, "ideal (8x)");
        int k = 1;
        for (const V &v : variants) {
            const QImage r = run(1, aaArt, v.p);
            const auto sc = score(r, ideal);
            std::printf("    %-14s mean |d| = %.2f   pixels off by >40: %d\n", v.name, sc.first, sc.second);
            sp.drawImage((k % 4) * sz.width(), (k / 4) * sz.height(), r);
            sp.drawText((k % 4) * sz.width() + 5, (k / 4) * sz.height() + 15, v.name);
            ++k;
        }
        sp.end();
        sheet.save(qEnvironmentVariable("CELWARP_IDEAL_DUMP") + ".png");
        std::fflush(stdout);
    }

    // The same drag on layers that differ in one property each must warp the
    // same way as on a plain RGBA8 layer.
    void testLayerVariants()
    {
        auto plainResult = [&](std::function<void(KisPaintDeviceSP &, KisPainter &)> setup, QString *why) {
            KisPaintDeviceSP dev = makeDevice(m_image);
            fillCel(dev);
            KisPaintDeviceSP target = dev;
            QScopedPointer<KisPainter> painter(new KisPainter(dev));
            setup(target, *painter);
            KisCelWarpSession *s = new KisCelWarpSession(target);
            QScopedPointer<KisCelWarpSession> guard(s);
            const KisCelSampler::Params params{KisCelSampler::Cel, 0.5, 0.3, false, 0};
            QPointF prev(30, 47);
            for (int i = 1; i <= 20; ++i) {
                const QPointF pos(30 + i * 1.5, 47);
                s->applyAndRender([&](KisLiquifyTransformWorker *w) {
                    w->translatePoints(prev, (pos - prev) * 0.8, 8, false, 1.0);
                }, painter.data(), params);
                prev = pos;
            }
            KisPaintDeviceSP rgb = new KisPaintDevice(*target);
            rgb->convertTo(KoColorSpaceRegistry::instance()->rgb8());
            Q_UNUSED(why);
            return pixels(rgb);
        };
        const QVector<quint32> reference = plainResult([](KisPaintDeviceSP &, KisPainter &) {}, nullptr);
        QVector<quint32> original(N * N);
        { KisPaintDeviceSP d = makeDevice(m_image); fillCel(d); original = pixels(d); }
        QVERIFY(reference != original);

        struct Variant { const char *name; std::function<void(KisPaintDeviceSP &, KisPainter &)> setup; };
        const KoColorSpace *rgb16 = KoColorSpaceRegistry::instance()->rgb16();
        const KoColorSpace *f32 = KoColorSpaceRegistry::instance()->colorSpace(
            RGBAColorModelID.id(), Float32BitsColorDepthID.id(), QString());
        const Variant variants[] = {
            {"16-bit", [&](KisPaintDeviceSP &d, KisPainter &p) { d->convertTo(rgb16); p.begin(d); }},
            {"float32", [&](KisPaintDeviceSP &d, KisPainter &p) { d->convertTo(f32); p.begin(d); }},
            {"moved layer (offset)", [&](KisPaintDeviceSP &d, KisPainter &p) {
                 // same pixels in image space, stored with an offset
                 KisPaintDeviceSP o = makeDevice(m_image);
                 o->setX(17); o->setY(-9);
                 KisPainter::copyAreaOptimized(QPoint(0, 0), d, o, QRect(0, 0, N, N));
                 d = o; p.begin(d); }},
            {"alpha locked", [&](KisPaintDeviceSP &d, KisPainter &p) {
                 p.setChannelFlags(d->colorSpace()->channelFlags(true, false)); }},
        };
        QStringList broken;
        for (const Variant &v : variants) {
            const QVector<quint32> r = plainResult(v.setup, nullptr);
            int diff = 0, unchanged = 0;
            for (int i = 0; i < N * N; ++i) {
                diff += std::abs(int(r[i] & 0xff) - int(reference[i] & 0xff)) > 2 ||
                        std::abs(int((r[i] >> 8) & 0xff) - int((reference[i] >> 8) & 0xff)) > 2 ||
                        std::abs(int((r[i] >> 16) & 0xff) - int((reference[i] >> 16) & 0xff)) > 2 ||
                        std::abs(int(r[i] >> 24) - int(reference[i] >> 24)) > 2;
                unchanged += r[i] == original[i];
            }
            std::printf("    %-22s differs from plain on %d px (%d px unchanged from the original)\n",
                        v.name, diff, unchanged);
            if (diff > 20) broken << v.name;
        }
        std::fflush(stdout);
        QVERIFY2(broken.isEmpty(), qPrintable(broken.join(", ")));
    }

    // Big images get a coarser grid; it must stay a power of two (a 6-px
    // grid made KisLiquifyTransformWorker assert and abort Krita).
    void testLargeImageGrid()
    {
        for (QSize sz : {QSize(3000, 3000), QSize(5000, 3500), QSize(9000, 7000)}) {
            KisImageSP image = new KisImage(0, sz.width(), sz.height(), KoColorSpaceRegistry::instance()->rgb8(), "big");
            KisPaintDeviceSP dev = makeDevice(image);
            auto s = session(dev);
            QVERIFY(s->worker());
            const int p = s->m_precision;
            QVERIFY2((p & (p - 1)) == 0, qPrintable(QString::number(p)));
            QCOMPARE(s->worker()->originalPoints().size(), s->worker()->gridSize().width() * s->worker()->gridSize().height());
        }
    }

    // A warped two-colour edge only ever shows the two colours or a blend
    // of exactly those two: no halos, no ringing, no invented colours.
    void testNoNewColours()
    {
        KisPaintDeviceSP dev = makeDevice(m_image);
        fillCel(dev);
        auto s = session(dev);
        s->ensureSnapshot(QRect(0, 0, N, N));
        s->worker()->translatePoints(QPointF(48, 47), QPointF(9, -5), 9, false, 1.0);
        s->worker()->rotatePoints(QPointF(40, 52), 0.6, 8, false, 1.0);
        KisPaintDeviceSP out = makeDevice(m_image);
        s->render(QRect(0, 0, N, N), out, {KisCelSampler::Cel, 0.5, 0.3, true});

        const quint32 fill = 0xff3c64dc, line = 0xff141414, bg = 0xfff0e6c8;
        const QVector<quint32> o = pixels(out);
        int blended = 0;
        for (quint32 p : o) {
            if (p == fill || p == line || p == bg) continue;
            ++blended;
            QVERIFY2(isMixOf(p, fill, line) || isMixOf(p, line, bg) || isMixOf(p, fill, bg),
                     qPrintable(QString::number(p, 16)));
        }
        if (!qEnvironmentVariableIsEmpty("CELWARP_DUMP")) {      // eyeball it
            for (auto kind : {KisCelSampler::Cel, KisCelSampler::Bilinear}) {
                s->render(QRect(0, 0, N, N), out, {kind, 0.5, 0.3, true});
                out->convertToQImage(nullptr, 0, 0, N, N).scaled(N * 6, N * 6)
                    .save(qEnvironmentVariable("CELWARP_DUMP") + (kind ? "-bilinear.png" : "-cel.png"));
            }
        }
        QVERIFY(o != pixels(dev));        // it did warp
        QVERIFY(blended > 0);             // and antialiased
        QVERIFY(blended < N * N / 10);    // only along edges
    }

    // Not a check: CELWARP_DUMP=prefix CELWARP_ART=face.png renders a
    // magnified, dragged warp with each sampler for eyeballing.
    void testDumpVisual()
    {
        if (qEnvironmentVariableIsEmpty("CELWARP_DUMP") || qEnvironmentVariableIsEmpty("CELWARP_ART")) {
            QSKIP("set CELWARP_DUMP and CELWARP_ART");
        }
        const QImage art = QImage(qEnvironmentVariable("CELWARP_ART")).convertToFormat(QImage::Format_ARGB32);
        KisPaintDeviceSP dev = makeDevice(m_image);
        dev->convertFromQImage(art, nullptr, (N - art.width()) / 2, (N - art.height()) / 2);
        const struct { const char *name; KisCelSampler::Params p; } variants[] = {
            {"nearest-like", {KisCelSampler::Cel, 0.0, 0.0, false}},
            {"bilinear", {KisCelSampler::Bilinear, 0.5, 0.3, true}},
            {"cel", {KisCelSampler::Cel, 0.5, 0.3, true}},
            {"cel-cleanup1", {KisCelSampler::Cel, 0.5, 0.3, true, 1}},
            {"cel-cleanup2", {KisCelSampler::Cel, 0.5, 0.3, true, 2}},
        };
        for (const auto &v : variants) {
            auto s = session(dev);
            s->ensureSnapshot(QRect(0, 0, N, N));
            for (int i = 0; i < 14; ++i) s->worker()->scalePoints(QPointF(40, 40), 0.3, 22, false, 1.0);
            s->worker()->translatePoints(QPointF(36, 40), QPointF(6, -3), 6, false, 1.0);
            KisPaintDeviceSP out = makeDevice(m_image);
            s->render(QRect(0, 0, N, N), out, v.p);
            out->convertToQImage(nullptr, 0, 0, N, N).scaled(N * 5, N * 5)
                .save(qEnvironmentVariable("CELWARP_DUMP") + "-" + v.name + ".png");
        }
    }

    // Edge cleanup (mode filter) removes a 1-px speck in the warped area
    // and still never invents colours.
    void testCleanupRemovesSpecks()
    {
        KisPaintDeviceSP dev = makeDevice(m_image);
        fillCel(dev);
        const quint32 speck = 0xffff0000;
        dev->writeBytes(reinterpret_cast<const quint8 *>(&speck), 60, 30, 1, 1);
        auto redPixels = [&](int cleanup) {
            auto s = session(dev);
            s->ensureSnapshot(QRect(0, 0, N, N));
            s->worker()->translatePoints(QPointF(58, 32), QPointF(3, 2), 6, false, 1.0);
            KisPaintDeviceSP out = makeDevice(m_image);
            s->render(QRect(0, 0, N, N), out, {KisCelSampler::Cel, 0.5, 0.3, true, cleanup});
            int red = 0;
            for (quint32 p : pixels(out)) {
                const quint32 fill = 0xff3c64dc, line = 0xff141414, bg = 0xfff0e6c8;
                if (p == fill || p == line || p == bg) continue;
                const bool known = isMixOf(p, fill, line) || isMixOf(p, line, bg) || isMixOf(p, fill, bg);
                if (!known) ++red;
            }
            return red;
        };
        QVERIFY(redPixels(0) > 0);
        QCOMPARE(redPixels(1), 0);
    }

    // Antialiasing off: every output pixel is a colour of the input, also
    // where strokes squeeze the art (no averaging of sub-samples).
    void testPaletteExactWithoutAntialias_data()
    {
        QTest::addColumn<int>("kind");
        QTest::newRow("cel") << int(KisCelSampler::Cel);
        QTest::newRow("regions") << int(KisCelSampler::Regions);
        QTest::newRow("traced") << int(KisCelSampler::Traced);
        QTest::newRow("traced coverage") << int(KisCelSampler::TracedCoverage);
        QTest::newRow("centreline") << int(KisCelSampler::Centreline);
    }
    void testPaletteExactWithoutAntialias()
    {
        KisPaintDeviceSP dev = makeDevice(m_image);
        fillCel(dev);
        QSet<quint32> palette;
        for (quint32 p : pixels(dev)) palette.insert(p);
        auto s = session(dev);
        KisPainter painter(dev);
        QFETCH(int, kind);
        const KisCelSampler::Params params{KisCelSampler::Kind(kind), 0.5, 0.3, false, 0};
        QPointF prev(20, 48);
        for (int i = 1; i <= 30; ++i) {            // a hard drag: strong squeeze ahead of it
            const QPointF pos(20 + i * 2.0, 48 + 6 * std::sin(i * 0.4));
            s->applyAndRender([&](KisLiquifyTransformWorker *w) {
                w->translatePoints(prev, (pos - prev) * 0.9, 10, false, 1.0);
            }, &painter, params);
            prev = pos;
        }
        const QVector<quint32> out = pixels(dev);
        QVERIFY(out != QVector<quint32>());
        int invented = 0;
        for (quint32 p : out) invented += !palette.contains(p);
        QCOMPARE(invented, 0);
    }

    // Centreline: lines come back as whole pixel-perfect lines after a
    // squeeze (no dashes), fills keep their colour.
    void testCentrelineKeepsLinesWhole()
    {
        KisPaintDeviceSP dev = makeDevice(m_image);
        QImage art(N, N, QImage::Format_ARGB32);
        art.fill(QColor(240, 230, 200));
        {
            QPainter p(&art);
            p.setRenderHint(QPainter::Antialiasing, false);
            p.setPen(QPen(QColor(30, 25, 30), 1));
            for (int i = 0; i < 6; ++i) p.drawLine(10, 20 + i * 10, 85, 14 + i * 11);   // 6 thin lines
        }
        dev->convertFromQImage(art, nullptr);
        auto s = session(dev);
        KisPainter painter(dev);
        const KisCelSampler::Params params{KisCelSampler::Centreline, 0.5, 0.3, false, 0};
        QPointF prev(30, 50);
        for (int i = 1; i <= 20; ++i) {                    // drag down across the lines: squeezes them
            const QPointF pos(30 + i * 0.5, 50 + i * 1.5);
            s->applyAndRender([&](KisLiquifyTransformWorker *w) {
                w->translatePoints(prev, (pos - prev) * 0.8, 10, false, 1.0);
            }, &painter, params);
            prev = pos;
        }
        const QImage out = dev->convertToQImage(nullptr, 0, 0, N, N);
        QVERIFY(out != art.convertToFormat(out.format()));
        // dark pixels, 8-connected components: 6 lines in, 6 lines out
        QVector<int> seen(N * N, 0);
        int components = 0;
        for (int i = 0; i < N * N; ++i) {
            if (seen[i] || qGray(out.pixel(i % N, i / N)) > 100) continue;
            ++components;
            QVector<int> st = {i};
            seen[i] = 1;
            while (!st.isEmpty()) {
                const int j = st.takeLast();
                for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) {
                    const int x = j % N + dx, y = j / N + dy;
                    if (x < 0 || y < 0 || x >= N || y >= N) continue;
                    const int k = y * N + x;
                    if (!seen[k] && qGray(out.pixel(x, y)) <= 100) { seen[k] = 1; st.append(k); }
                }
            }
        }
        if (!qEnvironmentVariableIsEmpty("CELWARP_DUMP")) out.scaled(N * 6, N * 6).save(qEnvironmentVariable("CELWARP_DUMP") + "-centreline.png");
        QCOMPARE(components, 6);
    }

    // Many dabs written incrementally through the painter must equal one
    // resample of the original through the final grid (sample once).
    void testPiledDabsEqualOneResample()
    {
        KisPaintDeviceSP dev = makeDevice(m_image);
        fillCel(dev);
        const QVector<quint32> original = pixels(dev);
        auto s = session(dev);
        const KisCelSampler::Params params{KisCelSampler::Cel, 0.5, 0.3, true, 1};

        KisPainter painter(dev);
        QPointF prev(30, 40);
        for (int i = 1; i <= 40; ++i) {
            const QPointF pos(30 + i * 0.9, 40 + 8 * std::sin(i * 0.3));
            s->applyAndRender([&](KisLiquifyTransformWorker *w) {
                w->translatePoints(prev, (pos - prev) * 0.6, 6, false, 1.0);
            }, &painter, params);
            prev = pos;
        }
        QVERIFY(pixels(dev) != original);

        KisPaintDeviceSP fresh = makeDevice(m_image);
        fresh->writeBytes(reinterpret_cast<const quint8 *>(original.constData()), 0, 0, N, N);
        KisCelWarpSession *raw = s.data();
        raw->m_snapshot = fresh;           // the untouched original
        raw->m_touched = QRegion(0, 0, N, N);
        KisPaintDeviceSP once = makeDevice(m_image);
        raw->render(QRect(0, 0, N, N), once, params);
        QCOMPARE(pixels(dev), pixels(once));
    }

    // Undo of a stroke is recognised and restores that stroke's grid;
    // a foreign edit in the warped area commits (fresh grid).
    void testUndoAndForeignEdit()
    {
        KisPaintDeviceSP dev = makeDevice(m_image);
        fillCel(dev);
        const KisCelSampler::Params params{KisCelSampler::Cel, 0.5, 0.3, true};
        auto stroke = [&](QPointF from, QPointF to) {
            auto s = KisCelWarpSession::acquire(dev);
            KisPainter painter(dev);
            s->applyAndRender([&](KisLiquifyTransformWorker *w) {
                w->translatePoints(from, to - from, 6, false, 1.0);
            }, &painter, params);
            s->strokeFinished();
            return s;
        };
        auto s1 = stroke(QPointF(40, 40), QPointF(46, 40));
        const QVector<quint32> after1 = pixels(dev);
        const QVector<QPointF> grid1 = s1->worker()->transformedPoints();
        stroke(QPointF(50, 60), QPointF(50, 52));
        QVERIFY(s1->worker()->transformedPoints() != grid1);

        // "undo" the second stroke: pixels back to after stroke 1
        dev->writeBytes(reinterpret_cast<const quint8 *>(after1.constData()), 0, 0, N, N);
        auto s = KisCelWarpSession::acquire(dev);
        QVERIFY(s == s1);
        QCOMPARE(s->worker()->transformedPoints(), grid1);

        // paint something foreign inside the warped area
        dev->fill(QRect(38, 38, 6, 6), KoColor(Qt::red, dev->colorSpace()));
        s = KisCelWarpSession::acquire(dev);
        QVERIFY(s->worker()->isIdentity());
        KisCelWarpSession::commitAll();
    }
};

SIMPLE_TEST_MAIN(KisCelWarpTest)

#include "KisCelWarpTest.moc"
