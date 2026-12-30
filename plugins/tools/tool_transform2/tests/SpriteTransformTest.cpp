/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <simpletest.h>
#include <testutil.h>
#include <kistest.h>

#include <KoColor.h>
#include <KoColorSpaceRegistry.h>
#include <kis_undo_stores.h>

#include <KisSpriteLayer.h>
#include <kis_image.h>
#include <kis_image_animation_interface.h>
#include <kis_keyframe_channel.h>
#include <kis_paint_layer.h>
#include <kis_selection.h>
#include <kis_undo_adapter.h>

#include "strokes/inplace_transform_stroke_strategy.h"
#include "tool_transform_args.h"
#include <KisAsynchronousStrokeUpdateHelper.h>
#include "transform_transaction_properties.h"

/// The Transform tool on a sprite layer: Animate mode keys the pose and never
/// touches the drawing; Edit Drawing mode transforms the drawing as before.
class SpriteTransformTest : public QObject
{
    Q_OBJECT

    struct Scene {
        KisImageSP image;
        KisPaintLayerSP set;
        KisSpriteLayerSP sprite;
    };

    Scene makeScene()
    {
        const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
        Scene s;
        s.image = new KisImage(new KisSurrogateUndoStore(), 128, 128, cs, "sprite transform");
        s.set = new KisPaintLayer(s.image, "set", OPACITY_OPAQUE_U8);
        s.image->addNode(s.set);
        s.set->enableAnimation();
        KisKeyframeChannel *ch = s.set->getKeyframeChannel(KisKeyframeChannel::Raster.id(), true);
        KUndo2Command parent;
        if (!ch->keyframeAt(0)) ch->addKeyframe(0, &parent);
        s.set->paintDevice()->fill(QRect(40, 40, 20, 10), KoColor(Qt::red, cs));
        s.sprite = new KisSpriteLayer(s.image, "sprite", OPACITY_OPAQUE_U8, cs);
        s.image->addNode(s.sprite);
        s.sprite->setDrawingSet(s.set);
        s.sprite->showDrawing(0, 0, nullptr);
        s.image->waitForDone();
        return s;
    }

    /// One transform stroke on `node`: move by `offset`, rotate by `degrees`.
    void runTransform(KisImageSP image, KisNodeSP node, const QPointF &offset, qreal degrees)
    {
        InplaceTransformStrokeStrategy *strategy = new InplaceTransformStrokeStrategy(
            ToolTransformArgs::FREE_TRANSFORM, "Bilinear", false, {node}, nullptr, nullptr,
            image.data(), image.data(), image->root(), false);
        ToolTransformArgs args;
        bool haveArgs = false;
        QObject ctx;
        connect(strategy, &InplaceTransformStrokeStrategy::sigTransactionGenerated, &ctx,
                [&](TransformTransactionProperties, ToolTransformArgs a, void *) { args = a; haveArgs = true; });
        KisStrokeId id = image->startStroke(strategy);
        for (int i = 0; i < 500 && !haveArgs; ++i) QTest::qWait(5);
        QVERIFY(haveArgs);
        args.setTransformedCenter(args.transformedCenter() + offset);
        // the tool continues the previous transform of this node: add to it
        args.setAZ(args.aZ() + qDegreesToRadians(degrees));
        image->addJob(id, new InplaceTransformStrokeStrategy::UpdateTransformData(
                              args, InplaceTransformStrokeStrategy::UpdateTransformData::PAINT_DEVICE));
        // a real drag lasts past the update interval; force the update as the tool's helper does
        image->addJob(id, new KisAsynchronousStrokeUpdateHelper::UpdateData(true));
        QTest::qWait(200);        // not waitForDone(): it waits for this open stroke too
        image->endStroke(id);
        image->waitForDone();
        QTest::qWait(50);
    }

    QByteArray bytes(KisPaintDeviceSP dev)
    {
        QByteArray b(128 * 128 * 4, 0);
        dev->readBytes(reinterpret_cast<quint8 *>(b.data()), QRect(0, 0, 128, 128));
        return b;
    }

private Q_SLOTS:
    void testPoseRoundTrip()
    {
        const QRect drawing(40, 40, 20, 10);
        for (const KisSpriteLayer::Pose &p : {KisSpriteLayer::Pose{5, -3, 0, 100, 100},
                                              KisSpriteLayer::Pose{0, 0, 90, 100, 100},
                                              KisSpriteLayer::Pose{12, 7, 30, 150, 80},
                                              KisSpriteLayer::Pose{0, 0, 0, -100, 100},
                                              KisSpriteLayer::Pose{3, 4, 45, -50, 200}}) {
            const KisSpriteLayer::Pose back =
                KisSpriteLayer::poseFromTransform(KisSpriteLayer::poseTransform(p, drawing), drawing);
            // the same transform (a flip may come back as an equivalent pose)
            const QTransform a = KisSpriteLayer::poseTransform(p, drawing);
            const QTransform b = KisSpriteLayer::poseTransform(back, drawing);
            for (const QPointF &q : {QPointF(40, 40), QPointF(60, 40), QPointF(40, 50), QPointF(55, 47)}) {
                QVERIFY2(QLineF(a.map(q), b.map(q)).length() < 1e-6, "pose does not round-trip");
            }
        }
        // a pure flip stays a flip, not "rotate 180 + flip"
        const KisSpriteLayer::Pose flip = KisSpriteLayer::poseFromTransform(
            KisSpriteLayer::poseTransform(KisSpriteLayer::Pose{0, 0, 0, -100, 100}, drawing), drawing);
        QCOMPARE(flip.rotation, 0.0);
        QCOMPARE(flip.scaleX, -100.0);
    }

    void testTransformToolKeysThePose()
    {
        Scene s = makeScene();
        const QByteArray drawingBefore = bytes(s.sprite->paintDevice());
        const QByteArray setBefore = bytes(s.set->paintDevice());

        runTransform(s.image, s.sprite, QPointF(10, 0), 90);

        const KisSpriteLayer::Pose p = s.sprite->poseAt(0);
        QCOMPARE(p.x, 10.0);
        QCOMPARE(p.y, 0.0);
        QCOMPARE(p.rotation, 90.0);
        QVERIFY(s.sprite->hasPoseKeyAt(0));
        // the drawing and the set are untouched
        QCOMPARE(bytes(s.sprite->paintDevice()), drawingBefore);
        QCOMPARE(bytes(s.set->paintDevice()), setBefore);
        // what is shown is the posed drawing: 10 x 20, moved right
        QCOMPARE(s.sprite->original()->exactBounds(), QRect(55, 35, 10, 20));

        // a second transform composes with the pose
        runTransform(s.image, s.sprite, QPointF(0, 5), 0);
        QCOMPARE(s.sprite->poseAt(0).y, 5.0);
        QCOMPARE(s.sprite->poseAt(0).rotation, 90.0);

        // undo walks the pose back
        s.image->undoAdapter()->undoLastCommand();
        s.image->waitForDone();
        QCOMPARE(s.sprite->poseAt(0).y, 0.0);
        s.image->undoAdapter()->undoLastCommand();
        s.image->waitForDone();
        QVERIFY(!s.sprite->hasPoseKeyAt(0));
        QVERIFY(s.sprite->poseAt(0).isIdentity());
    }

    void testEditDrawingModeTransformsTheDrawing()
    {
        Scene s = makeScene();
        s.sprite->setMode(KisSpriteLayer::EditDrawing);
        runTransform(s.image, s.sprite, QPointF(10, 0), 0);
        QVERIFY(!s.sprite->hasPoseKeyAt(0));
        // Zero-copy sprite redirects Edit Drawing transforms straight onto the drawing set
        QCOMPARE(s.set->paintDevice()->exactBounds(), QRect(50, 40, 20, 10));
        QCOMPARE(s.sprite->original()->exactBounds(), QRect(50, 40, 20, 10));
    }
};

#include "SpriteTransformTest.moc"

KISTEST_MAIN(SpriteTransformTest)
