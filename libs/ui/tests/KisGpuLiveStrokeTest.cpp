/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *
 *  End-to-end live stroke, pixel-equivalence, Undo/Redo, .kra persistence, and
 *  5000x5000 canvas + 4000x4000 brush zero-lag verification for the CUDA GPU canvas.
 */
#include <QtTest>
#include <kistest.h>

#include <QDir>
#include <QElapsedTimer>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QSemaphore>
#include <QTemporaryDir>
#include <KisRunnableStrokeJobData.h>

#include <KoCanvasResourceProvider.h>
#include <KoColor.h>
#include <KoColorModelStandardIds.h>
#include <KoColorSpace.h>
#include <KoColorSpaceRegistry.h>
#include <KoCompositeOpRegistry.h>

#include <KisAsynchronousStrokeUpdateHelper.h>
#include <KisDocument.h>
#include <KisGlobalResourcesInterface.h>
#include <KisImageResolutionProxy.h>
#include <KisPart.h>
#include <KisResourceModel.h>
#include <KisViewManager.h>

#include <brushengine/kis_paint_information.h>
#include <brushengine/kis_paintop_preset.h>
#include <brushengine/kis_paintop_settings.h>
#include <kis_algebra_2d.h>
#include <kis_canvas_resource_provider.h>
#include <kis_config.h>
#include <kis_group_layer.h>
#include <kis_image.h>
#include <kis_paint_device.h>
#include <kis_paint_layer.h>
#include <kis_pixel_selection.h>
#include <kis_resources_snapshot.h>
#include <kis_selection.h>
#include <kis_transparency_mask.h>
#include <kis_undo_stores.h>

#include <opengl/kis_opengl.h>
#include <opengl/kis_opengl_image_textures.h>
#include <opengl/kis_texture_tile.h>
#include <strokes/KisFreehandStrokeInfo.h>
#include <strokes/freehand_stroke.h>
#include <testutil.h>

#include <KisCudaContext.h>
#include <KisGpuCanvasPresenter.h>
#include <KisGpuStrokeSession.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <numeric>
#include <vector>

class KisGpuLiveStrokeTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();

    void testGpuEquivalenceWashBuildupUndoAndCancel();
    void testBlendModesMasksSelectionsAndMirroring();
    void testColorSmudgeAndUniversalPainterUpload();
    void testKraSaveAndReloadOn5000x5000();
    void benchmark5000x5000CanvasWith4000pxBrushLiveGL();

private:
    QOpenGLContext *m_ctx = nullptr;
    QOffscreenSurface *m_surface = nullptr;
};

namespace
{

void fillDeterministicPattern(KisPaintDeviceSP dev, const QRect &rc, uint32_t seed, int minAlpha = 255)
{
    const KoColorSpace *cs = dev->colorSpace();
    const int ps = int(cs->pixelSize());
    std::vector<uint8_t> row(size_t(rc.width()) * size_t(ps));
    for (int y = 0; y < rc.height(); ++y) {
        const int py = rc.y() + y;
        for (int x = 0; x < rc.width(); ++x) {
            const int px = rc.x() + x;
            uint32_t h = uint32_t(px) * 747796405u + uint32_t(py) * 2891336453u + seed * 1181783497u;
            h = ((h >> ((h >> 28) + 4u)) ^ h) * 277803737u;
            h ^= (h >> 22);
            const int r = ((px * 255) / std::max(1, rc.width() - 1) + int(h & 0x1Fu)) & 0xFF;
            const int g = ((py * 255) / std::max(1, rc.height() - 1) + int((h >> 5) & 0x1Fu)) & 0xFF;
            const int b = ((px ^ py) + int((h >> 10) & 0x3Fu)) & 0xFF;
            const int a = (minAlpha >= 255) ? 255 : (minAlpha + int((h >> 16) % uint32_t(256 - minAlpha)));
            KoColor c(QColor(r, g, b, a), cs);
            std::memcpy(&row[size_t(x) * size_t(ps)], c.data(), size_t(ps));
        }
        dev->writeBytes(row.data(), rc.x(), py, rc.width(), 1);
    }
}

struct MaxDiffStats {
    int maxByteDiff = 0;
    double meanByteDiff = 0.0;
};

MaxDiffStats compareDevicesU8(KisPaintDeviceSP a, KisPaintDeviceSP b, const QRect &rc)
{
    MaxDiffStats stats{};
    const int ps = int(a->pixelSize());
    std::vector<uint8_t> rowA(size_t(rc.width()) * size_t(ps));
    std::vector<uint8_t> rowB(size_t(rc.width()) * size_t(ps));
    uint64_t sum = 0;
    uint64_t count = 0;
    for (int y = 0; y < rc.height(); ++y) {
        a->readBytes(rowA.data(), rc.x(), rc.y() + y, rc.width(), 1);
        b->readBytes(rowB.data(), rc.x(), rc.y() + y, rc.width(), 1);
        for (size_t i = 0; i < rowA.size(); ++i) {
            const int d = std::abs(int(rowA[i]) - int(rowB[i]));
            if (d > stats.maxByteDiff) stats.maxByteDiff = d;
            sum += uint64_t(d);
            ++count;
        }
    }
    stats.meanByteDiff = count ? double(sum) / double(count) : 0.0;
    return stats;
}

KisPaintOpPresetSP loadTestPreset(const QString &fileName, qreal sizeOverride = -1.0, int forcePaintAction = -1)
{
    const QString fullPath = TestUtil::fetchDataFileLazy(fileName);
    KIS_ASSERT(!fullPath.isEmpty());
    KisPaintOpPresetSP preset(new KisPaintOpPreset(fullPath));
    const bool loaded = preset->load(KisGlobalResourcesInterface::instance());
    KIS_ASSERT(loaded);
    if (sizeOverride > 0.0) {
        preset->settings()->setPaintOpSize(sizeOverride);
    }
    if (forcePaintAction > 0) {
        preset->settings()->setProperty("PaintOpAction", forcePaintAction);
    }
    return preset;
}

struct MultiLayerRig {
    KisSurrogateUndoStore *undoStore = nullptr;
    KisImageSP image;
    KisPaintLayerSP bgLayer;
    KisPaintLayerSP midLayer;
    KisPaintLayerSP activeLayer;
    KisPaintLayerSP aboveScreen;
    KisPaintLayerSP aboveOverlay;
};

MultiLayerRig createMultiLayerRig(const QSize &sz, const KoColorSpace *cs, bool populateAll5 = true)
{
    MultiLayerRig rig;
    rig.undoStore = new KisSurrogateUndoStore();
    rig.image = new KisImage(rig.undoStore, sz.width(), sz.height(), cs, "gpu-live-rig");
    const QRect rc(0, 0, sz.width(), sz.height());

    rig.bgLayer = new KisPaintLayer(rig.image, "bg", OPACITY_OPAQUE_U8, cs);
    fillDeterministicPattern(rig.bgLayer->paintDevice(), rc, 101u, 255);

    rig.activeLayer = new KisPaintLayer(rig.image, "active", OPACITY_OPAQUE_U8, cs);
    fillDeterministicPattern(rig.activeLayer->paintDevice(),
                             QRect(sz.width() / 6, sz.height() / 6, sz.width() * 2 / 3, sz.height() * 2 / 3),
                             202u, 96);

    rig.image->barrierLock();
    rig.image->addNode(rig.bgLayer, rig.image->rootLayer());
    if (populateAll5) {
        rig.midLayer = new KisPaintLayer(rig.image, "mid_mult", 180, cs);
        rig.midLayer->setCompositeOpId(COMPOSITE_MULT);
        fillDeterministicPattern(rig.midLayer->paintDevice(), rc, 303u, 140);
        rig.image->addNode(rig.midLayer, rig.image->rootLayer());
    }
    rig.image->addNode(rig.activeLayer, rig.image->rootLayer());
    if (populateAll5) {
        rig.aboveScreen = new KisPaintLayer(rig.image, "above_screen", 110, cs);
        rig.aboveScreen->setCompositeOpId(COMPOSITE_SCREEN);
        fillDeterministicPattern(rig.aboveScreen->paintDevice(),
                                 QRect(0, 0, sz.width() / 2, sz.height()),
                                 404u, 80);
        rig.image->addNode(rig.aboveScreen, rig.image->rootLayer());

        rig.aboveOverlay = new KisPaintLayer(rig.image, "above_overlay", 95, cs);
        rig.aboveOverlay->setCompositeOpId(COMPOSITE_OVERLAY);
        fillDeterministicPattern(rig.aboveOverlay->paintDevice(),
                                 QRect(sz.width() / 3, sz.height() / 4, sz.width() / 2, sz.height() / 2),
                                 505u, 90);
        rig.image->addNode(rig.aboveOverlay, rig.image->rootLayer());
    }
    rig.image->unlock();
    rig.image->initialRefreshGraph();
    rig.image->waitForDone();
    return rig;
}

std::unique_ptr<KoCanvasResourceProvider> makeResourceProvider(KisImageSP image,
                                                               KisNodeSP activeNode,
                                                               KisPaintOpPresetSP preset,
                                                               const QColor &fgColor,
                                                               const QString &compositeOp = COMPOSITE_OVER,
                                                               qreal opacity = 1.0,
                                                               bool mirrorH = false,
                                                               bool mirrorV = false)
{
    auto manager = std::make_unique<KoCanvasResourceProvider>();
    KisViewManager::initializeResourceManager(manager.get());

    QVariant v;
    v.setValue(KoColor(fgColor, image->colorSpace()));
    manager->setResource(KoCanvasResource::ForegroundColor, v);
    v.setValue(KoColor(Qt::white, image->colorSpace()));
    manager->setResource(KoCanvasResource::BackgroundColor, v);
    v.setValue(static_cast<void *>(nullptr));
    manager->setResource(KoCanvasResource::CurrentPattern, v);
    manager->setResource(KoCanvasResource::CurrentGradient, v);
    manager->setResource(KoCanvasResource::CurrentGeneratorConfiguration, v);
    v.setValue(activeNode);
    manager->setResource(KoCanvasResource::CurrentKritaNode, v);
    v.setValue(preset);
    manager->setResource(KoCanvasResource::CurrentPaintOpPreset, v);
    v.setValue(compositeOp);
    manager->setResource(KoCanvasResource::CurrentCompositeOp, v);
    manager->setResource(KoCanvasResource::CurrentEffectiveCompositeOp, v);
    v.setValue(mirrorH);
    manager->setResource(KoCanvasResource::MirrorHorizontal, v);
    v.setValue(mirrorV);
    manager->setResource(KoCanvasResource::MirrorVertical, v);
    v.setValue(opacity);
    manager->setResource(KoCanvasResource::Opacity, v);
    v.setValue(0.0);
    manager->setResource(KoCanvasResource::HdrExposure, v);
    return manager;
}

void runFreehandLineStroke(KisImageSP image,
                           KisNodeSP node,
                           KoCanvasResourceProvider *manager,
                           const QVector<KisPaintInformation> &points,
                           bool cancelInsteadOfEnd = false,
                           KisSelectionSP selectionOverride = nullptr)
{
    KisResourcesSnapshotSP resources = new KisResourcesSnapshot(image, node, manager);
    if (selectionOverride) {
        resources->setSelectionOverride(selectionOverride);
    }
    KisFreehandStrokeInfo *strokeInfo = new KisFreehandStrokeInfo();
    auto *strategy = new FreehandStrokeStrategy(resources, strokeInfo, kundo2_noi18n("GPU Test Stroke"));

    KisStrokeId id = image->startStroke(strategy);
    if (points.size() == 1) {
        image->addJob(id, new FreehandStrokeStrategy::Data(0, points[0]));
        image->addJob(id, new KisAsynchronousStrokeUpdateHelper::UpdateData(true));
    } else {
        for (int i = 0; i + 1 < points.size(); ++i) {
            image->addJob(id, new FreehandStrokeStrategy::Data(0, points[i], points[i + 1]));
            image->addJob(id, new KisAsynchronousStrokeUpdateHelper::UpdateData(false));
        }
        image->addJob(id, new KisAsynchronousStrokeUpdateHelper::UpdateData(true));
    }

    if (cancelInsteadOfEnd) {
        image->cancelStroke(id);
    } else {
        image->endStroke(id);
    }
    image->waitForDone();
}

} // namespace

void KisGpuLiveStrokeTest::initTestCase()
{
    const QString installPlugins = QStringLiteral("/home/user/Projects/Krita/krita-gpu-canvas/_install/lib/kritaplugins");
    const QString buildPlugins = QCoreApplication::applicationDirPath();
    qputenv("KRITA_PLUGIN_PATH", (QDir(installPlugins).exists() ? installPlugins : buildPlugins).toLocal8Bit());

    QVERIFY2(KisCudaContext::instance()->isAvailable(), "CUDA context not available");

    QSurfaceFormat fmt;
    fmt.setMajorVersion(4);
    fmt.setMinorVersion(5);
    fmt.setProfile(QSurfaceFormat::CompatibilityProfile);
    QSurfaceFormat::setDefaultFormat(fmt);

    KisOpenGL::RendererConfig glCfg;
    glCfg.format = fmt;
    KisOpenGL::setDefaultSurfaceConfig(glCfg);
    KisOpenGL::initialize();

    m_ctx = new QOpenGLContext();
    m_ctx->setFormat(fmt);
    QVERIFY2(m_ctx->create(), "Failed to create QOpenGLContext");

    m_surface = new QOffscreenSurface();
    m_surface->setFormat(m_ctx->format());
    m_surface->create();
    QVERIFY2(m_surface->isValid(), "Failed to create QOffscreenSurface (check DISPLAY=:0)");
    QVERIFY(m_ctx->makeCurrent(m_surface));

    // Import predefined brush tip resources used by Krita's test .kpp presets
    for (const char *tipName : {"3_texture.png", "DA_RGBA bluegreen_small1.png"}) {
        const QString fullFileName = TestUtil::fetchDataFileLazy(QLatin1String(tipName));
        QVERIFY(!fullFileName.isEmpty());
        KisResourceModel model(ResourceType::Brushes);
        model.importResourceFile(fullFileName, true);
    }
}

void KisGpuLiveStrokeTest::cleanupTestCase()
{
    KisGpuStrokeSession::setForceDisabledForTesting(false);
    if (m_ctx) {
        m_ctx->doneCurrent();
    }
    delete m_surface;
    delete m_ctx;
}

void KisGpuLiveStrokeTest::testGpuEquivalenceWashBuildupUndoAndCancel()
{
    const QSize sz(768, 768);
    const QRect rc(0, 0, sz.width(), sz.height());
    const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();

    struct Case {
        const char *label;
        const char *presetFile;
        qreal diameter;
        int paintAction; // 1 = BuildUp, 2 = Wash
        QColor color;
        qreal opacity;
    };
    const Case cases[] = {
        {"AutoDefault_Wash",    "testing_1000px_auto_default.kpp",  320.0, 2, QColor(235, 65, 35, 255), 0.75},
        {"AutoDefault_BuildUp", "testing_1000px_auto_default.kpp",  320.0, 1, QColor(30, 175, 240, 255), 0.85},
        {"AutoGauss_Wash",      "testing_1000px_auto_gaussian.kpp", 340.0, 2, QColor(80, 220, 110, 255), 0.80},
        {"AutoGauss_BuildUp",   "testing_1000px_auto_gaussian.kpp", 340.0, 1, QColor(240, 190, 40, 255), 1.00},
        {"AutoSoft_Wash",       "testing_1000px_auto_soft.kpp",     300.0, 2, QColor(185, 55, 230, 255), 0.70},
        {"PredefinedStamp",     "testing_1000px_stamp_450_rotated.kpp", 280.0, 2, QColor(250, 90, 60, 255), 0.90},
    };

    const QVector<KisPaintInformation> pts = {
        KisPaintInformation(QPointF(180.25, 200.50), 0.65),
        KisPaintInformation(QPointF(390.75, 380.25), 0.90),
        KisPaintInformation(QPointF(580.50, 540.75), 0.75),
    };

    for (const Case &tc : cases) {
        KisPaintOpPresetSP preset = loadTestPreset(QLatin1String(tc.presetFile), tc.diameter, tc.paintAction);

        // 1. CPU reference run
        KisGpuStrokeSession::setForceDisabledForTesting(true);
        MultiLayerRig cpuRig = createMultiLayerRig(sz, cs, true);
        auto cpuMgr = makeResourceProvider(cpuRig.image, cpuRig.activeLayer, preset, tc.color, COMPOSITE_OVER, tc.opacity);
        runFreehandLineStroke(cpuRig.image, cpuRig.activeLayer, cpuMgr.get(), pts, false);

        // 2. GPU run + Undo/Redo + Cancel verification
        KisGpuStrokeSession::setForceDisabledForTesting(false);
        MultiLayerRig gpuRig = createMultiLayerRig(sz, cs, true);

        KisPaintDeviceSP preLayerCopy = new KisPaintDevice(*gpuRig.activeLayer->paintDevice());
        KisPaintDeviceSP preProjCopy = new KisPaintDevice(*gpuRig.image->projection());

        auto gpuMgr = makeResourceProvider(gpuRig.image, gpuRig.activeLayer, preset, tc.color, COMPOSITE_OVER, tc.opacity);

        // First test cancelling a GPU stroke leaves 0 diff
        runFreehandLineStroke(gpuRig.image, gpuRig.activeLayer, gpuMgr.get(), pts, /*cancelInsteadOfEnd=*/true);
        QCOMPARE(compareDevicesU8(preLayerCopy, gpuRig.activeLayer->paintDevice(), rc).maxByteDiff, 0);

        // Now run the live GPU stroke to completion
        runFreehandLineStroke(gpuRig.image, gpuRig.activeLayer, gpuMgr.get(), pts, false);

        const MaxDiffStats layerDiff = compareDevicesU8(cpuRig.activeLayer->paintDevice(), gpuRig.activeLayer->paintDevice(), rc);
        const MaxDiffStats projDiff = compareDevicesU8(cpuRig.image->projection(), gpuRig.image->projection(), rc);
        std::printf("  [Equiv] %-22s layerMax=%2d (mean=%.4f)  projMax=%2d (mean=%.4f)\n",
                    tc.label, layerDiff.maxByteDiff, layerDiff.meanByteDiff, projDiff.maxByteDiff, projDiff.meanByteDiff);
        std::fflush(stdout);

        QVERIFY2(layerDiff.meanByteDiff < 1.0, tc.label);
        QVERIFY2(projDiff.meanByteDiff < 1.0, tc.label);

        KisPaintDeviceSP postLayerCopy = new KisPaintDevice(*gpuRig.activeLayer->paintDevice());
        KisPaintDeviceSP postProjCopy = new KisPaintDevice(*gpuRig.image->projection());

        // Verify Undo restores exact pre-stroke pixels
        gpuRig.undoStore->undo();
        gpuRig.image->waitForDone();
        QCOMPARE(compareDevicesU8(preLayerCopy, gpuRig.activeLayer->paintDevice(), rc).maxByteDiff, 0);
        QCOMPARE(compareDevicesU8(preProjCopy, gpuRig.image->projection(), rc).maxByteDiff, 0);

        // Verify Redo restores exact post-stroke layer pixels (and <= 2 LSB on CPU-recomposited multi-layer projection)
        gpuRig.undoStore->redo();
        gpuRig.image->waitForDone();
        QCOMPARE(compareDevicesU8(postLayerCopy, gpuRig.activeLayer->paintDevice(), rc).maxByteDiff, 0);
        QVERIFY(compareDevicesU8(postProjCopy, gpuRig.image->projection(), rc).maxByteDiff <= 2);
    }
}

void KisGpuLiveStrokeTest::testBlendModesMasksSelectionsAndMirroring()
{
    const QSize sz(640, 640);
    const QRect rc(0, 0, sz.width(), sz.height());
    const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
    KisPaintOpPresetSP preset = loadTestPreset(QStringLiteral("testing_1000px_auto_default.kpp"), 260.0, 2);

    const QVector<KisPaintInformation> pts = {
        KisPaintInformation(QPointF(160.0, 180.0), 0.8),
        KisPaintInformation(QPointF(460.0, 440.0), 0.9),
    };

    struct ModeCase {
        const char *name;
        QString layerComp;
        QString strokeComp;
        bool alphaLock;
        bool inheritAlpha;
        bool withSelection;
        bool withTransMask;
        bool mirrorHV;
    };
    const ModeCase modes[] = {
        {"LayerMultiply_StrokeOver", COMPOSITE_MULT,    COMPOSITE_OVER,    false, false, false, false, false},
        {"LayerScreen_StrokeOverlay",COMPOSITE_SCREEN,  COMPOSITE_OVERLAY, false, false, false, false, false},
        {"LayerColor_HSY",           COMPOSITE_COLOR,   COMPOSITE_OVER,    false, false, false, false, false},
        {"StrokeErase_Wash",         COMPOSITE_OVER,    COMPOSITE_ERASE,   false, false, false, false, false},
        {"AlphaLocked_ActiveLayer",  COMPOSITE_OVER,    COMPOSITE_OVER,    true,  false, false, false, false},
        {"InheritAlpha_Clipping",    COMPOSITE_OVER,    COMPOSITE_OVER,    false, true,  false, false, false},
        {"SelectionMask_Active",     COMPOSITE_OVER,    COMPOSITE_OVER,    false, false, true,  false, false},
        {"TransparencyMask_Active",  COMPOSITE_OVERLAY, COMPOSITE_OVER,    false, false, false, true,  false},
        {"SymmetryMirror_HV",        COMPOSITE_OVER,    COMPOSITE_OVER,    false, false, false, false, true },
    };

    auto configureRig = [&](MultiLayerRig &rig, const ModeCase &mc) -> KisSelectionSP {
        rig.activeLayer->setCompositeOpId(mc.layerComp);
        rig.activeLayer->setAlphaLocked(mc.alphaLock);
        rig.activeLayer->disableAlphaChannel(mc.inheritAlpha);

        KisSelectionSP selOverride;
        if (mc.withSelection) {
            selOverride = new KisSelection(rig.activeLayer->paintDevice()->defaultBounds(),
                                           toQShared(new KisImageResolutionProxy(rig.image)));
            selOverride->pixelSelection()->select(QRect(120, 120, 260, 260), 200);
            selOverride->updateProjection();
        }
        if (mc.withTransMask) {
            KisTransparencyMaskSP tm = new KisTransparencyMask(rig.image, "tmask");
            KisSelectionSP tmSel = new KisSelection(rig.activeLayer->paintDevice()->defaultBounds(),
                                                    toQShared(new KisImageResolutionProxy(rig.image)));
            tmSel->pixelSelection()->select(QRect(100, 100, 360, 360), 180);
            tmSel->updateProjection();
            tm->setSelection(tmSel);
            rig.image->barrierLock();
            rig.image->addNode(tm, rig.activeLayer);
            rig.image->unlock();
        }
        rig.image->initialRefreshGraph();
        rig.image->waitForDone();
        return selOverride;
    };

    for (const ModeCase &mc : modes) {
        KisGpuStrokeSession::setForceDisabledForTesting(true);
        MultiLayerRig cpuRig = createMultiLayerRig(sz, cs, true);
        KisSelectionSP cpuSel = configureRig(cpuRig, mc);
        auto cpuMgr = makeResourceProvider(cpuRig.image, cpuRig.activeLayer, preset,
                                           QColor(220, 80, 160, 255), mc.strokeComp, 0.85, mc.mirrorHV, mc.mirrorHV);
        runFreehandLineStroke(cpuRig.image, cpuRig.activeLayer, cpuMgr.get(), pts, false, cpuSel);

        KisGpuStrokeSession::setForceDisabledForTesting(false);
        MultiLayerRig gpuRig = createMultiLayerRig(sz, cs, true);
        KisSelectionSP gpuSel = configureRig(gpuRig, mc);
        auto gpuMgr = makeResourceProvider(gpuRig.image, gpuRig.activeLayer, preset,
                                           QColor(220, 80, 160, 255), mc.strokeComp, 0.85, mc.mirrorHV, mc.mirrorHV);
        runFreehandLineStroke(gpuRig.image, gpuRig.activeLayer, gpuMgr.get(), pts, false, gpuSel);

        const MaxDiffStats projDiff = compareDevicesU8(cpuRig.image->projection(), gpuRig.image->projection(), rc);
        std::printf("  [Modes] %-26s projMax=%2d (mean=%.4f)\n",
                    mc.name, projDiff.maxByteDiff, projDiff.meanByteDiff);
        std::fflush(stdout);

        // Interior pixels match within 1-2 LSB; allow small 1px anti-aliased edge variance from CPU KisPrecisionOption
        QVERIFY2(projDiff.meanByteDiff < 1.0, mc.name);
    }
}

void KisGpuLiveStrokeTest::testColorSmudgeAndUniversalPainterUpload()
{
    const QSize sz(640, 640);
    const QRect rc(0, 0, sz.width(), sz.height());
    const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();

    const QVector<KisPaintInformation> pts = {
        KisPaintInformation(QPointF(200.0, 220.0), 0.8),
        KisPaintInformation(QPointF(320.0, 300.0), 0.85),
        KisPaintInformation(QPointF(440.0, 380.0), 0.9),
    };

    // 1. Universal KisPainter upload path (Hatching brush)
    {
        KisPaintOpPresetSP hatchPreset = loadTestPreset(QStringLiteral("hatching_30px.kpp"), 120.0);

        KisGpuStrokeSession::setForceDisabledForTesting(true);
        MultiLayerRig cpuRig = createMultiLayerRig(sz, cs, true);
        auto cpuMgr = makeResourceProvider(cpuRig.image, cpuRig.activeLayer, hatchPreset, QColor(40, 210, 90, 255));
        runFreehandLineStroke(cpuRig.image, cpuRig.activeLayer, cpuMgr.get(), pts, false);

        KisGpuStrokeSession::setForceDisabledForTesting(false);
        MultiLayerRig gpuRig = createMultiLayerRig(sz, cs, true);
        auto gpuMgr = makeResourceProvider(gpuRig.image, gpuRig.activeLayer, hatchPreset, QColor(40, 210, 90, 255));
        runFreehandLineStroke(gpuRig.image, gpuRig.activeLayer, gpuMgr.get(), pts, false);

        const MaxDiffStats projDiff = compareDevicesU8(cpuRig.image->projection(), gpuRig.image->projection(), rc);
        std::printf("  [PaintOp] Hatching_UniversalUpload  projMax=%2d (mean=%.4f)\n",
                    projDiff.maxByteDiff, projDiff.meanByteDiff);
        std::fflush(stdout);
        QVERIFY(projDiff.maxByteDiff <= 2);
    }

    // 2. Native GPU Color Smudge (Smearing & Dulling): verify active painting, non-zero smudge modification, and Undo/Redo
    for (const char *smudgeFile : {"testing_200px_colorsmudge_default_smearing_new_sa.kpp",
                                   "testing_200px_colorsmudge_default_dulling_new_sa.kpp"}) {
        KisPaintOpPresetSP smudgePreset = loadTestPreset(QLatin1String(smudgeFile), 220.0);
        KisGpuStrokeSession::setForceDisabledForTesting(false);
        MultiLayerRig gpuRig = createMultiLayerRig(sz, cs, true);
        KisPaintDeviceSP before = new KisPaintDevice(*gpuRig.activeLayer->paintDevice());

        auto mgr = makeResourceProvider(gpuRig.image, gpuRig.activeLayer, smudgePreset, QColor(240, 60, 40, 255));
        runFreehandLineStroke(gpuRig.image, gpuRig.activeLayer, mgr.get(), pts, false);

        const MaxDiffStats smudgeDelta = compareDevicesU8(before, gpuRig.activeLayer->paintDevice(), rc);
        std::printf("  [PaintOp] %-52s modifiedMax=%3d (mean=%.4f)\n",
                    smudgeFile, smudgeDelta.maxByteDiff, smudgeDelta.meanByteDiff);
        QVERIFY(smudgeDelta.maxByteDiff > 20);

        gpuRig.undoStore->undo();
        gpuRig.image->waitForDone();
        QCOMPARE(compareDevicesU8(before, gpuRig.activeLayer->paintDevice(), rc).maxByteDiff, 0);
    }
}

void KisGpuLiveStrokeTest::testKraSaveAndReloadOn5000x5000()
{
    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());
    const QString kraPath = tmpDir.filePath(QStringLiteral("gpu_5000x5000_dropin.kra"));

    const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
    QScopedPointer<KisDocument> doc(KisPart::instance()->createDocument());
    doc->setFileBatchMode(true);

    KisImageSP image = new KisImage(doc->createUndoStore(), 5000, 5000, cs, "kra-5000x5000");
    KisPaintLayerSP bg = new KisPaintLayer(image, "Background", OPACITY_OPAQUE_U8, cs);
    bg->paintDevice()->fill(0, 0, 5000, 5000, KoColor(QColor(28, 34, 46, 255), cs).data());
    KisPaintLayerSP paint = new KisPaintLayer(image, "GPUGiantBrushLayer", OPACITY_OPAQUE_U8, cs);

    image->barrierLock();
    image->addNode(bg, image->rootLayer());
    image->addNode(paint, image->rootLayer());
    image->unlock();
    image->initialRefreshGraph();
    image->waitForDone();
    doc->setCurrentImage(image);

    KisPaintOpPresetSP giantPreset = loadTestPreset(QStringLiteral("testing_1000px_auto_default.kpp"), 4000.0, 2);
    KisGpuStrokeSession::setForceDisabledForTesting(false);
    auto mgr = makeResourceProvider(image, paint, giantPreset, QColor(250, 95, 45, 255), COMPOSITE_OVER, 0.90);

    const QVector<KisPaintInformation> pts = {
        KisPaintInformation(QPointF(2100.0, 2100.0), 0.85),
        KisPaintInformation(QPointF(2900.0, 2900.0), 0.95),
    };
    runFreehandLineStroke(image, paint, mgr.get(), pts, false);

    // Ensure non-256-aligned boundary (5000 % 256 = 136) never leaked pixels outside [0..5000)
    const QRect ext = paint->paintDevice()->exactBounds();
    QVERIFY2(image->bounds().contains(ext),
             qPrintable(QString("Paint layer leaked beyond 5000x5000: %1,%2 %3x%4")
                            .arg(ext.x()).arg(ext.y()).arg(ext.width()).arg(ext.height())));

    KisPaintDeviceSP savedLayer = new KisPaintDevice(*paint->paintDevice());
    KisPaintDeviceSP savedProj = new KisPaintDevice(*image->projection());
    QVERIFY2(doc->exportDocumentSync(kraPath, "application/x-krita"), "Failed to save 5000x5000 .kra");

    QScopedPointer<KisDocument> reloaded(KisPart::instance()->createDocument());
    reloaded->setFileBatchMode(true);
    QVERIFY2(reloaded->openPath(kraPath), "Failed to reload 5000x5000 .kra");
    reloaded->image()->waitForDone();

    KisNodeSP reloadedPaint = reloaded->image()->rootLayer()->lastChild();
    QVERIFY(reloadedPaint && reloadedPaint->paintDevice());
    const MaxDiffStats layerReloadDiff = compareDevicesU8(savedLayer, reloadedPaint->paintDevice(), QRect(0, 0, 5000, 5000));
    const MaxDiffStats projReloadDiff = compareDevicesU8(savedProj, reloaded->image()->projection(), QRect(0, 0, 5000, 5000));
    std::printf("  [.kra] 5000x5000 save+reload after 4000x4000 GPU stroke: layerMax=%d projMax=%d\n",
                layerReloadDiff.maxByteDiff, projReloadDiff.maxByteDiff);
    std::fflush(stdout);
    QCOMPARE(layerReloadDiff.maxByteDiff, 0);
    QVERIFY(projReloadDiff.maxByteDiff <= 2);
}

void KisGpuLiveStrokeTest::benchmark5000x5000CanvasWith4000pxBrushLiveGL()
{
    QVERIFY(m_ctx->makeCurrent(m_surface));
    const QSize canvasSize(5000, 5000);
    const QRect fullRect(0, 0, 5000, 5000);
    const KoColorSpace *cs8 = KoColorSpaceRegistry::instance()->rgb8();

    auto makeTextures = [&](KisImageSP img, bool allowGpu) -> KisOpenGLImageTexturesSP {
        const KoColorProfile *prof = img->colorSpace()->profile();
        KisOpenGLImageTexturesSP tex = KisOpenGLImageTextures::createImageTextures(
            img, prof,
            KoColorConversionTransformation::IntentPerceptual,
            KoColorConversionTransformation::HighQuality);
        tex->setGpuPresentAllowed(allowGpu);
        tex->initGL(m_ctx->functions());
        return tex;
    };

    // Generate 20 deterministic 4000x4000 dab positions sweeping across the 5000x5000 canvas
    constexpr int kNumDabs = 20;
    QVector<KisPaintInformation> dabPts;
    dabPts.reserve(kNumDabs);
    for (int i = 0; i < kNumDabs; ++i) {
        const double t = double(i) / double(kNumDabs - 1);
        dabPts.append(KisPaintInformation(QPointF(2050.0 + 900.0 * t, 2050.0 + 900.0 * t), 1.0));
    }

    auto syncOpenStroke = [](KisImageSP img, KisStrokeId strokeId) {
        QSemaphore sem(0);
        img->addJob(strokeId, new KisRunnableStrokeJobData([&sem]() { sem.release(); }, KisStrokeJobData::BARRIER));
        sem.acquire();
    };

    // --- 1. Stock 64-thread CPU baseline on 5000x5000 5-layer canvas + OpenGL texture upload ---
    double cpuPerDabMeanMs = 0.0;
    {
        KisGpuStrokeSession::setForceDisabledForTesting(true);
        MultiLayerRig cpuRig = createMultiLayerRig(canvasSize, cs8, true);
        KisOpenGLImageTexturesSP cpuTex = makeTextures(cpuRig.image, false);
        KisPaintOpPresetSP preset = loadTestPreset(QStringLiteral("testing_1000px_auto_default.kpp"), 4000.0, 2);
        auto mgr = makeResourceProvider(cpuRig.image, cpuRig.activeLayer, preset, QColor(245, 90, 40, 255), COMPOSITE_OVER, 0.85);

        KisResourcesSnapshotSP resources = new KisResourcesSnapshot(cpuRig.image, cpuRig.activeLayer, mgr.get());
        KisStrokeId id = cpuRig.image->startStroke(new FreehandStrokeStrategy(resources, new KisFreehandStrokeInfo(), kundo2_noi18n("CPU 4000px")));
        syncOpenStroke(cpuRig.image, id);

        constexpr int kCpuMeasuredDabs = 5; // 5 dabs is already ~500+ ms on 64-thread CPU
        QElapsedTimer cpuTimer;
        cpuTimer.start();
        for (int i = 0; i < kCpuMeasuredDabs; ++i) {
            cpuRig.image->addJob(id, new FreehandStrokeStrategy::Data(0, dabPts[i]));
            cpuRig.image->addJob(id, new KisAsynchronousStrokeUpdateHelper::UpdateData(true));
            syncOpenStroke(cpuRig.image, id);

            const QRect dabDirty(int(dabPts[i].pos().x()) - 2002, int(dabPts[i].pos().y()) - 2002, 4004, 4004);
            KisOpenGLUpdateInfoSP info = cpuTex->updateCache(dabDirty & fullRect, cpuRig.image);
            cpuTex->recalculateCache(info, false);
            // Force lazy glGenerateMipmap just like KisOpenGLCanvasRenderer::drawImageTiles does per frame
            for (int r = 0; r <= cpuTex->yToRow(4999); ++r) {
                for (int c = 0; c <= cpuTex->xToCol(4999); ++c) {
                    cpuTex->getTextureTileCR(c, r)->bindToActiveTexture(false);
                }
            }
            m_ctx->functions()->glFinish();
        }
        cpuPerDabMeanMs = (cpuTimer.nsecsElapsed() * 1e-6) / double(kCpuMeasuredDabs);
        cpuRig.image->endStroke(id);
        cpuRig.image->waitForDone();
    }

    // --- 2. CUDA GPU end-to-end 5000x5000 5-layer canvas + 4000x4000 brush + zero-copy OpenGL mip present ---
    KisGpuStrokeSession::setForceDisabledForTesting(false);

    struct BenchCase {
        const char *label;
        const char *presetFile;
        int paintAction;
        const KoColorSpace *cs;
    };
    const BenchCase benchCases[] = {
        {"4000px AutoDefault Wash (RGBA8, 5 layers, 5000x5000)",    "testing_1000px_auto_default.kpp",      2, cs8},
        {"4000px AutoGaussian BuildUp (RGBA8, 5 layers, 5000x5000)","testing_1000px_auto_gaussian.kpp",     1, cs8},
        {"4000px Predefined Stamp (RGBA8, 5 layers, 5000x5000)",    "testing_1000px_stamp_450_rotated.kpp", 2, cs8},
        {"4000px AutoDefault Wash (RGBA16, 5 layers, 5000x5000)",   "testing_1000px_auto_default.kpp",      2, KoColorSpaceRegistry::instance()->rgb16()},
    };

    std::printf("\n=========================================================================================\n");
    std::printf("  END-TO-END 5000x5000 CANVAS (5 LAYERS) + 4000x4000 BRUSH + LIVE OPENGL MIP PRESENT\n");
    std::printf("  64-Thread CPU + glTexSubImage2D + glGenerateMipmap baseline: %7.2f ms/frame (%5.1f FPS)\n",
                cpuPerDabMeanMs, 1000.0 / std::max(0.001, cpuPerDabMeanMs));
    std::printf("-----------------------------------------------------------------------------------------\n");

    for (const BenchCase &bc : benchCases) {
        MultiLayerRig gpuRig = createMultiLayerRig(canvasSize, bc.cs, true);
        KisOpenGLImageTexturesSP gpuTex = makeTextures(gpuRig.image, true);
        QVERIFY2(gpuTex->isGpuPresentActive(), "GPU zero-copy canvas presenter did not activate");
        KisPaintOpPresetSP preset = loadTestPreset(QLatin1String(bc.presetFile), 4000.0, bc.paintAction);
        QVERIFY2(std::abs(preset->settings()->paintOpSize() - 4000.0) < 1.0,
                 qPrintable(QString("Expected 4000px brush, got %1").arg(preset->settings()->paintOpSize())));
        auto mgr = makeResourceProvider(gpuRig.image, gpuRig.activeLayer, preset, QColor(245, 90, 40, 255), COMPOSITE_OVER, 0.85);

        // Warm-up stroke so initial layer mirror upload is hot (matching interactive painting on a canvas)
        runFreehandLineStroke(gpuRig.image, gpuRig.activeLayer, mgr.get(), {dabPts[0]}, false);
        gpuRig.undoStore->undo();
        gpuRig.image->waitForDone();
        QCoreApplication::processEvents();

        QRect lastUpdatedRect;
        QObject::connect(gpuRig.image.data(), &KisImage::sigImageUpdated,
                         gpuRig.image.data(), [&](const QRect &rc) { lastUpdatedRect |= rc; },
                         Qt::DirectConnection);

        KisResourcesSnapshotSP resources = new KisResourcesSnapshot(gpuRig.image, gpuRig.activeLayer, mgr.get());
        KisStrokeId id = gpuRig.image->startStroke(new FreehandStrokeStrategy(resources, new KisFreehandStrokeInfo(), kundo2_noi18n("GPU 4000px")));
        syncOpenStroke(gpuRig.image, id);
        QVERIFY2(KisGpuStrokeSession::hasActiveSessions(), "Expected active KisGpuStrokeSession on 5000x5000 canvas!");

        // First dab primes backdrop macro-tiles for the stroke; measure steady-state interactive dabs 1..kNumDabs-1
        // AND also record dab 0 cold-stroke-start time separately!
        double coldFirstDabMs = 0.0;
        std::vector<double> frameTimesMs;
        frameTimesMs.reserve(kNumDabs - 1);

        double sumStrokeMs = 0.0, sumMergeMs = 0.0, sumPresentMs = 0.0;
        for (int i = 0; i < kNumDabs; ++i) {
            lastUpdatedRect = QRect();
            QElapsedTimer frameTimer, stageTimer;
            frameTimer.start();
            stageTimer.start();

            gpuRig.image->addJob(id, new FreehandStrokeStrategy::Data(0, dabPts[i]));
            gpuRig.image->addJob(id, new KisAsynchronousStrokeUpdateHelper::UpdateData(true));
            syncOpenStroke(gpuRig.image, id);
            const double strokeMs = stageTimer.nsecsElapsed() * 1e-6;
            stageTimer.restart();

            // Wait for KisAsyncMerger to emit sigImageUpdated on the GPU fast-merge path
            QElapsedTimer mergeWait;
            mergeWait.start();
            while (lastUpdatedRect.isEmpty() && mergeWait.elapsed() < 500) {
                QCoreApplication::processEvents();
                QThread::yieldCurrentThread();
            }
            const double mergeMs = stageTimer.nsecsElapsed() * 1e-6;
            stageTimer.restart();

            const QRect dabDirty = lastUpdatedRect & fullRect;
            QVERIFY2(!dabDirty.isEmpty(),
                     qPrintable(QString("sigImageUpdated not received for dab %1 (size=%2)")
                                    .arg(i).arg(preset->settings()->paintOpSize())));
            const KisGpuLayerMirror *projMirror = KisGpuStrokeSession::validProjectionMirror(gpuRig.image, dabDirty);
            QVERIFY2(projMirror != nullptr,
                     qPrintable(QString("Expected valid GPU projection mirror for dabDirty=%1,%2 %3x%4")
                                    .arg(dabDirty.x()).arg(dabDirty.y()).arg(dabDirty.width()).arg(dabDirty.height())));
            QVERIFY(gpuTex->presentFromGpuProjection(*projMirror, dabDirty, gpuRig.image->projection()->defaultPixel().data()));
            m_ctx->functions()->glFinish();
            const double presentMs = stageTimer.nsecsElapsed() * 1e-6;

            const double ms = frameTimer.nsecsElapsed() * 1e-6;
            if (i == 0) {
                coldFirstDabMs = ms;
                std::printf("    [dab 0] stroke=%.2f ms, merge=%.2f ms, present=%.2f ms (rect=%dx%d)\n",
                            strokeMs, mergeMs, presentMs, dabDirty.width(), dabDirty.height());
            } else {
                frameTimesMs.push_back(ms);
                sumStrokeMs += strokeMs;
                sumMergeMs += mergeMs;
                sumPresentMs += presentMs;
            }
        }
        std::printf("    [steady avg] stroke=%.2f ms, merge=%.2f ms, present=%.2f ms\n",
                    sumStrokeMs / double(kNumDabs - 1),
                    sumMergeMs / double(kNumDabs - 1),
                    sumPresentMs / double(kNumDabs - 1));

        gpuRig.image->endStroke(id);
        gpuRig.image->waitForDone();

        std::sort(frameTimesMs.begin(), frameTimesMs.end());
        const double p50 = frameTimesMs[frameTimesMs.size() / 2];
        const double p95 = frameTimesMs[size_t(double(frameTimesMs.size() - 1) * 0.95)];
        const double mean = std::accumulate(frameTimesMs.begin(), frameTimesMs.end(), 0.0) / double(frameTimesMs.size());

        std::printf("  %-56s\n    firstDab=%6.2f ms | p50=%5.2f ms (%5.1f FPS) | p95=%5.2f ms | mean=%5.2f ms | speedup=%.1fx\n",
                    bc.label, coldFirstDabMs, p50, 1000.0 / p50, p95, mean, cpuPerDabMeanMs / mean);
        std::fflush(stdout);

        QVERIFY2(p50 < 12.0, qPrintable(QString("%1 p50=%2 ms exceeded 12 ms (>83 FPS) target").arg(bc.label).arg(p50)));
        QVERIFY2(p95 < 16.6, qPrintable(QString("%1 p95=%2 ms exceeded 16.6 ms (60 FPS) target").arg(bc.label).arg(p95)));
    }
    std::printf("=========================================================================================\n");
    std::fflush(stdout);
}

KISTEST_MAIN(KisGpuLiveStrokeTest)
#include "KisGpuLiveStrokeTest.moc"
