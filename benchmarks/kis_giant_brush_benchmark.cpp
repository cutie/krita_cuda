/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "kis_giant_brush_benchmark.h"

#include <QElapsedTimer>
#include <algorithm>
#include <cstdio>
#include <vector>

#include <KoColor.h>
#include <KoColorSpace.h>
#include <KoColorSpaceRegistry.h>
#include <KoCompositeOpRegistry.h>

#include <kis_auto_brush.h>
#include <kis_fixed_paint_device.h>
#include <kis_image.h>
#include <kis_mask_generator.h>
#include <kis_paint_device.h>
#include <kis_paint_information.h>
#include <kis_paint_layer.h>
#include <kis_painter.h>
#include <kis_transaction.h>
#include <KisRenderedDab.h>

#ifdef HAVE_KRITA_GPU
#include <KisCudaContext.h>
#include <KisGpuTileCache.h>
#endif

namespace {

void runGiantStrokeBench(const KoColorSpace *cs, const char *label)
{
    const int imgW = 8192;
    const int imgH = 8192;
    const int numLayers = 8;
    const int brushDiameter = 4000;
    const int numDabs = 20;

    KisImageSP image = new KisImage(nullptr, imgW, imgH, cs, "giant_brush_bench");

    KisPaintLayerSP activeLayer;
    for (int i = 0; i < numLayers; ++i) {
        KisPaintLayerSP layer = new KisPaintLayer(image, QString("layer_%1").arg(i), 220, cs);
        KoColor fillCol(QColor((i * 37) % 255, (i * 73) % 255, (i * 113) % 255, 200), cs);
        layer->paintDevice()->fill(0, 0, imgW, imgH, fillCol.data());
        image->addNode(layer, image->root());
        if (i == numLayers / 2) {
            activeLayer = layer;
        }
    }
    image->initialRefreshGraph();

    KisCircleMaskGenerator *maskGen =
        new KisCircleMaskGenerator(brushDiameter, 1.0, 0.5, 0.5, 2, true);
    KisBrushSP brush(new KisAutoBrush(maskGen, 0.0, 0.0));

    KoColor paintCol(QColor(240, 80, 40, 255), cs);

    std::vector<double> dabGenMs;
    std::vector<double> bltMs;
    std::vector<double> mergeMs;
    std::vector<double> totalStepMs;

    QElapsedTimer totalTimer;
    totalTimer.start();

    KisTransaction transaction(activeLayer->paintDevice());
    KisPainter painter(activeLayer->paintDevice());
    painter.setCompositeOpId(COMPOSITE_OVER);

    for (int i = 0; i < numDabs; ++i) {
        QElapsedTimer stepTimer;
        stepTimer.start();

        const double t = double(i) / std::max(1, numDabs - 1);
        const QPointF center(2200.0 + t * 3800.0, 4096.0);
        const double angle = i * 0.13; // slightly varying angle to defeat trivial dab cache
        KisPaintInformation info(center, 0.85);
        KisDabShape shape(1.0, 1.0, angle);

        // 1. CPU Dab Generation (4000x4000 KisFixedPaintDevice)
        QElapsedTimer t1;
        t1.start();
        KisFixedPaintDeviceSP dabDev = new KisFixedPaintDevice(cs);
        brush->mask(dabDev, paintCol, shape, info, 0.0, 0.0);
        dabGenMs.push_back(t1.nsecsElapsed() / 1e6);

        // 2. CPU Tile CoW + SIMD bitBlt (4,096 tiles)
        QElapsedTimer t2;
        t2.start();
        const QRect dabBounds(int(center.x()) - dabDev->bounds().width() / 2,
                              int(center.y()) - dabDev->bounds().height() / 2,
                              dabDev->bounds().width(),
                              dabDev->bounds().height());
        KisRenderedDab renderedDab;
        renderedDab.device = dabDev;
        renderedDab.offset = dabBounds.topLeft();
        renderedDab.opacity = 1.0;
        renderedDab.flow = 0.85;
        renderedDab.averageOpacity = 1.0;

        QList<KisRenderedDab> dabs;
        dabs.append(renderedDab);
        painter.bltFixed(dabBounds, dabs);
        bltMs.push_back(t2.nsecsElapsed() / 1e6);

        // 3. Multi-layer KisAsyncMerger projection update
        QElapsedTimer t3;
        t3.start();
        activeLayer->setDirty(dabBounds);
        image->waitForDone();
        mergeMs.push_back(t3.nsecsElapsed() / 1e6);

        totalStepMs.push_back(stepTimer.nsecsElapsed() / 1e6);
    }

    transaction.end();
    const double strokeWallMs = totalTimer.nsecsElapsed() / 1e6;

    auto pct = [](std::vector<double> v, double p) {
        std::sort(v.begin(), v.end());
        size_t idx = std::min(v.size() - 1, size_t(p * (v.size() - 1)));
        return v[idx];
    };

    std::printf(
        "\n=== [%s] 8192x8192 (%d layers), %d dabs @ %dx%d px ===\n"
        "  Dab mask gen : p50 = %7.2f ms | p95 = %7.2f ms\n"
        "  Tile blt+CoW : p50 = %7.2f ms | p95 = %7.2f ms\n"
        "  Layer merge  : p50 = %7.2f ms | p95 = %7.2f ms\n"
        "  Step E2E     : p50 = %7.2f ms | p95 = %7.2f ms  (%.2f FPS)\n"
        "  20-dab total : %.1f ms (target on RTX A6000 GPU: < 20 ms total / > 120 FPS)\n\n",
        label, numLayers, numDabs, brushDiameter, brushDiameter,
        pct(dabGenMs, 0.50), pct(dabGenMs, 0.95),
        pct(bltMs, 0.50), pct(bltMs, 0.95),
        pct(mergeMs, 0.50), pct(mergeMs, 0.95),
        pct(totalStepMs, 0.50), pct(totalStepMs, 0.95),
        1000.0 / std::max(0.001, pct(totalStepMs, 0.50)),
        strokeWallMs);
    std::fflush(stdout);
}

} // namespace

void KisGiantBrushBenchmark::benchmark4000pxStrokeAndMergeRgba8()
{
    runGiantStrokeBench(KoColorSpaceRegistry::instance()->rgb8(), "RGBA8");
}

void KisGiantBrushBenchmark::benchmark4000pxStrokeAndMergeRgba16()
{
    runGiantStrokeBench(KoColorSpaceRegistry::instance()->rgb16(), "RGBA16");
}

#ifdef HAVE_KRITA_GPU
namespace {

void runGiantStrokeGpuBench(const KoColorSpace *cs, const char *label)
{
    const int imgW = 8192;
    const int imgH = 8192;
    const int brushDiameter = 4000;
    const int numDabs = 20;
    const QRect bounds(0, 0, imgW, imgH);

    KisCudaContext *ctx = KisCudaContext::instance();
    QVERIFY(ctx->isAvailable());

    KisPaintDeviceSP belowDev = new KisPaintDevice(cs);
    KisPaintDeviceSP activeDev = new KisPaintDevice(cs);
    KisPaintDeviceSP aboveDev = new KisPaintDevice(cs);

    KoColor cBelow(QColor(40, 80, 140, 255), cs);
    KoColor cActive(QColor(120, 120, 120, 180), cs);
    KoColor cAbove(QColor(20, 40, 20, 60), cs);
    belowDev->fill(0, 0, imgW, imgH, cBelow.data());
    activeDev->fill(0, 0, imgW, imgH, cActive.data());
    aboveDev->fill(0, 0, imgW, imgH, cAbove.data());

    KisGpuLayerMirror belowGpu(cs);
    KisGpuLayerMirror activeGpu(cs);
    KisGpuLayerMirror aboveGpu(cs);
    KisGpuLayerMirror projGpu(cs);

    QVERIFY(belowGpu.ensureGpuValid(belowDev, bounds));
    QVERIFY(activeGpu.ensureGpuValid(activeDev, bounds));
    QVERIFY(aboveGpu.ensureGpuValid(aboveDev, bounds));
    QVERIFY(projGpu.ensureAllocated(bounds));
    ctx->synchronizeAll();

    KoColor paintCol(QColor(240, 80, 40, 255), cs);

    std::vector<double> stepMs;
    stepMs.reserve(numDabs);

    QElapsedTimer strokeTimer;
    strokeTimer.start();

    for (int i = 0; i < numDabs; ++i) {
        QElapsedTimer stepTimer;
        stepTimer.start();

        const double t = double(i) / std::max(1, numDabs - 1);
        const QPointF center(2200.0 + t * 3800.0, 4096.0);
        const double angle = i * 0.13;

        KisGpuStrokeDispatcher::stampCircleDabAndComposite(
            activeGpu, &belowGpu, &aboveGpu, &projGpu,
            center, brushDiameter, 1.0, angle,
            0.5, 0.85, 0.86, paintCol, bounds, ctx->computeStream());
        ctx->synchronizeCompute();

        stepMs.push_back(stepTimer.nsecsElapsed() / 1e6);
    }

    const double strokeWallMs = strokeTimer.nsecsElapsed() / 1e6;

    QElapsedTimer flushTimer;
    flushTimer.start();
    QVERIFY(activeGpu.flushToCpu(activeDev, QRect(200, 2096, 7800, 4000)));
    const double flushMs = flushTimer.nsecsElapsed() / 1e6;

    auto pct = [](std::vector<double> v, double p) {
        std::sort(v.begin(), v.end());
        size_t idx = std::min(v.size() - 1, size_t(p * (v.size() - 1)));
        return v[idx];
    };

    std::printf(
        "\n=== [CUDA GPU %s] 8192x8192 (fused dab + 3-plane merge), %d dabs @ %dx%d px ===\n"
        "  Fused Dab+Merge : p50 = %7.3f ms | p95 = %7.3f ms  (%.1f FPS!)\n"
        "  20-dab GPU total: %.2f ms  |  Stroke-end async DMA writeback: %.2f ms\n\n",
        label, numDabs, brushDiameter, brushDiameter,
        pct(stepMs, 0.50), pct(stepMs, 0.95),
        1000.0 / std::max(0.001, pct(stepMs, 0.50)),
        strokeWallMs, flushMs);
    std::fflush(stdout);
}

} // namespace
#else
namespace {
void runGiantStrokeGpuBench(const KoColorSpace *, const char *)
{
    QSKIP("Built without CUDA GPU canvas (libkritagpu)");
}
} // namespace
#endif

void KisGiantBrushBenchmark::benchmark4000pxCudaGpuRgba8()
{
    runGiantStrokeGpuBench(KoColorSpaceRegistry::instance()->rgb8(), "RGBA8");
}

void KisGiantBrushBenchmark::benchmark4000pxCudaGpuRgba16()
{
    runGiantStrokeGpuBench(KoColorSpaceRegistry::instance()->rgb16(), "RGBA16");
}

SIMPLE_TEST_MAIN(KisGiantBrushBenchmark)
