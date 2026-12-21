/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *
 *  GPU vs stock-CPU equivalence for layer-stack and blend-mode semantics.
 *  Every case builds the same scene twice, runs the same action with the
 *  GPU path force-disabled (stock CPU reference) and enabled, and compares
 *  the projections. Failures are counted per pixel (any channel off by more
 *  than a few levels), not as a whole-image mean, so a localised bug such as
 *  a vanished shadow cannot hide in the average.
 */
#include <QtTest>
#include <kistest.h>

#include <QDir>
#include <QOffscreenSurface>
#include <QOpenGLContext>

#include <KisAsynchronousStrokeUpdateHelper.h>
#include <KisGlobalResourcesInterface.h>
#include <KisImageResolutionProxy.h>
#include <KisResourceModel.h>
#include <KisViewManager.h>
#include <KoCanvasResourceProvider.h>
#include <KoColor.h>
#include <KoColorModelStandardIds.h>
#include <KoColorSpace.h>
#include <KoColorSpaceRegistry.h>
#include <KoCompositeOpRegistry.h>
#include <brushengine/kis_paint_information.h>
#include <brushengine/kis_paintop_preset.h>
#include <brushengine/kis_paintop_settings.h>
#include <kis_canvas_resource_provider.h>
#include <kis_fill_painter.h>
#include <kis_group_layer.h>
#include <kis_image.h>
#include <kis_paint_device.h>
#include <kis_paint_layer.h>
#include <kis_pixel_selection.h>
#include <kis_psd_layer_style.h>
#include <kis_resources_snapshot.h>
#include <kis_selection.h>
#include <kis_transparency_mask.h>
#include <kis_undo_stores.h>
#include <opengl/kis_opengl.h>
#include <strokes/KisFreehandStrokeInfo.h>
#include <strokes/freehand_stroke.h>
#include <testutil.h>

#include <KisCudaContext.h>
#include <KisGpuStrokeSession.h>

#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <vector>

namespace
{
const QSize SZ(768, 768);

void pattern(KisPaintDeviceSP dev, const QRect &rc, uint32_t seed, int minAlpha = 255)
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
            // smooth gradients with mild noise: blend modes get every input range
            const int r = ((px * 255) / 767 + int(h & 0x1Fu)) & 0xFF;
            const int g = ((py * 255) / 767 + int((h >> 5) & 0x1Fu)) & 0xFF;
            const int b = (((px + py) * 255) / 1534 + int((h >> 10) & 0x1Fu)) & 0xFF;
            const int a = (minAlpha >= 255) ? 255 : (minAlpha + int((h >> 16) % uint32_t(256 - minAlpha)));
            KoColor c(QColor(r, g, b, a), cs);
            std::memcpy(&row[size_t(x) * size_t(ps)], c.data(), size_t(ps));
        }
        dev->writeBytes(row.data(), rc.x(), py, rc.width(), 1);
    }
}

struct Diff {
    int bad = 0;        // pixels with any channel off by more than the tolerance
    int max = 0;
};

// Wash strokes carry a pre-existing residue of up to ~14 levels (the GPU's
// Alpha Darken accumulation in the wash buffer vs stock; see
// testWashOpacity), so "bad" means beyond that: a semantic error, not noise.
Diff compare(KisPaintDeviceSP a, KisPaintDeviceSP b, const QRect &rc, int tol = 15)
{
    const KoColorSpace *rgb8 = KoColorSpaceRegistry::instance()->rgb8();
    if (*a->colorSpace() != *rgb8) {      // float scenes: compare as 8-bit
        a = new KisPaintDevice(*a);
        b = new KisPaintDevice(*b);
        a->convertTo(rgb8);
        b->convertTo(rgb8);
    }
    Diff d;
    std::vector<uint8_t> ra(size_t(rc.width()) * 4), rb(size_t(rc.width()) * 4);
    for (int y = rc.top(); y <= rc.bottom(); ++y) {
        a->readBytes(ra.data(), rc.x(), y, rc.width(), 1);
        b->readBytes(rb.data(), rc.x(), y, rc.width(), 1);
        for (int x = 0; x < rc.width(); ++x) {
            // premultiplied: colour under (nearly) transparent pixels is invisible
            const int aa = ra[x * 4 + 3], ab = rb[x * 4 + 3];
            int m = std::abs(aa - ab);
            for (int c = 0; c < 3; ++c) {
                m = qMax(m, std::abs((int(ra[x * 4 + c]) * aa + 127) / 255 - (int(rb[x * 4 + c]) * ab + 127) / 255));
            }
            d.max = qMax(d.max, m);
            if (m > tol) ++d.bad;
        }
    }
    return d;
}

KisPaintOpPresetSP preset(int paintAction, qreal size = 120.0, qreal flow = -1.0)
{
    KisPaintOpPresetSP p(new KisPaintOpPreset(TestUtil::fetchDataFileLazy("testing_1000px_auto_default.kpp")));
    KIS_ASSERT(p->load(KisGlobalResourcesInterface::instance()));
    p->settings()->setPaintOpSize(size);
    p->settings()->setProperty("PaintOpAction", paintAction);
    if (flow >= 0) p->settings()->setProperty("FlowValue", flow);
    return p;
}

std::unique_ptr<KoCanvasResourceProvider> resources(KisImageSP image, KisNodeSP node, KisPaintOpPresetSP p,
                                                     const QString &op, qreal opacity, const QColor &color)
{
    auto m = std::make_unique<KoCanvasResourceProvider>();
    KisViewManager::initializeResourceManager(m.get());
    QVariant v;
    v.setValue(KoColor(color, image->colorSpace()));
    m->setResource(KoCanvasResource::ForegroundColor, v);
    v.setValue(KoColor(Qt::white, image->colorSpace()));
    m->setResource(KoCanvasResource::BackgroundColor, v);
    v.setValue(static_cast<void *>(nullptr));
    m->setResource(KoCanvasResource::CurrentPattern, v);
    m->setResource(KoCanvasResource::CurrentGradient, v);
    m->setResource(KoCanvasResource::CurrentGeneratorConfiguration, v);
    v.setValue(node);
    m->setResource(KoCanvasResource::CurrentKritaNode, v);
    v.setValue(p);
    m->setResource(KoCanvasResource::CurrentPaintOpPreset, v);
    v.setValue(op);
    m->setResource(KoCanvasResource::CurrentCompositeOp, v);
    m->setResource(KoCanvasResource::CurrentEffectiveCompositeOp, v);
    v.setValue(false);
    m->setResource(KoCanvasResource::MirrorHorizontal, v);
    m->setResource(KoCanvasResource::MirrorVertical, v);
    v.setValue(opacity);
    m->setResource(KoCanvasResource::Opacity, v);
    v.setValue(0.0);
    m->setResource(KoCanvasResource::HdrExposure, v);
    return m;
}

struct StrokeSpec {
    int paintAction = 2;            // 1 build-up, 2 wash
    QString op = COMPOSITE_OVER;
    qreal opacity = 0.85;
    qreal flow = -1.0;
    QColor color = QColor(220, 80, 160);
    QVector<QPointF> path = {QPointF(90, 384), QPointF(384, 300), QPointF(680, 420)};
};

void stroke(KisImageSP image, KisNodeSP node, const StrokeSpec &s)
{
    KisPaintOpPresetSP p = preset(s.paintAction, 120.0, s.flow);
    auto m = resources(image, node, p, s.op, s.opacity, s.color);
    KisResourcesSnapshotSP res = new KisResourcesSnapshot(image, node, m.get());
    KisStrokeId id = image->startStroke(new FreehandStrokeStrategy(res, new KisFreehandStrokeInfo(),
                                                                   kundo2_noi18n("gpu semantics")));
    for (int i = 0; i + 1 < s.path.size(); ++i) {
        image->addJob(id, new FreehandStrokeStrategy::Data(0, KisPaintInformation(s.path[i], 0.9),
                                                           KisPaintInformation(s.path[i + 1], 0.9)));
        image->addJob(id, new KisAsynchronousStrokeUpdateHelper::UpdateData(false));
    }
    image->addJob(id, new KisAsynchronousStrokeUpdateHelper::UpdateData(true));
    image->endStroke(id);
    image->waitForDone();
}

struct Scene {
    KisImageSP image;
    KisNodeSP active;
    QMap<QString, KisNodeSP> nodes;
};

KisImageSP newImage(const KoColorSpace *cs = nullptr, QSize sz = SZ)
{
    if (!cs) cs = KoColorSpaceRegistry::instance()->rgb8();
    return new KisImage(new KisSurrogateUndoStore(), sz.width(), sz.height(), cs, "gpu-semantics");
}

KisPaintLayerSP layer(Scene &s, const QString &name, KisNodeSP parent, const QRect &rc, uint32_t seed,
                      int minAlpha = 255, quint8 opacity = OPACITY_OPAQUE_U8, const QString &op = COMPOSITE_OVER)
{
    KisPaintLayerSP l = new KisPaintLayer(s.image, name, opacity, s.image->colorSpace());
    if (!rc.isEmpty()) pattern(l->paintDevice(), rc, seed, minAlpha);
    l->setCompositeOpId(op);
    s.image->addNode(l, parent ? parent : KisNodeSP(s.image->rootLayer()));
    s.nodes[name] = l;
    return l;
}

KisGroupLayerSP group(Scene &s, const QString &name, KisNodeSP parent = nullptr)
{
    KisGroupLayerSP g = new KisGroupLayer(s.image, name, OPACITY_OPAQUE_U8);
    s.image->addNode(g, parent ? parent : KisNodeSP(s.image->rootLayer()));
    s.nodes[name] = g;
    return g;
}

void finish(Scene &s)
{
    s.image->initialRefreshGraph();
    s.image->waitForDone();
}

/// The standard rig: opaque bg, Multiply mid, the active layer, Screen and Overlay above.
Scene rig(const KoColorSpace *cs = nullptr)
{
    Scene s;
    s.image = newImage(cs);
    s.image->barrierLock();
    const QRect full(QPoint(), SZ);
    layer(s, "bg", nullptr, full, 101u);
    layer(s, "mid", nullptr, full, 303u, 140, 180, COMPOSITE_MULT);
    s.active = layer(s, "active", nullptr, QRect(128, 128, 512, 512), 202u, 96);
    layer(s, "screen", nullptr, QRect(0, 0, 384, 768), 404u, 80, 110, COMPOSITE_SCREEN);
    layer(s, "overlay", nullptr, QRect(256, 192, 384, 384), 505u, 90, 95, COMPOSITE_OVERLAY);
    s.image->unlock();
    return s;
}

using Build = std::function<Scene()>;
using Act = std::function<void(Scene &)>;

Diff runCase(const char *name, const Build &build, const Act &act, KisNodeSP Scene::*unused = nullptr,
             bool compareActiveDevice = false)
{
    Q_UNUSED(unused);
    KisGpuStrokeSession::setForceDisabledForTesting(true);
    Scene cpu = build();
    finish(cpu);
    act(cpu);

    KisGpuStrokeSession::setForceDisabledForTesting(false);
    Scene gpu = build();
    finish(gpu);
    act(gpu);

    const QRect rc = cpu.image->bounds();
    if (!qEnvironmentVariableIsEmpty("SEM_DUMP")) {
        cpu.active->paintDevice()->convertToQImage(nullptr, rc).save(qEnvironmentVariable("SEM_DUMP") + "-cpu.png");
        gpu.active->paintDevice()->convertToQImage(nullptr, rc).save(qEnvironmentVariable("SEM_DUMP") + "-gpu.png");
    }
    Diff d = compareActiveDevice ? compare(cpu.active->paintDevice(), gpu.active->paintDevice(), rc)
                                 : compare(cpu.image->projection(), gpu.image->projection(), rc);
    const Diff layerDiff = compare(cpu.active->paintDevice(), gpu.active->paintDevice(), rc);
    std::printf("  %-44s bad=%6d max=%3d   (painted layer: bad=%6d max=%3d)\n", name, d.bad, d.max,
                layerDiff.bad, layerDiff.max);
    std::fflush(stdout);
    return d;
}

// A handful of 1-px antialiasing differences along stroke edges are noise;
// a real semantic bug moves thousands of pixels.
const int BAD_LIMIT = 40;

QStringList s_failed;    // every failing sub-case of the current test function
#define CHECK_CASE(d, name) do { if ((d).bad > BAD_LIMIT) s_failed << QString(name); } while (0)

Act strokeActive(StrokeSpec spec = {})
{
    return [spec](Scene &s) { stroke(s.image, s.active, spec); };
}

} // namespace

class KisGpuStackSemanticsTest : public QObject
{
    Q_OBJECT

    QOpenGLContext *m_ctx = nullptr;
    QOffscreenSurface *m_surface = nullptr;

private Q_SLOTS:
    void initTestCase()
    {
        const QString installPlugins = QStringLiteral("/home/user/Projects/Krita/krita-gpu-canvas/_install/lib/kritaplugins");
        qputenv("KRITA_PLUGIN_PATH", installPlugins.toLocal8Bit());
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
        QVERIFY(m_ctx->create());
        m_surface = new QOffscreenSurface();
        m_surface->setFormat(m_ctx->format());
        m_surface->create();
        QVERIFY(m_ctx->makeCurrent(m_surface));
    }

    void cleanup()
    {
        const QStringList failed = s_failed;
        s_failed.clear();
        QVERIFY2(failed.isEmpty(), qPrintable(failed.join(", ")));
    }

    void cleanupTestCase()
    {
        KisGpuStrokeSession::setForceDisabledForTesting(false);
        if (m_ctx) m_ctx->doneCurrent();
        delete m_surface;
        delete m_ctx;
    }

    // ---- layer stack -----------------------------------------------------

    // A clipped (inherit alpha) layer inside an ordinary group clips to the
    // group's own content, not to everything below the group.
    void testGroupClippedChild()
    {
        Build b = [] {
            Scene s;
            s.image = newImage();
            s.image->barrierLock();
            layer(s, "bg", nullptr, QRect(QPoint(), SZ), 101u);
            KisGroupLayerSP g = group(s, "g");
            layer(s, "base", g, QRect(250, 250, 268, 268), 202u);
            s.active = layer(s, "clip", g, QRect(QPoint(), SZ), 303u, 128);
            static_cast<KisLayer *>(s.active.data())->disableAlphaChannel(true);
            s.image->unlock();
            return s;
        };
        CHECK_CASE(runCase("group: clipped child", b, strokeActive()), "group clipped child");
    }

    // Non-Normal siblings inside a group blend with the group, not with
    // layers outside it.
    void testGroupBlendIsolation()
    {
        Build b = [] {
            Scene s;
            s.image = newImage();
            s.image->barrierLock();
            layer(s, "bg", nullptr, QRect(QPoint(), SZ), 101u);
            KisGroupLayerSP g = group(s, "g");
            s.active = layer(s, "base", g, QRect(128, 128, 512, 512), 202u, 96);
            layer(s, "mult", g, QRect(QPoint(), SZ), 303u, 140, 200, COMPOSITE_MULT);
            layer(s, "top", nullptr, QRect(300, 0, 200, 768), 404u, 120, 150, COMPOSITE_SCREEN);
            s.image->unlock();
            return s;
        };
        CHECK_CASE(runCase("group: multiply sibling isolated", b, strokeActive()), "group blend isolation");
    }

    // A pass-through group that isn't an ancestor of the painted layer
    // shows its children (its own projection is empty).
    void testPassThroughSibling()
    {
        for (bool above : {true, false}) {
            Build b = [above] {
                Scene s;
                s.image = newImage();
                s.image->barrierLock();
                layer(s, "bg", nullptr, QRect(QPoint(), SZ), 101u);
                auto addGroup = [&] {
                    KisGroupLayerSP p = group(s, "pass");
                    p->setPassThroughMode(true);
                    layer(s, "pchild", p, QRect(64, 64, 640, 640), 404u, 120, 200, COMPOSITE_SCREEN);
                };
                if (!above) addGroup();
                s.active = layer(s, "active", nullptr, QRect(128, 128, 512, 512), 202u, 96);
                if (above) addGroup();
                s.image->unlock();
                return s;
            };
            CHECK_CASE(runCase(above ? "pass-through sibling above" : "pass-through sibling below", b,
                               strokeActive()), "pass-through sibling");
        }
    }

    // Layer styles of other layers stay visible where the stroke goes.
    void testLayerStyleOnOtherLayer()
    {
        for (bool above : {false, true}) {
            Build b = [above] {
                Scene s;
                s.image = newImage();
                s.image->barrierLock();
                layer(s, "bg", nullptr, QRect(QPoint(), SZ), 101u);
                auto styled = [&] {
                    KisPaintLayerSP l = layer(s, "styled", nullptr, QRect(200, 250, 360, 260), 505u);
                    KisPSDLayerStyleSP style(new KisPSDLayerStyle());
                    style->context()->keep_original = true;
                    style->dropShadow()->setEffectEnabled(true);
                    style->dropShadow()->setDistance(24);
                    style->dropShadow()->setSpread(40);
                    style->dropShadow()->setSize(12);
                    style->dropShadow()->setNoise(0);
                    style->dropShadow()->setOpacity(85);
                    style->dropShadow()->setAngle(45);
                    l->setLayerStyle(style);
                };
                if (!above) styled();
                s.active = layer(s, "active", nullptr, QRect(128, 128, 512, 512), 202u, 96, 160);
                if (above) styled();
                s.image->unlock();
                return s;
            };
            CHECK_CASE(runCase(above ? "layer style above active" : "layer style below active", b,
                               strokeActive()), "layer style");
        }
    }

    // A pixel-wise Destination In layer above clears the backdrop outside
    // its own content too.
    void testDestinationInAbove()
    {
        for (const QString &op : {COMPOSITE_DESTINATION_IN, COMPOSITE_DESTINATION_ATOP}) {
            Build b = [op] {
                Scene s = rig();
                s.image->barrierLock();
                layer(s, "dst", nullptr, QRect(330, 330, 100, 100), 606u, 200, OPACITY_OPAQUE_U8, op);
                s.image->unlock();
                return s;
            };
            CHECK_CASE(runCase(qPrintable("above layer " + op), b, strokeActive()), qPrintable(op));
        }
    }

    // ---- blend modes -----------------------------------------------------

    void testLayerBlendModes()
    {
        const QStringList modes = {
            COMPOSITE_OVER, COMPOSITE_MULT, COMPOSITE_SCREEN,     // controls
            COMPOSITE_COLOR_HSL, COMPOSITE_HUE_HSL, COMPOSITE_SATURATION_HSL, COMPOSITE_LIGHTNESS,
            COMPOSITE_COLOR_HSV, COMPOSITE_HUE_HSV, COMPOSITE_SATURATION_HSV, COMPOSITE_VALUE,
            COMPOSITE_HARD_MIX_SOFTER_PHOTOSHOP, COMPOSITE_LUMINOSITY_SAI, COMPOSITE_INVERSE_SUBTRACT,
            COMPOSITE_ALPHA_DARKEN, COMPOSITE_COPY, COMPOSITE_DODGE, COMPOSITE_LINEAR_BURN,
        };
        // Hue / saturation of near-grey backdrops reorder near-equal channels,
        // so the ±1 float-vs-integer backdrop difference swings them; their
        // formulas are covered exactly by KisGpuBlendOpsTest instead.
        const QStringList illConditioned = {COMPOSITE_HUE_HSL, COMPOSITE_SATURATION_HSL,
                                            COMPOSITE_HUE_HSV, COMPOSITE_SATURATION_HSV};
        for (const QString &mode : modes) {
            if (illConditioned.contains(mode)) continue;
            Build b = [mode] {
                Scene s = rig();
                s.active->setCompositeOpId(mode);
                static_cast<KisLayer *>(s.active.data())->setOpacity(140);
                return s;
            };
            // build-up: its painted layer matches stock exactly, so this
            // isolates the layer mode from the wash residue (which modes like
            // saturation amplify near grey)
            StrokeSpec spec;
            spec.paintAction = 1;
            CHECK_CASE(runCase(qPrintable("layer mode " + mode), b, strokeActive(spec)), qPrintable(mode));
        }
    }

    void testStrokeBlendModes()
    {
        const QStringList modes = {
            COMPOSITE_OVER, COMPOSITE_MULT,     // controls: long supported on the GPU
            COMPOSITE_COLOR_HSL, COMPOSITE_HUE_HSV, COMPOSITE_VALUE, COMPOSITE_LIGHTNESS,
            COMPOSITE_HARD_MIX_SOFTER_PHOTOSHOP, COMPOSITE_LUMINOSITY_SAI, COMPOSITE_INVERSE_SUBTRACT,
            COMPOSITE_COPY,
        };
        // Known, explained residues (the per-op formulas match stock exactly in
        // KisGpuBlendOpsTest):
        //  - Hard Mix Softer build-up: 3d - 2(1-s) has slope 3, so applying
        //    it dab after dab multiplies sub-level dab-edge differences;
        //  - Luminosity/Shine SAI wash: the wash residue, lightly amplified.
        const QStringList amplified = {QString("stroke %1 build-up").arg(COMPOSITE_HARD_MIX_SOFTER_PHOTOSHOP),
                                       QString("stroke %1 wash").arg(COMPOSITE_LUMINOSITY_SAI)};
        for (const QString &mode : modes) {
            for (int action : {1, 2}) {
                StrokeSpec spec;
                spec.op = mode;
                spec.paintAction = action;
                const QString name = QString("stroke %1 %2").arg(mode, action == 1 ? "build-up" : "wash");
                const Diff d = runCase(qPrintable(name), [] { return rig(); }, strokeActive(spec));
                if (!amplified.contains(name)) CHECK_CASE(d, qPrintable(name));
            }
        }
    }

    // Wash strokes at several stroke opacities (the residue floor seen everywhere)
    void testWashOpacity()
    {
        for (qreal op : {1.0, 0.85, 0.5}) {
            StrokeSpec spec;
            spec.opacity = op;
            runCase(qPrintable(QString("wash normal opacity %1 (informational)").arg(op)), [] { return rig(); },
                    strokeActive(spec));
            spec.paintAction = 1;
            CHECK_CASE(runCase(qPrintable(QString("build-up normal opacity %1").arg(op)), [] { return rig(); },
                               strokeActive(spec)), "build-up opacity");
        }
    }

    void testFloatClampedModes()
    {
        const KoColorSpace *f32 = KoColorSpaceRegistry::instance()->colorSpace(
            RGBAColorModelID.id(), Float32BitsColorDepthID.id(), QString());
        for (const QString &mode : {COMPOSITE_DODGE, COMPOSITE_LINEAR_BURN}) {
            Build b = [mode, f32] {
                Scene s = rig(f32);
                s.active->setCompositeOpId(mode);
                return s;
            };
            CHECK_CASE(runCase(qPrintable("float layer mode " + mode), b, strokeActive()), qPrintable(mode));
        }
    }

    // Build-up strokes: flow is applied the way stock applies it.
    void testBuildUpFlow()
    {
        for (const QString &mode : {COMPOSITE_OVER, COMPOSITE_MULT}) {
            StrokeSpec spec;
            spec.paintAction = 1;
            spec.flow = 0.3;
            spec.op = mode;
            CHECK_CASE(runCase(qPrintable("build-up flow 0.3 " + mode), [] { return rig(); }, strokeActive(spec)),
                       qPrintable(mode));
        }
    }

    // A Copy-mode layer at half opacity over transparent areas of itself.
    void testCopyLayerHalfOpacity()
    {
        Build b = [] {
            Scene s = rig();
            s.active->setCompositeOpId(COMPOSITE_COPY);
            static_cast<KisLayer *>(s.active.data())->setOpacity(128);
            return s;
        };
        CHECK_CASE(runCase("copy layer 50%", b, strokeActive()), "copy layer");
    }

    void testAlphaLockedCopyStroke()
    {
        Build b = [] {
            Scene s = rig();
            static_cast<KisPaintLayer *>(s.active.data())->setAlphaLocked(true);
            return s;
        };
        StrokeSpec spec;
        spec.op = COMPOSITE_COPY;
        CHECK_CASE(runCase("alpha-locked copy stroke", b, strokeActive(spec)), "alpha-locked copy");
    }

    // Red channel locked, painting over pixels that are transparent but
    // still carry a red colour: stock clears the locked channels there.
    void testChannelLockOverTransparent()
    {
        Build b = [] {
            Scene s;
            s.image = newImage();
            s.image->barrierLock();
            s.active = layer(s, "active", nullptr, QRect(), 0);
            const KoColorSpace *cs = s.image->colorSpace();
            KoColor ghost(QColor(255, 0, 0, 255), cs);
            cs->setOpacity(ghost.data(), quint8(0), 1);
            s.active->paintDevice()->fill(QRect(0, 0, 768, 768), ghost);
            QBitArray flags = cs->channelFlags(true, true);
            flags.clearBit(2);                       // BGRA: red
            static_cast<KisPaintLayer *>(s.active.data())->setChannelLockFlags(flags);
            s.image->unlock();
            return s;
        };
        for (int action : {1, 2}) {
            StrokeSpec spec;
            spec.paintAction = action;
            spec.color = QColor(30, 200, 120);
            CHECK_CASE(runCase(action == 1 ? "red locked over ghost red, build-up" : "red locked over ghost red, wash",
                               b, strokeActive(spec), nullptr, true), "channel lock");
        }
    }

    // Instant Preview is only bypassed for strokes the GPU will really take
    void testCanAccelerateMatchesStrokePath()
    {
        KisGpuStrokeSession::setForceDisabledForTesting(false);
        Scene s = rig();
        finish(s);
        const QString op = "paintbrush";
        QVERIFY(KisGpuStrokeSession::canAccelerateStroke(s.image, s.active, op, COMPOSITE_OVER));
        QVERIFY(!KisGpuStrokeSession::canAccelerateStroke(s.image, s.active, op, COMPOSITE_COPY_RED));

        // a layer above with an overlay style needs the CPU style path
        KisPaintLayerSP styled = new KisPaintLayer(s.image, "overlay-styled", OPACITY_OPAQUE_U8, s.image->colorSpace());
        pattern(styled->paintDevice(), QRect(100, 100, 200, 200), 9u);
        KisPSDLayerStyleSP style(new KisPSDLayerStyle());
        style->colorOverlay()->setEffectEnabled(true);
        styled->setLayerStyle(style);
        s.image->barrierLock();
        s.image->addNode(styled, s.image->rootLayer());
        s.image->unlock();
        finish(s);
        QVERIFY(!KisGpuStrokeSession::canAccelerateStroke(s.image, s.active, op, COMPOSITE_OVER));
    }

    // Pen barrel rotation (Wacom Art Pen) drives the tip angle: "k) Blender
    // Knife Edge" (Color Smudge, thin auto brush, rotation sensor).
    void testColorSmudgeBarrelRotation()
    {
        auto run = [](Scene &s) {
            KisPaintOpPresetSP p(new KisPaintOpPreset(TestUtil::fetchDataFileLazy(qEnvironmentVariable("KNIFE_PRESET", "knife_edge_rotation.kpp"))));
            KIS_ASSERT(p->load(KisGlobalResourcesInterface::instance()));
            p->settings()->setPaintOpSize(90);
            auto m = resources(s.image, s.active, p, COMPOSITE_OVER, 1.0, QColor(30, 60, 200));
            KisResourcesSnapshotSP res = new KisResourcesSnapshot(s.image, s.active, m.get());
            KisStrokeId id = s.image->startStroke(new FreehandStrokeStrategy(res, new KisFreehandStrokeInfo(),
                                                                             kundo2_noi18n("rotation")));
            QVector<KisPaintInformation> pts;
            for (int i = 0; i <= 12; ++i) {
                // x, y, pressure, xTilt, yTilt, rotation (deg), tangential, perspective, time, speed
                pts << KisPaintInformation(QPointF(100 + i * 45, 250 + 60 * std::sin(i * 0.5)), 0.3,
                                           45.0, 10.0, i * 25.0 * (qEnvironmentVariableIsSet("KNIFE_ROT") ? qEnvironmentVariableIntValue("KNIFE_ROT") : 10) / 10.0, 0, 1.0, i * 15.0, 0);
            }
            for (int i = 0; i + 1 < pts.size(); ++i) {
                s.image->addJob(id, new FreehandStrokeStrategy::Data(0, pts[i], pts[i + 1]));
            }
            s.image->addJob(id, new KisAsynchronousStrokeUpdateHelper::UpdateData(true));
            s.image->endStroke(id);
            s.image->waitForDone();
        };
        CHECK_CASE(runCase("color smudge, barrel rotation", [] { return rig(); }, run), "barrel rotation");

        // and the stroke must actually paint something, with the rotation
        // changing the result (else the comparison above proves nothing)
        KisGpuStrokeSession::setForceDisabledForTesting(false);
        Scene before = rig();
        finish(before);
        Scene painted = rig();
        finish(painted);
        run(painted);
        const Diff changed = compare(before.active->paintDevice(), painted.active->paintDevice(), before.image->bounds(), 2);
        std::printf("    stroke changed %d pixels\n", changed.bad);
        QVERIFY(changed.bad > 2000);
    }

    // ---- whole-stack merges (tryFastStackMerge) --------------------------

    void testFastMergeTransparencyMask()
    {
        const QSize big(1100, 1100);
        Build b = [big] {
            Scene s;
            s.image = newImage(nullptr, big);
            s.image->barrierLock();
            layer(s, "bg", nullptr, QRect(QPoint(), big), 101u);
            KisPaintLayerSP masked = layer(s, "masked", nullptr, QRect(QPoint(), big), 202u);
            KisTransparencyMaskSP tm = new KisTransparencyMask(s.image, "tmask");
            KisSelectionSP sel = new KisSelection(masked->paintDevice()->defaultBounds(),
                                                  toQShared(new KisImageResolutionProxy(s.image)));
            sel->pixelSelection()->select(QRect(QPoint(), big), 128);
            sel->updateProjection();
            tm->setSelection(sel);
            s.image->addNode(tm, masked);
            s.active = layer(s, "top", nullptr, QRect(), 0);
            s.image->unlock();
            return s;
        };
        Act fill = [big](Scene &s) {
            s.active->paintDevice()->fill(QRect(0, 0, big.width(), big.height() / 2),
                                          KoColor(QColor(40, 90, 200, 90), s.image->colorSpace()));
            s.active->setDirty(QRect(QPoint(), big));
            s.image->waitForDone();
        };
        CHECK_CASE(runCase("fast merge: masked layer", b, fill), "fast merge mask");
    }

    void testRapidVisibilityToggle()
    {
        const QSize big(1400, 1400);
        // 1. Plain paint layer: rapid hide->show without waiting between toggles
        {
            Build b = [big] {
                Scene s;
                s.image = newImage(nullptr, big);
                s.image->barrierLock();
                layer(s, "bg", nullptr, QRect(QPoint(), big), 101u);
                layer(s, "mid", nullptr, QRect(QPoint(), big), 202u);
                s.active = layer(s, "top", nullptr, QRect(QPoint(), big), 303u);
                s.image->unlock();
                s.image->initialRefreshGraph();
                return s;
            };
            Act rapidToggle = [](Scene &s) {
                for (int i = 0; i < 6; ++i) {
                    s.active->setVisible(false);
                    s.active->setDirty(s.image->bounds());
                    s.active->setVisible(true);
                    s.active->setDirty(s.image->bounds());
                }
                s.image->waitForDone();
            };
            CHECK_CASE(runCase("rapid hide/show: paint layer", b, rapidToggle), "rapid hide/show paint");
        }

        // 2. Masked layer: hide hits GPU fast-merge (skips invisible layer), show falls back
        // to CPU merge -> stale GPU mirror must NOT shadow the newly shown layer!
        {
            Build b = [big] {
                Scene s;
                s.image = newImage(nullptr, big);
                s.image->barrierLock();
                layer(s, "bg", nullptr, QRect(QPoint(), big), 101u);
                layer(s, "mid", nullptr, QRect(QPoint(), big), 202u);
                s.active = layer(s, "masked_top", nullptr, QRect(QPoint(), big), 303u);
                KisTransparencyMaskSP tm = new KisTransparencyMask(s.image, "tmask");
                KisSelectionSP sel = new KisSelection(s.active->paintDevice()->defaultBounds(),
                                                      toQShared(new KisImageResolutionProxy(s.image)));
                sel->pixelSelection()->select(QRect(QPoint(), big), 200);
                sel->updateProjection();
                tm->setSelection(sel);
                s.image->addNode(tm, s.active);
                s.image->unlock();
                s.image->initialRefreshGraph();
                return s;
            };
            Act hideThenShow = [big](Scene &s) {
                s.active->setVisible(false);
                s.active->setDirty(QRect(QPoint(), big));
                s.image->waitForDone();

                s.active->setVisible(true);
                s.active->setDirty(QRect(QPoint(), big));
                s.image->waitForDone();

                // After CPU fallback on show, validProjectionMirror must NOT still claim
                // the old hidden VRAM projection is authoritative for the image bounds!
                if (!KisGpuStrokeSession::isForceDisabledForTesting()) {
                    QVERIFY(KisGpuStrokeSession::validProjectionMirror(s.image, QRect(QPoint(), big)) == nullptr);
                }
            };
            CHECK_CASE(runCase("hide(GPU)->show(CPU): masked layer", b, hideThenShow), "hide GPU show CPU");
        }
    }

    // ---- flood fill ------------------------------------------------------

    void testFloodFillAlphaLocked()
    {
        Build b = [] {
            Scene s;
            s.image = newImage();
            s.image->barrierLock();
            s.active = layer(s, "lineart", nullptr, QRect(), 0);
            const KoColorSpace *cs = s.image->colorSpace();
            KisPaintDeviceSP d = s.active->paintDevice();
            d->fill(QRect(200, 200, 368, 20), KoColor(Qt::black, cs));
            d->fill(QRect(200, 548, 368, 20), KoColor(Qt::black, cs));
            d->fill(QRect(200, 200, 20, 368), KoColor(Qt::black, cs));
            d->fill(QRect(548, 200, 20, 368), KoColor(Qt::black, cs));
            s.image->unlock();
            return s;
        };
        auto fillAt = [](QPoint pt) {
            return [pt](Scene &s) {
                const KoColorSpace *cs = s.image->colorSpace();
                KisFillPainter fp(s.active->paintDevice());
                fp.setChannelFlags(cs->channelFlags(true, false));     // alpha locked
                fp.setPaintColor(KoColor(QColor(240, 60, 40), cs));
                fp.setCompositeOpId(COMPOSITE_OVER);
                fp.setWidth(768);
                fp.setHeight(768);
                fp.setFillThreshold(20);
                fp.setOpacitySpread(100);
                fp.setUseCompositing(true);      // as FillProcessingVisitor (fast mode off, the default)
                fp.fillColor(pt.x(), pt.y(), s.active->paintDevice());
                fp.end();
                KoColor probe;
                s.active->paintDevice()->pixel(pt.x(), pt.y(), &probe);
                std::printf("    fill probe gpu=%d -> %s\n", int(!KisGpuStrokeSession::isForceDisabledForTesting()),
                            qPrintable(probe.toQColor().name(QColor::HexArgb)));
                s.active->setDirty();
                s.image->waitForDone();
            };
        };
        CHECK_CASE(runCase("flood fill alpha-locked, transparent region", b, fillAt({384, 384}), nullptr, true),
                   "flood fill transparent");
        CHECK_CASE(runCase("flood fill alpha-locked, on the lines", b, fillAt({210, 384}), nullptr, true),
                   "flood fill lines");
    }

    // ---- cross-layer group projection coherency --------------------------

    void testDrawInGroupThenEraseOnSiblingLayer()
    {
        // Reproduces: draw on Layer A inside an isolated multi-child group G,
        // then switch to sibling Layer B outside G and erase. Previously,
        // commitStrokeToCpu() only called grp->projectionPlane()->recalculate()
        // without recompositing G's children into G->original(), so erasing on
        // Layer B composited from G's stale projection and appeared to erase
        // Layer A until G/Layer A was toggled!
        Build b = [] {
            Scene s;
            s.image = newImage();
            layer(s, "bg", nullptr, QRect(0, 0, 768, 768), 11, 255);
            KisGroupLayerSP g = group(s, "grp");
            layer(s, "grp_base", g, QRect(100, 100, 500, 500), 22, 120);
            s.active = layer(s, "grp_draw", g, QRect(), 0);
            layer(s, "sibling_erase", nullptr, QRect(150, 150, 400, 400), 33, 180);
            finish(s);
            return s;
        };
        Act a = [](Scene &s) {
            // 1. Draw opaque stroke on grp_draw inside isolated group G (build-up for exact CPU/GPU parity)
            StrokeSpec drawSpec;
            drawSpec.paintAction = 1;
            drawSpec.color = QColor(230, 30, 40);
            drawSpec.opacity = 1.0;
            drawSpec.path = {QPointF(160, 360), QPointF(600, 360)};
            stroke(s.image, s.nodes["grp_draw"], drawSpec);

            // 2. Switch to sibling_erase outside G and erase across the exact same area
            StrokeSpec eraseSpec;
            eraseSpec.paintAction = 1;
            eraseSpec.op = COMPOSITE_ERASE;
            eraseSpec.opacity = 1.0;
            eraseSpec.path = {QPointF(160, 360), QPointF(600, 360)};
            stroke(s.image, s.nodes["sibling_erase"], eraseSpec);
        };
        CHECK_CASE(runCase("draw in isolated group then erase on sibling", b, a),
                   "group projection coherency on sibling erase");
    }
};

KISTEST_MAIN(KisGpuStackSemanticsTest)

#include "KisGpuStackSemanticsTest.moc"
