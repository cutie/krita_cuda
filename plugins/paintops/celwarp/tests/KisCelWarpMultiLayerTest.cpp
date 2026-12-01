/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <simpletest.h>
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

    void stroke(KisImageSP image, KisNodeSP current, KisNodeList selected)
    {
        KisPaintOpSettingsSP settings = KisPaintOpRegistry::instance()->createSettings(
            KoID("celwarpbrush"), KisGlobalResourcesInterface::instance());
        QVERIFY(settings);
        QVERIFY(settings->paintsSelectedLayers());
        settings->setProperty("CelWarp/diameter", 60.0);
        KisPaintOpPresetSP preset(new KisPaintOpPreset());
        preset->setSettings(settings);

        QScopedPointer<KoCanvasResourceProvider> manager(utils::createResourceManager(image, current, QString()));
        KisResourcesSnapshotSP resources =
            new KisResourcesSnapshot(image, current, manager.data(), nullptr, selected, preset);
        auto *strategy = new FreehandStrokeStrategy(resources, new KisFreehandStrokeInfo(), kundo2_noi18n("warp"));
        KisStrokeId id = image->startStroke(strategy);
        KisPaintInformation a(QPointF(40, 64), 1.0), b(QPointF(80, 64), 1.0);
        image->addJob(id, new FreehandStrokeStrategy::Data(0, a, b));
        image->endStroke(id);
        image->waitForDone();
    }

private Q_SLOTS:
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
};

KISTEST_MAIN(KisCelWarpMultiLayerTest)
#include "KisCelWarpMultiLayerTest.moc"
