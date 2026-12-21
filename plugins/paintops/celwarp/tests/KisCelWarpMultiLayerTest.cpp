/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <simpletest.h>
#include <QDir>
#include <QElapsedTimer>
#include <algorithm>
#include <cmath>
#include <kistest.h>

#include <KoColor.h>
#include <KoColorSpaceRegistry.h>
#include <KoCanvasResourceProvider.h>
#include <KisGlobalResourcesInterface.h>
#include <brushengine/kis_paint_information.h>
#include <brushengine/kis_paintop_preset.h>
#include <brushengine/kis_paintop_registry.h>
#include <kis_image.h>
#include <kis_paint_layer.h>
#include <kis_resources_snapshot.h>
#include <kis_undo_adapter.h>
#include <kis_undo_stores.h>
#include <stroke_testing_utils.h>
#include <strokes/KisFreehandStrokeInfo.h>
#include <strokes/freehand_stroke.h>

/// One Cel Warp stroke with two layers selected warps both, identically,
/// without new colours, and one undo puts both back.
class KisCelWarpMultiLayerTest : public QObject
{
    Q_OBJECT

    QByteArray bytes(KisPaintDeviceSP dev)
    {
        QByteArray b(128 * 128 * 4, 0);
        dev->readBytes(reinterpret_cast<quint8 *>(b.data()), QRect(0, 0, 128, 128));
        return b;
    }

    QSet<quint32> colours(const QByteArray &b)
    {
        QSet<quint32> s;
        const quint32 *p = reinterpret_cast<const quint32 *>(b.constData());
        for (int i = 0; i < b.size() / 4; ++i) s << p[i];
        return s;
    }

    void stroke(KisImageSP image, KisNodeSP current, KisNodeList selected,
                const QVector<QPointF> &path = {QPointF(40, 64), QPointF(80, 64)}, qreal diameter = 60,
                KisPaintOpSettingsSP settings = nullptr)
    {
        if (!settings) settings = KisPaintOpRegistry::instance()->createSettings(
            KoID("celwarpbrush"), KisGlobalResourcesInterface::instance());
        QVERIFY(settings);
        QVERIFY(settings->paintsSelectedLayers());
        settings->setProperty("CelWarp/diameter", diameter);
        if (qEnvironmentVariableIsSet("CELWARP_BENCH_SPACING")) {      // share of the diameter
            settings->setProperty("CelWarp/spacing", qgetenv("CELWARP_BENCH_SPACING").toDouble());
        }
        if (qEnvironmentVariableIsSet("CELWARP_BENCH_SAMPLER")) {      // Cel 0 ... Centreline 5
            settings->setProperty("CelWarp/sampler", qEnvironmentVariableIntValue("CELWARP_BENCH_SAMPLER"));
        }
        KisPaintOpPresetSP preset(new KisPaintOpPreset());
        preset->setSettings(settings);

        QScopedPointer<KoCanvasResourceProvider> manager(utils::createResourceManager(image, current, QString()));
        KisResourcesSnapshotSP resources =
            new KisResourcesSnapshot(image, current, manager.data(), nullptr, selected, preset);
        auto *strategy = new FreehandStrokeStrategy(resources, new KisFreehandStrokeInfo(), kundo2_noi18n("warp"));
        KisStrokeId id = image->startStroke(strategy);
        for (int i = 1; i < path.size(); ++i) {
            image->addJob(id, new FreehandStrokeStrategy::Data(0, KisPaintInformation(path[i - 1], 1.0),
                                                               KisPaintInformation(path[i], 1.0)));
        }
        image->endStroke(id);
        image->waitForDone();
    }

private Q_SLOTS:
    /// CELWARP_BENCH=1: one long stroke on a big canvas, 1 layer vs 6.
    void benchLayers()
    {
        if (qEnvironmentVariableIsEmpty("CELWARP_BENCH")) QSKIP("set CELWARP_BENCH=1");
        const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
        QList<int> counts {1, 6};
        if (qEnvironmentVariableIsSet("CELWARP_BENCH_LAYERS")) counts = {qEnvironmentVariableIntValue("CELWARP_BENCH_LAYERS")};
        for (int layers : counts) {
            KisImageSP image = new KisImage(new KisSurrogateUndoStore(), 2500, 2500, cs, "bench");
            KisNodeList all;
            for (int n = 0; n < layers; ++n) {
                KisPaintLayerSP l = new KisPaintLayer(image, QString("l%1").arg(n), OPACITY_OPAQUE_U8);
                image->addNode(l);
                for (int k = 0; k < 40; ++k) {      // stripes of flat colour, like cel art
                    l->paintDevice()->fill(QRect(60 * k, 0, 30, 2500),
                                           KoColor(QColor::fromHsv((k * 37 + n * 50) % 360, 200, 220), cs));
                }
                // thin diagonal lines and a fine checkerboard: detail the modes treat differently
                for (int d = 0; d < 12; ++d) {
                    for (int x = 0; x < 2500; ++x) {
                        l->paintDevice()->fill(QRect(x, (x * 7 / 10 + d * 200) % 2500, 1, 2), KoColor(Qt::black, cs));
                    }
                }
                for (int y = 1000; y < 1400; y += 4) {
                    for (int x = 600 + (y / 4) % 2 * 4; x < 1800; x += 8) {
                        l->paintDevice()->fill(QRect(x, y, 4, 4), KoColor(Qt::white, cs));
                    }
                }
                all << l;
            }
            image->waitForDone();
            QVector<QPointF> path;
            for (int i = 0; i <= 60; ++i) path << QPointF(300 + 30 * i, 1200 + 300 * std::sin(i / 6.0));
            QElapsedTimer t;
            t.start();
            stroke(image, all.first(), all, path, 120);
            // a checksum of the result: speedups must not change a pixel
            KisPaintDeviceSP dev = static_cast<KisPaintLayer *>(all.first().data())->paintDevice();
            QByteArray px(2500 * 2500 * 4, 0);
            dev->readBytes(reinterpret_cast<quint8 *>(px.data()), QRect(0, 0, 2500, 2500));
            if (qEnvironmentVariableIsSet("CELWARP_BENCH_DUMP")) {          // a PNG of the result, to eyeball
                dev->convertToQImage(nullptr, QRect(0, 0, 2500, 2500)).save(qEnvironmentVariable("CELWARP_BENCH_DUMP"));
            }
            qInfo() << layers << "layer(s):" << t.elapsed() << "ms"
                    << "checksum" << QByteArray::number(qHash(px), 16);
        }
    }


    void testOneStrokeWarpsEverySelectedLayer()
    {
        const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
        KisImageSP image = new KisImage(new KisSurrogateUndoStore(), 128, 128, cs, "multi");
        KisPaintLayerSP lines = new KisPaintLayer(image, "lines", OPACITY_OPAQUE_U8);
        KisPaintLayerSP fill = new KisPaintLayer(image, "fill", OPACITY_OPAQUE_U8);
        KisPaintLayerSP other = new KisPaintLayer(image, "not selected", OPACITY_OPAQUE_U8);
        for (KisPaintLayerSP l : {lines, fill, other}) {
            image->addNode(l);
            l->paintDevice()->fill(QRect(0, 0, 128, 128), KoColor(Qt::white, cs));
            l->paintDevice()->fill(QRect(30, 30, 20, 68), KoColor(Qt::red, cs));
            l->paintDevice()->fill(QRect(50, 30, 6, 68), KoColor(Qt::black, cs));
        }
        image->waitForDone();
        const QByteArray before = bytes(lines->paintDevice());

        stroke(image, lines, {lines, fill});

        const QByteArray warped = bytes(lines->paintDevice());
        QVERIFY2(warped != before, "the active layer was not warped");
        QCOMPARE(bytes(fill->paintDevice()), warped);           // the same warp on the other layer
        QCOMPARE(bytes(other->paintDevice()), before);           // unselected layers untouched
        QVERIFY(colours(warped).subtract(colours(before)).isEmpty());   // no new colours

        image->undoAdapter()->undoLastCommand();                 // one step undoes both
        image->waitForDone();
        QCOMPARE(bytes(lines->paintDevice()), before);
        QCOMPARE(bytes(fill->paintDevice()), before);
    }

    /// CELWARP_PRESETS=<paintoppresets dir>: every Expand / Shrink preset loads,
    /// is in its mode and warps two selected layers alike.
    void testExpandShrinkPresets()
    {
        const QString dir = qEnvironmentVariable("CELWARP_PRESETS");
        if (dir.isEmpty()) QSKIP("set CELWARP_PRESETS");
        const QStringList files = QDir(dir).entryList({"v)_Cel_Warp_Expand*.kpp", "v)_Cel_Warp_Shrink*.kpp"});
        QCOMPARE(files.size(), 12);
        const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
        QVector<QPointF> scrub;                                   // back and forth over the square
        for (int i = 0; i < 12; ++i) scrub << QPointF(i % 2 ? 70 : 58, 64);
        for (const QString &f : files) {
            const bool expand = f.contains("Expand");
            KisPaintOpPresetSP preset(new KisPaintOpPreset(dir + "/" + f));
            QVERIFY2(preset->load(KisGlobalResourcesInterface::instance()), qPrintable(f));
            QCOMPARE(preset->settings()->getInt("CelWarp/mode"), expand ? 1 : 2);
            QVERIFY(preset->name().startsWith(expand ? "v) Cel Warp Expand" : "v) Cel Warp Shrink"));

            KisImageSP image = new KisImage(new KisSurrogateUndoStore(), 128, 128, cs, "preset");
            KisPaintLayerSP a = new KisPaintLayer(image, "a", OPACITY_OPAQUE_U8);
            KisPaintLayerSP b = new KisPaintLayer(image, "b", OPACITY_OPAQUE_U8);
            for (KisPaintLayerSP l : {a, b}) {
                image->addNode(l);
                l->paintDevice()->fill(QRect(0, 0, 128, 128), KoColor(Qt::white, cs));
                l->paintDevice()->fill(QRect(54, 54, 20, 20), KoColor(Qt::red, cs));
            }
            image->waitForDone();
            const QByteArray before = bytes(a->paintDevice());
            const quint32 redPx = reinterpret_cast<const quint32 *>(before.constData())[64 * 128 + 64];
            auto red = [&](const QByteArray &px) {
                const quint32 *p = reinterpret_cast<const quint32 *>(px.constData());
                return std::count(p, p + px.size() / 4, redPx);
            };
            stroke(image, a, {a, b}, scrub, 60, preset->settings()->clone());
            const QByteArray after = bytes(a->paintDevice());
            QCOMPARE(bytes(b->paintDevice()), after);               // both layers, the same warp
            QVERIFY2(expand ? red(after) > red(before) : red(after) < red(before),
                     qPrintable(QString("%1: red %2 -> %3").arg(f).arg(red(before)).arg(red(after))));
        }
    }

    void testKnifeEdge()
    {
        const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
        auto runKnife = [&](bool canvasMirroredH, qreal stylusRotationDeg) -> QByteArray {
            KisImageSP image = new KisImage(new KisSurrogateUndoStore(), 128, 128, cs, "knife");
            KisPaintLayerSP a = new KisPaintLayer(image, "a", OPACITY_OPAQUE_U8);
            KisPaintLayerSP b = new KisPaintLayer(image, "b", OPACITY_OPAQUE_U8);
            for (KisPaintLayerSP l : {a, b}) {
                image->addNode(l);
                l->paintDevice()->fill(QRect(0, 0, 128, 128), KoColor(Qt::white, cs));
                l->paintDevice()->fill(QRect(56, 20, 16, 88), KoColor(Qt::red, cs));
            }
            image->waitForDone();
            const QByteArray before = bytes(a->paintDevice());

            KisPaintOpSettingsSP settings = KisPaintOpRegistry::instance()->createSettings(
                KoID("celwarpbrush"), KisGlobalResourcesInterface::instance());
            if (!settings) return QByteArray();
            settings->setProperty("CelWarp/mode", 6);      // Knife Edge
            settings->setProperty("CelWarp/diameter", 80.0);
            settings->setProperty("CelWarp/ratio", 0.05);
            settings->setProperty("CelWarp/amount", 0.9);
            settings->setProperty("CelWarp/spacing", 0.15);
            settings->setProperty("PressureRotation", true);
            settings->setProperty("RotationUseCurve", true);
            settings->setProperty("RotationUseSameCurve", true);
            settings->setProperty("RotationValue", 1.0);
            settings->setProperty("RotationSensor", QStringLiteral("<!DOCTYPE params><params id=\"rotation\"/>"));

            KisPaintOpPresetSP preset(new KisPaintOpPreset());
            preset->setSettings(settings);
            QScopedPointer<KoCanvasResourceProvider> manager(utils::createResourceManager(image, a, QString()));
            KisResourcesSnapshotSP res =
                new KisResourcesSnapshot(image, a, manager.data(), nullptr, {a, b}, preset);

            auto *strategy = new FreehandStrokeStrategy(res, new KisFreehandStrokeInfo(), kundo2_noi18n("knife"));
            KisStrokeId id = image->startStroke(strategy);
            KisPaintInformation p0(QPointF(64, 64), 1.0, 0.0, 0.0, stylusRotationDeg);
            KisPaintInformation p1(QPointF(84, 64), 1.0, 0.0, 0.0, stylusRotationDeg);
            p0.setCanvasMirroredH(canvasMirroredH);
            p1.setCanvasMirroredH(canvasMirroredH);
            image->addJob(id, new FreehandStrokeStrategy::Data(0, p0, p1));
            image->endStroke(id);
            image->waitForDone();

            const QByteArray after = bytes(a->paintDevice());
            if (after == before || bytes(b->paintDevice()) != after) return QByteArray();
            return after;
        };

        // 45-degree stylus rotation: normal vs horizontally mirrored view
        const QByteArray normal = runKnife(false, 45.0);
        const QByteArray mirrored = runKnife(true, 45.0);
        QVERIFY(!normal.isEmpty());
        QVERIFY(!mirrored.isEmpty());
        QVERIFY2(normal != mirrored, "Knife Edge blade rotation must respect view horizontal mirroring");

        // Verify the Blender Knife Edge preset loads if CELWARP_PRESETS is set
        const QString dir = qEnvironmentVariable("CELWARP_PRESETS");
        if (!dir.isEmpty()) {
            const QString kpp = dir + "/v)_Cel_Warp_Blender_Knife_Edge.kpp";
            if (QFile::exists(kpp)) {
                KisPaintOpPresetSP preset(new KisPaintOpPreset(kpp));
                QVERIFY2(preset->load(KisGlobalResourcesInterface::instance()), qPrintable(kpp));
                QCOMPARE(preset->settings()->getInt("CelWarp/mode"), 6);
            }
        }
    }

    /// Regression: warping Layer A alone, then selecting A + B and warping both
    /// together must not offset A vs B due to A retaining a stale warp grid.
    void testMultiLayerStaysAlignedAfterSingleLayerWarp()
    {
        const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
        KisImageSP image = new KisImage(new KisSurrogateUndoStore(), 128, 128, cs, "desync1");
        KisPaintLayerSP a = new KisPaintLayer(image, "a", OPACITY_OPAQUE_U8);
        KisPaintLayerSP b = new KisPaintLayer(image, "b", OPACITY_OPAQUE_U8);
        for (KisPaintLayerSP l : {a, b}) {
            image->addNode(l);
            l->paintDevice()->fill(QRect(0, 0, 128, 128), KoColor(Qt::white, cs));
            l->paintDevice()->fill(QRect(44, 24, 16, 80), KoColor(Qt::black, cs));
        }
        image->waitForDone();

        // Warp A alone first (populates A's session with a displaced grid)
        stroke(image, a, {a}, {QPointF(52, 64), QPointF(76, 64)}, 60);
        // Warp B separately to match A's pixels? No: reset A's pixels to match B
        // by painting a fresh copy onto B? Even cleaner: warp A in the top half,
        // keep the bottom half untouched on both A and B, then warp both together
        // across the whole vertical bar and compare a fresh untouched-bottom band,
        // OR simply copy A's warped pixels onto a brand-new layer C and warp A + C!
        KisPaintLayerSP c = new KisPaintLayer(image, "c", OPACITY_OPAQUE_U8);
        image->addNode(c);
        c->paintDevice()->makeCloneFrom(a->paintDevice(), QRect(0, 0, 128, 128));
        image->waitForDone();
        QCOMPARE(bytes(a->paintDevice()), bytes(c->paintDevice()));

        // Now A has an active warped session while C has none: warping A + C together
        // must produce identical pixels on both layers (no offset/drift).
        stroke(image, a, {a, c}, {QPointF(64, 64), QPointF(64, 90)}, 60);
        QCOMPARE(bytes(c->paintDevice()), bytes(a->paintDevice()));
    }

    /// Regression: warping A + B together, editing A with another tool (resetting A),
    /// then warping A + B together again must not leave B on a stale warp grid.
    void testMultiLayerStaysAlignedAfterExternalEditOnOneLayer()
    {
        const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
        KisImageSP image = new KisImage(new KisSurrogateUndoStore(), 128, 128, cs, "desync2");
        KisPaintLayerSP a = new KisPaintLayer(image, "a", OPACITY_OPAQUE_U8);
        KisPaintLayerSP b = new KisPaintLayer(image, "b", OPACITY_OPAQUE_U8);
        for (KisPaintLayerSP l : {a, b}) {
            image->addNode(l);
            l->paintDevice()->fill(QRect(0, 0, 128, 128), KoColor(Qt::white, cs));
            l->paintDevice()->fill(QRect(36, 20, 16, 88), KoColor(Qt::red, cs));
        }
        image->waitForDone();

        // Stroke 1: warp A + B together
        stroke(image, a, {a, b}, {QPointF(44, 64), QPointF(72, 64)}, 60);
        QCOMPARE(bytes(b->paintDevice()), bytes(a->paintDevice()));

        // External edit on A only (e.g. a brush dab in the corner of the touched area)
        a->paintDevice()->fill(QRect(20, 20, 4, 4), KoColor(Qt::blue, cs));
        image->waitForDone();

        // Stroke 2: warp A + B together again; both must deform identically everywhere
        // outside the 4x4 blue corner edit.
        stroke(image, a, {a, b}, {QPointF(64, 64), QPointF(64, 92)}, 60);

        const QByteArray pxA = bytes(a->paintDevice());
        const QByteArray pxB = bytes(b->paintDevice());
        // Compare bottom half (y >= 50), completely away from the (20,20,4,4) edit
        const int rowBytes = 128 * 4;
        QCOMPARE(pxB.mid(50 * rowBytes), pxA.mid(50 * rowBytes));
    }

    /// Regression: after undoing a multi-layer stroke where one layer was blank/flat
    /// in the warped region, the next multi-layer stroke must stay aligned.
    void testMultiLayerUndoWithSparseLayerStaysAligned()
    {
        const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
        KisImageSP image = new KisImage(new KisSurrogateUndoStore(), 128, 128, cs, "desync3");
        KisPaintLayerSP a = new KisPaintLayer(image, "a", OPACITY_OPAQUE_U8);
        KisPaintLayerSP b = new KisPaintLayer(image, "b", OPACITY_OPAQUE_U8);
        image->addNode(a);
        image->addNode(b);
        a->paintDevice()->fill(QRect(0, 0, 128, 128), KoColor(Qt::white, cs));
        a->paintDevice()->fill(QRect(24, 24, 16, 16), KoColor(Qt::black, cs));
        a->paintDevice()->fill(QRect(60, 60, 20, 20), KoColor(Qt::red, cs));
        // B is flat white at (24,24), but has the exact same red square at (60,60)
        b->paintDevice()->fill(QRect(0, 0, 128, 128), KoColor(Qt::white, cs));
        b->paintDevice()->fill(QRect(60, 60, 20, 20), KoColor(Qt::red, cs));
        image->waitForDone();

        // Stroke 1 on (60,60): warps both A and B
        stroke(image, a, {a, b}, {QPointF(70, 70), QPointF(90, 70)}, 50);
        // Stroke 2 on (24,24): warps A's black square, B is flat white there
        stroke(image, a, {a, b}, {QPointF(32, 32), QPointF(52, 32)}, 40);
        // Undo Stroke 2
        image->undoAdapter()->undoLastCommand();
        image->waitForDone();

        // Stroke 3 on (70,70): must warp A and B identically on the red square
        stroke(image, a, {a, b}, {QPointF(80, 70), QPointF(80, 96)}, 50);
        const QByteArray pxA = bytes(a->paintDevice());
        const QByteArray pxB = bytes(b->paintDevice());
        const int rowBytes = 128 * 4;
        QCOMPARE(pxB.mid(55 * rowBytes), pxA.mid(55 * rowBytes));
    }
};

KISTEST_MAIN(KisCelWarpMultiLayerTest)
#include "KisCelWarpMultiLayerTest.moc"
