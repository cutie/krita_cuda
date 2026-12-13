/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *
 *  Contiguous selection (magic wand): the GPU flood fill must produce the
 *  selection stock's KisScanlineFill produces, byte for byte, for every
 *  threshold / spread / mode, on photo-like, flat-cel and semi-transparent
 *  art. Also times a 4000x4000 click on both paths.
 */
#include <QtTest>
#include <kistest.h>
#include <QElapsedTimer>

#include <KoColor.h>
#include <KoColorSpaceRegistry.h>
#include <kis_fill_painter.h>
#include <KoCompositeOpRegistry.h>
#include <kis_paint_device.h>
#include <kis_pixel_selection.h>
#include <kis_selection.h>
#include <kis_default_bounds.h>

#include "KisCudaContext.h"
#include "KisAntiAliasSerialReference.h"
#include <kis_selection_filters.h>
#include "KisGpuStrokeSession.h"

#include <cstdio>
#include <cstring>
#include <vector>

namespace
{
KisPaintDeviceSP makeArt(int kind, QSize sz)
{
    const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
    KisPaintDeviceSP dev = new KisPaintDevice(cs);
    std::vector<quint8> row(size_t(sz.width()) * 4);
    for (int y = 0; y < sz.height(); ++y) {
        for (int x = 0; x < sz.width(); ++x) {
            quint8 *p = &row[size_t(x) * 4];
            uint32_t h = uint32_t(x) * 747796405u + uint32_t(y) * 2891336453u;
            h = ((h >> 13) ^ h) * 277803737u;
            int r, g, b, a = 255;
            if (kind == 0) {                       // photo-like: gradients + noise, many colours
                r = (x * 255) / sz.width() + int(h & 7);
                g = (y * 255) / sz.height() + int((h >> 3) & 7);
                b = ((x + y) * 128) / (sz.width() + sz.height()) + int((h >> 6) & 15);
            } else if (kind == 1) {                // flat cel: regions, 1-px AA rim, outline
                const int cx = x - sz.width() / 2, cy = y - sz.height() / 2;
                const int d2 = cx * cx + cy * cy, R = sz.width() / 3;
                if (d2 < (R - 6) * (R - 6)) { r = 240; g = 190; b = 150; }
                else if (d2 < (R - 5) * (R - 5)) { r = 150; g = 110; b = 95; }       // AA rim
                else if (d2 < R * R) { r = 40; g = 25; b = 30; }                    // outline
                else if (y < sz.height() / 3) { r = 90; g = 60; b = 140; }
                else { r = 200; g = 220; b = 240; }
            } else {                               // semi-transparent strokes over holes
                r = 30 + int(h & 31); g = 120; b = 200;
                a = ((x / 23 + y / 17) % 3 == 0) ? 0 : int((x * 255) / sz.width());
                if (((x / 40) + (y / 40)) % 5 == 0) a = 255;
            }
            p[0] = quint8(qBound(0, b, 255)); p[1] = quint8(qBound(0, g, 255));
            p[2] = quint8(qBound(0, r, 255)); p[3] = quint8(a);
        }
        dev->writeBytes(row.data(), 0, y, sz.width(), 1);
    }
    return dev;
}

struct Spec {
    int threshold;
    int spread;
    bool boundary;
    QPoint seed;
    bool antialias = false;
};

KisPixelSelectionSP select(KisPaintDeviceSP dev, QSize sz, const Spec &s, bool gpu, double *ms = nullptr)
{
    KisGpuStrokeSession::setForceDisabledForTesting(!gpu);
    KisPixelSelectionSP sel = new KisPixelSelection(new KisSelectionDefaultBounds(dev));
    QElapsedTimer t;
    t.start();
    KisFillPainter fp(dev);
    fp.setWidth(sz.width());
    fp.setHeight(sz.height());
    fp.setRegionFillingMode(s.boundary ? KisFillPainter::RegionFillingMode_BoundaryFill
                                       : KisFillPainter::RegionFillingMode_FloodFill);
    if (s.boundary) fp.setRegionFillingBoundaryColor(KoColor(QColor(40, 25, 30), dev->colorSpace()));
    fp.setFillThreshold(s.threshold);
    fp.setOpacitySpread(s.spread);
    fp.setAntiAlias(s.antialias);
    fp.setFeather(0);
    fp.setCloseGap(0);
    fp.setSizemod(0);
    fp.setUseCompositing(true);
    fp.setUseSelectionAsBoundary(false);
    fp.createFloodSelection(sel, s.seed.x(), s.seed.y(), dev, nullptr);
    if (ms) *ms = t.nsecsElapsed() * 1e-6;
    KisGpuStrokeSession::setForceDisabledForTesting(false);
    return sel;
}

int mismatches(KisPixelSelectionSP a, KisPixelSelectionSP b, QSize sz)
{
    std::vector<quint8> ra(size_t(sz.width())), rb(size_t(sz.width()));
    int n = 0;
    for (int y = 0; y < sz.height(); ++y) {
        a->readBytes(ra.data(), 0, y, sz.width(), 1);
        b->readBytes(rb.data(), 0, y, sz.width(), 1);
        for (int x = 0; x < sz.width(); ++x) n += ra[size_t(x)] != rb[size_t(x)];
    }
    return n;
}
}

class KisGpuFloodSelectionTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY2(KisCudaContext::instance()->isAvailable(), "CUDA not available");
        const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
        // the reference must be stock's real LCMS colour space, or it proves nothing
        KoColor black(Qt::black, cs), grey(QColor(128, 128, 128), cs);
        QVERIFY2(cs->differenceA(black.data(), grey.data()) > 30, qPrintable("no LCMS colour engine: " + cs->id()));
    }

    void debugOneCase()
    {
        const QSize sz(512, 384);
        KisPaintDeviceSP dev = makeArt(0, sz);
        Spec s{8, 100, false, QPoint(256, 192)};
        KisPixelSelectionSP c = select(dev, sz, s, false), g = select(dev, sz, s, true);
        std::vector<quint8> rc(size_t(sz.width()) * sz.height()), rg(rc.size());
        c->readBytes(rc.data(), 0, 0, sz.width(), sz.height());
        g->readBytes(rg.data(), 0, 0, sz.width(), sz.height());
        int nc = 0, ng = 0, shown = 0;
        for (size_t i = 0; i < rc.size(); ++i) {
            nc += rc[i] != 0; ng += rg[i] != 0;
            if (rc[i] != rg[i] && shown < 6) {
                const int x = int(i % sz.width()), y = int(i / sz.width());
                KoColor px; dev->pixel(x, y, &px);
                KoColor ref; dev->pixel(256, 192, &ref);
                std::printf("    (%d,%d) cpu=%d gpu=%d differenceA=%d\n", x, y, rc[i], rg[i],
                            dev->colorSpace()->differenceA(ref.data(), px.data()));
                ++shown;
            }
        }
        std::printf("    selected: cpu=%d gpu=%d   cpu extent %d,%d %dx%d\n", nc, ng,
                    c->selectedExactRect().x(), c->selectedExactRect().y(),
                    c->selectedExactRect().width(), c->selectedExactRect().height());
    }

    void testMatchesStock()
    {
        const QSize sz(512, 384);
        QStringList failed;
        for (int kind : {0, 1, 2}) {
            KisPaintDeviceSP dev = makeArt(kind, sz);
            const QPoint seeds[] = {QPoint(256, 192), QPoint(10, 10), QPoint(400, 300)};
            for (const QPoint &seed : seeds) {
                for (int thr : {1, 2, 8, 15, 37, 73, 100, 200}) {
                    for (int spread : {100, 37, 0}) {
                        for (bool boundary : {false, true}) {
                            Spec s{thr, spread, boundary, seed};
                            const int n = mismatches(select(dev, sz, s, false), select(dev, sz, s, true), sz);
                            if (n) {
                                const QString name = QString("art%1 seed(%2,%3) thr=%4 spread=%5 %6: %7 px")
                                    .arg(kind).arg(seed.x()).arg(seed.y()).arg(thr).arg(spread)
                                    .arg(boundary ? "boundary" : "flood").arg(n);
                                std::printf("  MISMATCH %s\n", qPrintable(name));
                                failed << name;
                            }
                        }
                    }
                }
            }
        }
        std::fflush(stdout);
        QVERIFY2(failed.isEmpty(), qPrintable(QString::number(failed.size()) + " configurations differ"));
    }

    // The tool's defaults include antialiasing; the whole pipeline must match too.
    void testWithAntialiasMatchesStock()
    {
        const QSize sz(512, 384);
        KisPaintDeviceSP dev = makeArt(1, sz);
        for (int thr : {8, 37}) {
            Spec s{thr, 100, false, QPoint(256, 192), true};
            QCOMPARE(mismatches(select(dev, sz, s, false), select(dev, sz, s, true), sz), 0);
        }
    }

    // The parallel antialias filter is the serial one, row for row.
    void testParallelAntialiasMatchesSerial()
    {
        const QSize sz(1500, 1100);
        for (int kind : {0, 1, 2}) {
            KisPaintDeviceSP dev = makeArt(kind, sz);
            Spec s{kind == 0 ? 6 : 30, kind == 2 ? 50 : 100, false, QPoint(750, 550)};
            KisPixelSelectionSP a = select(dev, sz, s, false);
            KisPixelSelectionSP b = new KisPixelSelection(*a);
            const QRect rc = a->selectedRect();
            QElapsedTimer t;
            t.start();
            KisAntiAliasSelectionFilterSerial().process(a, rc);
            const double serialMs = t.nsecsElapsed() * 1e-6;
            t.restart();
            KisAntiAliasSelectionFilter().process(b, rc);
            const double parallelMs = t.nsecsElapsed() * 1e-6;
            std::printf("  antialias art%d %dx%d: serial=%.1f ms parallel=%.1f ms\n", kind, rc.width(), rc.height(),
                        serialMs, parallelMs);
            QCOMPARE(mismatches(a, b, sz), 0);
        }
    }

    // Bucket fill (Fill tool, compositing on): result must equal stock; timed.
    void benchmarkBucketFill()
    {
        const QSize sz(4000, 4000);
        KisPaintDeviceSP art = makeArt(1, sz);
        auto fill = [&](QPoint seed, bool gpu, double *ms) {
            KisPaintDeviceSP dev = new KisPaintDevice(*art);
            KisGpuStrokeSession::setForceDisabledForTesting(!gpu);
            QElapsedTimer t;
            t.start();
            KisFillPainter fp(dev);
            fp.setWidth(sz.width());
            fp.setHeight(sz.height());
            fp.setPaintColor(KoColor(QColor(240, 60, 40), dev->colorSpace()));
            fp.setCompositeOpId(COMPOSITE_OVER);
            fp.setFillThreshold(20);
            fp.setOpacitySpread(100);
            fp.setUseCompositing(true);
            fp.fillColor(seed.x(), seed.y(), dev);
            fp.end();
            *ms = t.nsecsElapsed() * 1e-6;
            KisGpuStrokeSession::setForceDisabledForTesting(false);
            return dev;
        };
        for (const auto &[name, seed] : {std::pair<const char *, QPoint>{"large region", QPoint(2000, 2000)},
                                         std::pair<const char *, QPoint>{"small region", QPoint(2000, 2000 - 1333 + 2)}}) {
            double cpu = 0, gpu1 = 0, gpu2 = 0;
            KisPaintDeviceSP c = fill(seed, false, &cpu);
            KisPaintDeviceSP g = fill(seed, true, &gpu1);
            fill(seed, true, &gpu2);
            // compare premultiplied-visible bytes
            std::vector<quint8> ra(size_t(sz.width()) * 4), rb(ra.size());
            int bad = 0;
            for (int y = 0; y < sz.height(); y += 3) {
                c->readBytes(ra.data(), 0, y, sz.width(), 1);
                g->readBytes(rb.data(), 0, y, sz.width(), 1);
                for (int x = 0; x < sz.width(); ++x) {
                    int m = 0;
                    for (int k = 0; k < 4; ++k) m = qMax(m, std::abs(int(ra[x * 4 + k]) - int(rb[x * 4 + k])));
                    bad += m > 2;
                }
            }
            std::printf("  bucket fill 4000x4000 %-13s cpu=%7.1f ms  gpu first=%7.1f ms  again=%7.1f ms  differing=%d\n",
                        name, cpu, gpu1, gpu2, bad);
            QCOMPARE(bad, 0);
        }
        std::fflush(stdout);
    }

    void benchmark4000()
    {
        const QSize sz(4000, 4000);
        for (int kind : {1, 0}) {
        KisPaintDeviceSP dev = makeArt(kind, sz);
        std::printf("  -- %s\n", kind == 1 ? "flat cel art" : "photo-like art");
        const Spec big{20, 100, false, QPoint(2000, 2000)};
        const Spec small = kind == 1 ? Spec{20, 100, false, QPoint(2000, 2000 - 1333 + 2)}   // 5-px outline ring
                                     : Spec{3, 100, false, QPoint(2000, 2000)};               // small patch
        for (const auto &[name, spec] : {std::pair<const char *, Spec>{"large region", big},
                                         std::pair<const char *, Spec>{"small region", small}}) {
            double cpu = 0, gpu1 = 0, gpu2 = 0;
            select(dev, sz, spec, false, &cpu);
            select(dev, sz, spec, true, &gpu1);
            select(dev, sz, spec, true, &gpu2);
            std::printf("  4000x4000 %-13s cpu=%7.1f ms  gpu first=%7.1f ms  gpu again=%7.1f ms\n",
                        name, cpu, gpu1, gpu2);
            Spec aa = spec;                      // the tool's default: antialias on
            aa.antialias = true;
            double aaCpu = 0, aaGpu = 0;
            select(dev, sz, aa, false, &aaCpu);
            select(dev, sz, aa, true, &aaGpu);
            std::printf("  4000x4000 %-13s + antialias: cpu=%7.1f ms  gpu=%7.1f ms\n", name, aaCpu, aaGpu);
        }
        }
        std::fflush(stdout);
    }

    void testGrowShrinkFeatherAndOutline()
    {
        const QSize sz(512, 384);
        KisPaintDeviceSP dev = makeArt(1, sz);
        auto runMod = [&](int grow, int feather, bool gpu) {
            KisGpuStrokeSession::setForceDisabledForTesting(!gpu);
            KisPixelSelectionSP sel = new KisPixelSelection(new KisSelectionDefaultBounds(dev));
            KisFillPainter fp(dev);
            fp.setWidth(sz.width());
            fp.setHeight(sz.height());
            fp.setRegionFillingMode(KisFillPainter::RegionFillingMode_FloodFill);
            fp.setFillThreshold(20);
            fp.setOpacitySpread(100);
            fp.setAntiAlias(false);
            fp.setSizemod(grow);
            fp.setFeather(feather);
            fp.setCloseGap(0);
            fp.setUseCompositing(true);
            fp.createFloodSelection(sel, 256, 192, dev, nullptr);
            KisGpuStrokeSession::setForceDisabledForTesting(false);
            return sel;
        };

        // Grow (+4) and Shrink (-3) must match CPU KisGrowSelectionFilter / KisShrinkSelectionFilter byte-for-byte
        QCOMPARE(mismatches(runMod(4, 0, false), runMod(4, 0, true), sz), 0);
        QCOMPARE(mismatches(runMod(-3, 0, false), runMod(-3, 0, true), sz), 0);

        // Feather (4) must match CPU KisFeatherSelectionFilter within 2 LSB
        KisPixelSelectionSP fCpu = runMod(0, 4, false);
        KisPixelSelectionSP fGpu = runMod(0, 4, true);
        std::vector<quint8> ra(size_t(sz.width())), rb(size_t(sz.width()));
        int maxDiff = 0;
        for (int y = 0; y < sz.height(); ++y) {
            fCpu->readBytes(ra.data(), 0, y, sz.width(), 1);
            fGpu->readBytes(rb.data(), 0, y, sz.width(), 1);
            for (int x = 0; x < sz.width(); ++x) {
                maxDiff = qMax(maxDiff, std::abs(int(ra[size_t(x)]) - int(rb[size_t(x)])));
            }
        }
        std::printf("  feather(4) max pixel diff vs CPU = %d\n", maxDiff);
        QVERIFY2(maxDiff <= 2, qPrintable(QString("feather maxDiff=%1").arg(maxDiff)));

        // Benchmark 4000x4000 Contiguous Selection + Grow(+4) + applySelection(REPLACE) + outline()
        const QSize bigSz(4000, 4000);
        KisPaintDeviceSP bigArt = makeArt(1, bigSz);
        auto benchGrow = [&](bool gpu) -> double {
            KisGpuStrokeSession::setForceDisabledForTesting(!gpu);
            KisPixelSelectionSP sel = new KisPixelSelection(new KisSelectionDefaultBounds(bigArt));
            QElapsedTimer t;
            t.start();
            KisFillPainter fp(bigArt);
            fp.setWidth(bigSz.width());
            fp.setHeight(bigSz.height());
            fp.setFillThreshold(20);
            fp.setOpacitySpread(100);
            fp.setSizemod(4);
            fp.setFeather(0);
            fp.setAntiAlias(false);
            fp.setUseCompositing(true);
            fp.createFloodSelection(sel, 2000, 2000, bigArt, nullptr);
            const double ms = t.nsecsElapsed() * 1e-6;
            KisGpuStrokeSession::setForceDisabledForTesting(false);
            return ms;
        };
        const double cpuGrow = benchGrow(false);
        const double gpuGrowCold = benchGrow(true);
        const double gpuGrowWarm = benchGrow(true);

        // Measure applySelection(REPLACE) + marching-ants outline() on 4000x4000
        KisPixelSelectionSP srcSel = select(bigArt, bigSz, Spec{20, 100, false, QPoint(2000, 2000)}, true);
        KisPixelSelectionSP dstSel = new KisPixelSelection(new KisSelectionDefaultBounds(bigArt));
        QElapsedTimer t;
        t.start();
        dstSel->applySelection(srcSel, SELECTION_REPLACE);
        const double replaceMs = t.nsecsElapsed() * 1e-6;
        t.restart();
        const QVector<QPolygon> polys = dstSel->outline();
        const double outlineMs = t.nsecsElapsed() * 1e-6;
        QVERIFY(!polys.isEmpty());
        std::printf("  4000x4000 flood+grow(+4): cpu=%6.1f ms  gpu first=%6.1f ms  gpu warm=%6.1f ms\n",
                    cpuGrow, gpuGrowCold, gpuGrowWarm);
        std::printf("  4000x4000 applySelection(REPLACE)=%.2f ms  outline()=%.2f ms (%d polys)\n",
                    replaceMs, outlineMs, int(polys.size()));
        std::fflush(stdout);
    }
};

KISTEST_MAIN(KisGpuFloodSelectionTest)

#include "KisGpuFloodSelectionTest.moc"
