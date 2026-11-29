/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <simpletest.h>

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
