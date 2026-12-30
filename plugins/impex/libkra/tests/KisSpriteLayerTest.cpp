/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <simpletest.h>
#include <QElapsedTimer>
#include <cstdio>
#include <KoColor.h>
#include "kis_paint_device_frames_interface.h"
#include <testutil.h>
#include <kistest.h>

#include <KisDocument.h>
#include <KisPart.h>
#include <KoColor.h>
#include <KoColorSpaceRegistry.h>
#include <KoCompositeOpRegistry.h>
#include <kis_undo_stores.h>

#include "KisSpriteLayer.h"
#include "KisSpriteDrawingMenu.h"
#include "KisXsheetTimingOps.h"
#include <QMenu>
#include <QDomDocument>
#include <QStyle>
#include "kis_group_layer.h"
#include "kis_image.h"
#include "kis_image_animation_interface.h"
#include "kis_keyframe_channel.h"
#include "kis_layer_utils.h"
#include "kis_onion_skin_compositor.h"
#include "kis_paint_layer.h"
#include "kis_raster_keyframe_channel.h"
#include "kis_scalar_keyframe_channel.h"

/// Sprite layers: per-keyframe drawings of a set, clones, live update,
/// duplication, and a .kra round trip.
class KisSpriteLayerTest : public QObject
{
    Q_OBJECT

    const KoColorSpace *cs() const { return KoColorSpaceRegistry::instance()->rgb8(); }

    void seek(KisImageSP image, int t)
    {
        image->animationInterface()->switchCurrentTimeAsync(t);
        image->waitForDone();
        QCoreApplication::processEvents();      // queued time-change handlers, as in the app
    }

    QColor colorAt(KisImageSP image, KisNodeSP node, int t, const QPoint &p)
    {
        seek(image, t);
        KoColor c;
        node->original()->pixel(p.x(), p.y(), &c);
        return c.toQColor();
    }

    int frameIdAt(KisNodeSP node, int t)
    {
        auto *ch = dynamic_cast<KisRasterKeyframeChannel *>(node->getKeyframeChannel(KisKeyframeChannel::Raster.id()));
        KisRasterKeyframeSP kf = ch ? ch->keyframeAt<KisRasterKeyframe>(t) : KisRasterKeyframeSP();
        return kf ? kf->frameID() : -1;
    }

    /// A set with two drawings: frame 0 red, frame 5 blue (a 10x10 square at 10,10).
    KisPaintLayerSP makeSet(KisImageSP image)
    {
        KisPaintLayerSP set = new KisPaintLayer(image, "set", OPACITY_OPAQUE_U8);
        image->addNode(set);
        set->enableAnimation();
        KisKeyframeChannel *ch = set->getKeyframeChannel(KisKeyframeChannel::Raster.id(), true);
        KUndo2Command parent;
        if (!ch->keyframeAt(0)) ch->addKeyframe(0, &parent);
        ch->addKeyframe(5, &parent);
        seek(image, 0);
        set->paintDevice()->fill(QRect(10, 10, 10, 10), KoColor(Qt::red, cs()));
        seek(image, 5);
        set->paintDevice()->fill(QRect(10, 10, 10, 10), KoColor(Qt::blue, cs()));
        return set;
    }

private Q_SLOTS:
    // CELWARP-style env gate: SPRITE_BENCH=1 times the live update after a
    // stroke on a set frame at the size of the user's slow file
    void benchLiveUpdate()
    {
        if (qEnvironmentVariableIsEmpty("SPRITE_BENCH")) QSKIP("set SPRITE_BENCH=1");
        QScopedPointer<KisDocument> doc(KisPart::instance()->createDocument());
        KisImageSP image = new KisImage(new KisSurrogateUndoStore(), 2267, 1851, cs(), "bench");
        doc->setCurrentImage(image);
        KisPaintLayerSP set = new KisPaintLayer(image, "set", OPACITY_OPAQUE_U8);
        image->addNode(set);
        set->enableAnimation();
        KisKeyframeChannel *ch = set->getKeyframeChannel(KisKeyframeChannel::Raster.id(), true);
        KUndo2Command parent;
        if (!ch->keyframeAt(0)) ch->addKeyframe(0, &parent);
        seek(image, 0);
        // a busy drawing: noise over most of the canvas
        {
            QImage art(2000, 1600, QImage::Format_ARGB32);
            for (int y = 0; y < art.height(); ++y) {
                QRgb *row = reinterpret_cast<QRgb *>(art.scanLine(y));
                for (int x = 0; x < art.width(); ++x) row[x] = qRgba((x * 7) & 255, (y * 13) & 255, (x ^ y) & 255, 255);
            }
            set->paintDevice()->convertFromQImage(art, nullptr, 100, 100);
        }
        KisSpriteLayerSP sprite = new KisSpriteLayer(image, "sprite", OPACITY_OPAQUE_U8, cs());
        image->addNode(sprite);
        sprite->setDrawingSet(set);
        for (int t : {0, 4, 8, 12}) sprite->showDrawing(t, 0, nullptr);
        image->waitForDone();
        sprite->syncChanged();          // baseline: seen
        image->waitForDone();

        QElapsedTimer timer;
        for (int round = 0; round < 3; ++round) {
            set->paintDevice()->fill(QRect(500 + round * 40, 500, 60, 60), KoColor(Qt::black, cs()));  // a "stroke"
            timer.start();
            KisPaintDeviceSP px = sprite->drawingPixels(0);
            const qint64 tRead = timer.nsecsElapsed();
            auto *sch = dynamic_cast<KisRasterKeyframeChannel *>(sprite->getKeyframeChannel(KisKeyframeChannel::Raster.id()));
            const int fid = sch->keyframeAt<KisRasterKeyframe>(0)->frameID();
            timer.start();
            sprite->paintDevice()->framesInterface()->uploadFrame(fid, px);
            const qint64 tUpload = timer.nsecsElapsed();
            timer.start();
            sprite->setDirty();
            image->waitForDone();
            const qint64 tDirty = timer.nsecsElapsed();
            timer.start();
            sprite->invalidateTimes({0});
            const qint64 tInval = timer.nsecsElapsed();
            timer.start();
            set->paintDevice()->fill(QRect(500 + round * 40, 600, 60, 60), KoColor(Qt::black, cs()));
            sprite->syncChanged();
            const qint64 tSync = timer.nsecsElapsed();
            image->waitForDone();
            const qint64 tSyncAll = timer.nsecsElapsed();
            std::printf("    read %.1f ms  upload %.1f ms  setDirty+render %.1f ms  invalidate %.1f ms | "
                        "syncChanged %.1f ms (+render %.1f ms)\n",
                        tRead / 1e6, tUpload / 1e6, tDirty / 1e6, tInval / 1e6, tSync / 1e6, tSyncAll / 1e6);
        }
        std::fflush(stdout);
    }

    void testPoseModesSkins()
    {
        QScopedPointer<KisDocument> doc(KisPart::instance()->createDocument());
        KisImageSP image = new KisImage(new KisSurrogateUndoStore(), 64, 64, cs(), "pose");
        doc->setCurrentImage(image);
        KisPaintLayerSP set = makeSet(image);        // drawing 0 red, 5 blue: 10x10 at (10,10)
        // an asymmetric mark so flips and turns are visible: green pixel at the top-left corner
        seek(image, 0);
        set->paintDevice()->fill(QRect(10, 10, 1, 1), KoColor(Qt::green, cs()));

        KisSpriteLayerSP sprite = new KisSpriteLayer(image, "sprite", OPACITY_OPAQUE_U8, cs());
        image->addNode(sprite);
        sprite->setDrawingSet(set);
        sprite->showDrawing(0, 0, nullptr);
        image->waitForDone();
        auto at = [&](int t, int x, int y) {
            seek(image, t);
            KoColor c;
            sprite->original()->pixel(x, y, &c);
            return c.toQColor();
        };

        // no pose: the drawing as it is
        QCOMPARE(at(0, 10, 10), QColor(Qt::green));
        QCOMPARE(at(0, 19, 19), QColor(Qt::red));

        // move +7, +3: exact, the drawing itself untouched
        KisSpriteLayer::Pose p;
        p.x = 7; p.y = 3;
        sprite->setPose(0, p, nullptr);
        QCOMPARE(at(0, 17, 13), QColor(Qt::green));
        QCOMPARE(at(0, 26, 22), QColor(Qt::red));
        QCOMPARE(at(0, 10, 10).alpha(), 0);
        KoColor raw;
        set->paintDevice()->pixel(10, 10, &raw);
        QCOMPARE(raw.toQColor(), QColor(Qt::green));             // the original drawing is untouched

        // flip horizontally (crisp): the corner mark moves to the right edge, exact
        p = KisSpriteLayer::Pose();
        p.scaleX = -100;
        sprite->setPose(0, p, nullptr);
        QCOMPARE(at(0, 19, 10), QColor(Qt::green));
        QCOMPARE(at(0, 10, 10), QColor(Qt::red));

        // quarter turn (crisp): still only the drawing's two colours, exact square
        p = KisSpriteLayer::Pose();
        p.rotation = 90;
        sprite->setPose(0, p, nullptr);
        seek(image, 0);
        QCOMPARE(sprite->original()->exactBounds().size(), QSize(10, 10));
        QSet<QRgb> colours;
        {
            const QImage img = sprite->original()->convertToQImage(nullptr, 0, 0, 64, 64);
            for (int y = 0; y < 64; ++y) for (int x = 0; x < 64; ++x) {
                if (qAlpha(img.pixel(x, y))) colours.insert(img.pixel(x, y));
            }
        }
        QCOMPARE(colours.size(), 2);                              // red + green, nothing invented

        // smooth sampling at 30 degrees blends (new colours), crisp does not
        p.rotation = 30;
        sprite->setPose(0, p, nullptr);
        auto colourCount = [&]() {
            seek(image, 0);
            QSet<QRgb> cs2;
            const QImage img = sprite->original()->convertToQImage(nullptr, 0, 0, 64, 64);
            for (int y = 0; y < 64; ++y) for (int x = 0; x < 64; ++x) {
                if (qAlpha(img.pixel(x, y))) cs2.insert(img.pixel(x, y));     // any visible pixel
            }
            return cs2.size();
        };
        const int crispColours = colourCount();
        sprite->setSampling(KisSpriteLayer::Smooth);
        const int smoothColours = colourCount();
        QVERIFY(crispColours <= 2);
        QVERIFY(smoothColours > 2);
        sprite->setSampling(KisSpriteLayer::Crisp);

        // tween: linear from x=0 at frame 0 to x=10 at frame 10 -> x=5 at frame 5
        sprite->clearPoseKeys(0, nullptr);
        sprite->setPoseValue(KisKeyframeChannel::PositionX.id(), 0, 0, nullptr);
        sprite->setPoseValue(KisKeyframeChannel::PositionX.id(), 10, 10, nullptr);
        auto *px = dynamic_cast<KisScalarKeyframeChannel *>(sprite->getKeyframeChannel(KisKeyframeChannel::PositionX.id()));
        px->keyframeAt<KisScalarKeyframe>(0)->setInterpolationMode(KisScalarKeyframe::Linear);
        QCOMPARE(sprite->poseAt(5).x, 5.0);
        QCOMPARE(at(5, 15, 10), QColor(Qt::green));
        // hold (default) on a second channel
        sprite->setPoseValue(KisKeyframeChannel::PositionY.id(), 0, 0, nullptr);
        sprite->setPoseValue(KisKeyframeChannel::PositionY.id(), 10, 4, nullptr);
        QCOMPARE(sprite->poseAt(5).y, 0.0);

        // Edit Drawing mode: shown unposed
        sprite->setMode(KisSpriteLayer::EditDrawing);
        QCOMPARE(at(5, 10, 10), QColor(Qt::green));
        sprite->setMode(KisSpriteLayer::Animate);

        // the Move tool path (setX) keys the position, the drawing does not move
        seek(image, 5);
        const int x0 = sprite->x();
        sprite->setX(x0 + 3);
        QCOMPARE(sprite->x(), x0 + 3);
        QCOMPARE(sprite->paintDevice()->x(), 0);
        QVERIFY(sprite->hasPoseKeyAt(5));

        // duplicate keeps the pose
        KisSpriteLayerSP copy = qobject_cast<KisSpriteLayer *>(sprite->clone().data());
        QCOMPARE(copy->poseAt(10).x, 10.0);
        QCOMPARE(copy->sampling(), KisSpriteLayer::Crisp);

        // skins: a second set whose drawings are named like the first's, in another order
        KisSpriteLayer::setDrawingName(image, set->uuid().toString(), 0, "A");
        KisSpriteLayer::setDrawingName(image, set->uuid().toString(), 5, "O");
        KisPaintLayerSP night = new KisPaintLayer(image, "night", OPACITY_OPAQUE_U8);
        image->addNode(night);
        night->enableAnimation();
        KisKeyframeChannel *nch = night->getKeyframeChannel(KisKeyframeChannel::Raster.id(), true);
        KUndo2Command parent;
        if (!nch->keyframeAt(0)) nch->addKeyframe(0, &parent);
        nch->addKeyframe(3, &parent);
        seek(image, 0);
        night->paintDevice()->fill(QRect(10, 10, 10, 10), KoColor(Qt::darkBlue, cs()));   // "O" at frame 0
        seek(image, 3);
        night->paintDevice()->fill(QRect(10, 10, 10, 10), KoColor(Qt::darkRed, cs()));    // "A" at frame 3
        KisSpriteLayer::setDrawingName(image, night->uuid().toString(), 0, "O");
        KisSpriteLayer::setDrawingName(image, night->uuid().toString(), 3, "A");
        sprite->showDrawing(20, 5, nullptr);         // frame 20 shows "O"
        sprite->switchDrawingSet(night);
        QCOMPARE(sprite->drawingAt(0), 3);           // "A" -> night's "A"
        QCOMPARE(sprite->drawingAt(20), 0);          // "O" -> night's "O"
        sprite->clearPoseKeys(0, nullptr);
        for (int t : {5, 10}) sprite->clearPoseKeys(t, nullptr);
        seek(image, 20);
        KoColor c;
        sprite->original()->pixel(15, 15, &c);
        QCOMPARE(c.toQColor(), QColor(Qt::darkBlue));

        // .kra: pose channels, mode and sampling survive
        sprite->setPoseValue(KisKeyframeChannel::RotationZ.id(), 0, 90, nullptr);
        sprite->setSampling(KisSpriteLayer::Smooth);
        doc->exportDocumentSync("sprite_pose.kra", doc->mimeType());
        QScopedPointer<KisDocument> doc2(KisPart::instance()->createDocument());
        QVERIFY(doc2->loadNativeFormat("sprite_pose.kra"));
        KisSpriteLayerSP s2 = qobject_cast<KisSpriteLayer *>(
            KisLayerUtils::findNodeByName(doc2->image()->root(), "sprite").data());
        QVERIFY(s2);
        QCOMPARE(s2->poseAt(0).rotation, 90.0);
        QCOMPARE(s2->sampling(), KisSpriteLayer::Smooth);
        QCOMPARE(s2->paintDevice()->x(), 0);         // the saved offset is the drawing's, not the pose
    }

    /// The update walker asks for the layer's bounds on the GUI thread: that
    /// must be the posed bounds, and must not render the pose to find them.
    void testPosedBoundsDoNotRender()
    {
        QScopedPointer<KisDocument> doc(KisPart::instance()->createDocument());
        KisImageSP image = new KisImage(new KisSurrogateUndoStore(), 64, 64, cs(), "bounds");
        doc->setCurrentImage(image);
        KisPaintLayerSP set = makeSet(image);
        seek(image, 0);
        KisSpriteLayerSP sprite = new KisSpriteLayer(image, "sprite", OPACITY_OPAQUE_U8, cs());
        image->addNode(sprite);
        sprite->setDrawingSet(set);
        sprite->showDrawing(0, 0, nullptr);
        image->waitForDone();
        set->paintDevice()->fill(QRect(10, 10, 20, 6), KoColor(Qt::red, cs()));

        KisSpriteLayer::Pose p;
        p.x = 5; p.y = -2; p.rotation = 90;
        sprite->setPose(0, p, nullptr);
        sprite->m_posed = nullptr;                    // drop any render the edit made
        sprite->m_posedKey = {};
        const QRect cheap = sprite->amortizedProjectionRectForCleanupInChangePass();
        QVERIFY(!sprite->m_posed);                    // no render happened
        QCOMPARE(cheap, sprite->original()->exactBounds());
    }

    /// A wash stroke on a flipped sprite lands where you painted it: the
    /// merge carries it back through the pose into the drawing.
    void testPaintThroughPose()
    {
        QScopedPointer<KisDocument> doc(KisPart::instance()->createDocument());
        KisImageSP image = new KisImage(new KisSurrogateUndoStore(), 64, 64, cs(), "paint through");
        doc->setCurrentImage(image);
        KisPaintLayerSP set = makeSet(image);            // drawing 0: red 10x10 at (10,10)
        seek(image, 0);
        KisSpriteLayerSP sprite = new KisSpriteLayer(image, "sprite", OPACITY_OPAQUE_U8, cs());
        image->addNode(sprite);
        sprite->setDrawingSet(set);
        sprite->showDrawing(0, 0, nullptr);
        image->waitForDone();
        QVERIFY(!sprite->supportsNonIndirectPainting());  // zero-copy linked sprite merges directly into set

        KisSpriteLayer::Pose flip;
        flip.scaleX = -100;
        sprite->setPose(0, flip, nullptr);
        QVERIFY(sprite->isPosed());
        QVERIFY(!sprite->supportsNonIndirectPainting());  // posed: wash mode only

        // a blue dab at canvas (18, 12): the flipped sprite shows drawing pixel (11, 12) there
        KisPaintDeviceSP stroke = sprite->paintDevice()->createCompositionSourceDevice();
        stroke->fill(QRect(18, 12, 1, 1), KoColor(Qt::blue, cs()));
        sprite->setTemporaryTarget(stroke);
        sprite->setTemporaryCompositeOp(COMPOSITE_OVER);
        sprite->setTemporaryOpacity(OPACITY_OPAQUE_F);
        sprite->mergeToLayer(sprite, nullptr, kundo2_noi18n("stroke"), -1);
        image->waitForDone();

        KoColor c;
        set->paintDevice()->pixel(11, 12, &c);
        QCOMPARE(c.toQColor(), QColor(Qt::blue));          // written directly into the drawing set, mirrored back!
        set->paintDevice()->pixel(18, 12, &c);
        QCOMPARE(c.toQColor(), QColor(Qt::red));           // not where the unposed drawing is
        sprite->original()->pixel(18, 12, &c);
        QCOMPARE(c.toQColor(), QColor(Qt::blue));          // and shown where it was painted

        // a dab outside the drawing grows its bounds: the fixed pivot keeps the sprite in place
        QCOMPARE(sprite->pivot(), QPointF(15, 15));
        KisPaintDeviceSP outside = sprite->paintDevice()->createCompositionSourceDevice();
        outside->fill(QRect(5, 12, 1, 1), KoColor(Qt::blue, cs()));   // drawing pixel (24, 12)
        sprite->setTemporaryTarget(outside);
        sprite->setTemporaryCompositeOp(COMPOSITE_OVER);
        sprite->setTemporaryOpacity(OPACITY_OPAQUE_F);
        sprite->mergeToLayer(sprite, nullptr, kundo2_noi18n("stroke"), -1);
        image->waitForDone();
        QCOMPARE(set->paintDevice()->exactBounds(), QRect(10, 10, 15, 10));
        QCOMPARE(sprite->pivot(), QPointF(15, 15));
        sprite->original()->pixel(18, 12, &c);
        QCOMPARE(c.toQColor(), QColor(Qt::blue));          // the first dab has not moved
        sprite->original()->pixel(5, 12, &c);
        QCOMPARE(c.toQColor(), QColor(Qt::blue));          // the second shows where it was painted

        // the pivot is saved and loaded with the sprite
        QDomDocument dom;
        QDomElement el = dom.createElement("layer");
        sprite->saveSpriteAttributes(el);
        QCOMPARE(el.attribute("sprite-pivot"), QString("15,15"));
        KisSpriteLayerSP loaded = new KisSpriteLayer(image, "loaded", OPACITY_OPAQUE_U8, cs());
        loaded->loadSpriteAttributes(el);
        QCOMPARE(loaded->pivot(), QPointF(15, 15));

        // moving the pivot re-mirrors the flip around it; undo puts it back
        KUndo2Command move;
        sprite->setPivot(QPointF(20, 15), &move);
        image->waitForDone();
        QCOMPARE(sprite->pivot(), QPointF(20, 15));
        sprite->original()->pixel(28, 12, &c);
        QCOMPARE(c.toQColor(), QColor(Qt::blue));          // drawing pixel 11 mirrored around x = 20
        move.undo();
        image->waitForDone();
        QCOMPARE(sprite->pivot(), QPointF(15, 15));
        sprite->original()->pixel(18, 12, &c);
        QCOMPARE(c.toQColor(), QColor(Qt::blue));

        sprite->setMode(KisSpriteLayer::EditDrawing);
        QVERIFY(!sprite->isPosed());
    }

    void testInstancesShareDrawingsNotPoses()
    {
        QScopedPointer<KisDocument> doc(KisPart::instance()->createDocument());
        KisImageSP image = new KisImage(new KisSurrogateUndoStore(), 64, 64, cs(), "instances");
        doc->setCurrentImage(image);
        KisPaintLayerSP set = makeSet(image);
        seek(image, 0);
        set->paintDevice()->fill(QRect(10, 10, 1, 1), KoColor(Qt::green, cs()));   // marks the left edge

        KisSpriteLayerSP a = new KisSpriteLayer(image, "sprite", OPACITY_OPAQUE_U8, cs());
        image->addNode(a);
        a->setDrawingSet(set);
        a->showDrawing(0, 0, nullptr);
        image->waitForDone();

        // a second instance (what Add Instance makes), flipped
        KisSpriteLayerSP b = qobject_cast<KisSpriteLayer *>(a->clone().data());
        b->setName("sprite 2");
        image->addNode(b);
        image->waitForDone();
        KisSpriteLayer::Pose flip;
        flip.scaleX = -100;
        b->setPose(0, flip, nullptr);

        auto px = [&](KisSpriteLayerSP l, int x, int y) {
            seek(image, 0);
            KoColor c;
            l->original()->pixel(x, y, &c);
            return c.toQColor();
        };
        QCOMPARE(px(a, 10, 10), QColor(Qt::green));      // a: as drawn
        QCOMPARE(px(b, 19, 10), QColor(Qt::green));      // b: mirrored
        QVERIFY(a->poseAt(0).isIdentity());

        // edit the drawing through b (Edit Drawing): merges directly into set, so a and b follow!
        b->setMode(KisSpriteLayer::EditDrawing);
        seek(image, 0);
        KisPaintDeviceSP editDab = b->paintDevice()->createCompositionSourceDevice();
        editDab->fill(QRect(12, 12, 2, 2), KoColor(Qt::yellow, cs()));
        b->setTemporaryTarget(editDab);
        b->setTemporaryCompositeOp(COMPOSITE_OVER);
        b->setTemporaryOpacity(OPACITY_OPAQUE_F);
        b->mergeToLayer(b, nullptr, kundo2_noi18n("edit"), -1);
        image->waitForDone();
        b->setMode(KisSpriteLayer::Animate);
        QCOMPARE(px(a, 12, 12), QColor(Qt::yellow));
        QCOMPARE(px(b, 17, 12), QColor(Qt::yellow));     // mirrored position
    }

    void testShowLiveCopyRoundTrip()
    {
        QScopedPointer<KisDocument> doc(KisPart::instance()->createDocument());
        KisImageSP image = new KisImage(new KisSurrogateUndoStore(), 64, 64, cs(), "sprites");
        doc->setCurrentImage(image);
        KisPaintLayerSP set = makeSet(image);

        KisSpriteLayerSP sprite = new KisSpriteLayer(image, "sprite", OPACITY_OPAQUE_U8, cs());
        image->addNode(sprite);
        sprite->setDrawingSet(set);
        QCOMPARE(sprite->drawings(), QList<int>({0, 5}));

        sprite->showDrawing(0, 0, nullptr);
        sprite->showDrawing(3, 5, nullptr);
        sprite->showDrawing(7, 0, nullptr);

        // which drawing shows when
        QCOMPARE(sprite->drawingAt(0), 0);
        QCOMPARE(sprite->drawingAt(2), 0);
        QCOMPARE(sprite->drawingAt(3), 5);
        QCOMPARE(sprite->drawingAt(6), 5);
        QCOMPARE(sprite->drawingAt(9), 0);
        // the same drawing twice is one cloned frame
        QCOMPARE(frameIdAt(sprite, 7), frameIdAt(sprite, 0));
        QVERIFY(frameIdAt(sprite, 3) != frameIdAt(sprite, 0));

        const QPoint p(15, 15);
        QCOMPARE(colorAt(image, sprite, 1, p), QColor(Qt::red));
        QCOMPARE(colorAt(image, sprite, 4, p), QColor(Qt::blue));
        QCOMPARE(colorAt(image, sprite, 8, p), QColor(Qt::red));

        // replacing a keyframe's drawing
        sprite->showDrawing(3, 0, nullptr);
        QCOMPARE(sprite->drawingAt(4), 0);
        QCOMPARE(colorAt(image, sprite, 4, p), QColor(Qt::red));
        sprite->showDrawing(3, 5, nullptr);

        // live: edit drawing 0 in the set, every keyframe showing it follows
        seek(image, 0);
        set->paintDevice()->fill(QRect(10, 10, 10, 10), KoColor(Qt::green, cs()));
        Q_EMIT image->sigImageModified();
        QTest::qWait(300);
        image->waitForDone();
        QCOMPARE(colorAt(image, sprite, 1, p), QColor(Qt::green));
        QCOMPARE(colorAt(image, sprite, 8, p), QColor(Qt::green));
        QCOMPARE(colorAt(image, sprite, 4, p), QColor(Qt::blue));       // drawing 5 untouched

        // painting on the sprite itself writes directly into the set's drawing with atomic undo,
        // and every keyframe showing that drawing follows immediately!
        {
            seek(image, 8);                                  // sprite shows drawing 0 here (clone of frame 0)
            KUndo2Command strokeUndo;
            KisPaintDeviceSP dab = sprite->paintDevice()->createCompositionSourceDevice();
            dab->fill(QRect(10, 10, 4, 4), KoColor(Qt::magenta, cs()));
            sprite->setTemporaryTarget(dab);
            sprite->setTemporaryCompositeOp(COMPOSITE_OVER);
            sprite->setTemporaryOpacity(OPACITY_OPAQUE_F);
            sprite->mergeToLayer(sprite, &strokeUndo, kundo2_noi18n("paint sprite"), -1);
            image->waitForDone();
            const QPoint q(11, 11);
            QCOMPARE(colorAt(image, set, 0, q), QColor(Qt::magenta));      // the set's drawing 0
            QCOMPARE(colorAt(image, sprite, 1, q), QColor(Qt::magenta));   // the other keyframe showing it
            QCOMPARE(colorAt(image, set, 5, q), QColor(Qt::blue));         // drawing 5 untouched
            QCOMPARE(colorAt(image, sprite, 4, q), QColor(Qt::blue));
            // atomic undo reverts the set AND every sprite exposure!
            strokeUndo.undo();
            image->waitForDone();
            QCOMPARE(colorAt(image, set, 0, q), QColor(Qt::green));
            QCOMPARE(colorAt(image, sprite, 8, q), QColor(Qt::green));
            // and a set edit afterwards still flows live with zero copies
            seek(image, 0);
            set->paintDevice()->fill(QRect(10, 10, 4, 4), KoColor(Qt::cyan, cs()));
            sprite->syncChanged();
            image->waitForDone();
            QCOMPARE(colorAt(image, sprite, 8, q), QColor(Qt::cyan));
            set->paintDevice()->fill(QRect(10, 10, 4, 4), KoColor(Qt::green, cs()));
            sprite->syncChanged();
        }

        // duplicating the layer keeps the link
        KisSpriteLayerSP copy = qobject_cast<KisSpriteLayer *>(sprite->clone().data());
        QVERIFY(copy);
        image->addNode(copy);
        QCOMPARE(copy->drawingAt(4), 5);
        QCOMPARE(copy->drawingAt(8), 0);
        QCOMPARE(copy->drawingSet(), KisNodeSP(set));
        image->removeNode(copy);

        // no drawing: blank from frame 9 on, survives the round trip below
        sprite->showDrawing(9, KisSpriteLayer::NoDrawing, nullptr);
        QCOMPARE(sprite->drawingAt(10), int(KisSpriteLayer::NoDrawing));
        QCOMPARE(colorAt(image, sprite, 10, p).alpha(), 0);
        QCOMPARE(colorAt(image, sprite, 8, p), QColor(Qt::green));

        // names and thumbnails
        KisSpriteLayer::setDrawingName(image, sprite->drawingSetUuid(), 5, "O");
        QCOMPARE(KisSpriteLayer::drawingName(image, sprite->drawingSetUuid(), 5), QString("O"));
        QCOMPARE(KisSpriteLayer::drawingName(image, sprite->drawingSetUuid(), 0), QString());
        const QImage thumb = sprite->drawingThumbnail(5, 48);
        QCOMPARE(thumb.size(), QSize(48, 48));        // a 10 px drawing fills the icon
        QVERIFY(qAlpha(thumb.pixel(24, 24)) > 0);

        // copying the image (what playback's render clones do) keeps it alive
        // and the copy's sprite layer still finds its set
        {
            KisImageSP clone = image->clone(true);
            QVERIFY(clone);
            KisSpriteLayerSP cloned = qobject_cast<KisSpriteLayer *>(
                KisLayerUtils::findNodeByName(clone->root(), "sprite").data());
            QVERIFY(cloned);
            QCOMPARE(cloned->drawingSet(), KisLayerUtils::findNodeByName(clone->root(), "set"));
            QCOMPARE(cloned->drawingAt(4), 5);
        }

        // the drawing menu shows big previews (like File > Open Recent), also
        // as a submenu the way the layer docker builds it
        {
            // as in Krita (main.cc): menu icons are hidden app-wide
            QCoreApplication::setAttribute(Qt::AA_DontShowIconsInMenus, true);
            QMenu parentMenu;
            QMenu *sub = parentMenu.addMenu("Show Drawing");
            KisSpriteDrawingMenu::populate(sub, sprite, image, 4);
            QCOMPARE(sub->style()->pixelMetric(QStyle::PM_SmallIconSize, nullptr, sub), 64);
            QVERIFY(sub->actions().size() >= 4);       // No Drawing, separator, 2 drawings, ...
            int shownPreviews = 0;
            for (QAction *a : sub->actions()) {
                shownPreviews += !a->icon().isNull() && a->isIconVisibleInMenu();
            }
            QCOMPARE(shownPreviews, 2);
            if (!qEnvironmentVariableIsEmpty("SPRITE_MENU_DUMP")) {
                sub->adjustSize();
                sub->grab().save(qEnvironmentVariable("SPRITE_MENU_DUMP"));
            }
        }

        // .kra round trip: a sprite layer again, same link, same pixels
        doc->exportDocumentSync("sprite_roundtrip.kra", doc->mimeType());
        QScopedPointer<KisDocument> doc2(KisPart::instance()->createDocument());
        QVERIFY(doc2->loadNativeFormat("sprite_roundtrip.kra"));
        KisImageSP image2 = doc2->image();
        KisNodeSP loaded = KisLayerUtils::findNodeByName(image2->root(), "sprite");
        KisNodeSP loadedSet = KisLayerUtils::findNodeByName(image2->root(), "set");
        KisSpriteLayerSP sprite2 = qobject_cast<KisSpriteLayer *>(loaded.data());
        QVERIFY(sprite2);
        QCOMPARE(sprite2->drawingSet(), loadedSet);
        QCOMPARE(sprite2->drawingAt(1), 0);
        QCOMPARE(sprite2->drawingAt(4), 5);
        QCOMPARE(sprite2->drawingAt(8), 0);
        QCOMPARE(frameIdAt(sprite2, 7), frameIdAt(sprite2, 0));
        QCOMPARE(colorAt(image2, sprite2, 4, p), QColor(Qt::blue));
        QCOMPARE(colorAt(image2, sprite2, 8, p), QColor(Qt::green));
        QCOMPARE(KisSpriteLayer::drawingName(image2, sprite2->drawingSetUuid(), 5), QString("O"));
        QCOMPARE(sprite2->drawingAt(10), int(KisSpriteLayer::NoDrawing));
        QCOMPARE(colorAt(image2, sprite2, 10, p).alpha(), 0);

        // and it still follows its set after loading
        seek(image2, 5);
        loadedSet->paintDevice()->fill(QRect(10, 10, 10, 10), KoColor(Qt::yellow, cs()));
        Q_EMIT image2->sigImageModified();
        QTest::qWait(300);
        image2->waitForDone();
        QCOMPARE(colorAt(image2, sprite2, 4, p), QColor(Qt::yellow));
    }

    void testPhase1And2And3Features()
    {
        QScopedPointer<KisDocument> doc(KisPart::instance()->createDocument());
        KisImageSP image = new KisImage(new KisSurrogateUndoStore(), 64, 64, cs(), "phase123");
        doc->setCurrentImage(image);
        KisPaintLayerSP set = makeSet(image); // frame 0 red, frame 5 blue at (10,10,10,10)

        // --- Phase 1: Xsheet Timing Ops (1s/2s, reverse, swing, cycle + undo) ---
        auto *setCh = dynamic_cast<KisRasterKeyframeChannel *>(set->getKeyframeChannel(KisKeyframeChannel::Raster.id()));
        QVERIFY(setCh);
        {
            KUndo2Command undoStep;
            QVERIFY(KisXsheetTimingOps::reframeOnStep(setCh, 0, 5, 2, &undoStep));
            QVERIFY(setCh->keyframeAt(0));
            QVERIFY(setCh->keyframeAt(2));
            QVERIFY(!setCh->keyframeAt(5));
            undoStep.undo();
            QVERIFY(setCh->keyframeAt(0));
            QVERIFY(setCh->keyframeAt(5));
        }
        {
            KUndo2Command undoSwing;
            QVERIFY(KisXsheetTimingOps::swingFrames(setCh, 0, 5, &undoSwing));
            QVERIFY(setCh->areClones(0, 6)); // returned to frame 0 as a stock clone!
            undoSwing.undo();
            QVERIFY(!setCh->keyframeAt(6));
        }

        // --- Phase 1: Shift & Trace compositor API ---
        {
            auto *comp = KisOnionSkinCompositor::instance();
            QTransform tr;
            tr.translate(12, -4);
            comp->setShiftTraceGhostTransform(0, tr);
            QVERIFY(comp->shiftTraceEnabled());
            QVERIFY(comp->hasShiftTraceOffsets());
            QCOMPARE(comp->shiftTraceGhostTransform(0), tr);
            comp->resetShiftTrace();
            QVERIFY(!comp->hasShiftTraceOffsets());
            comp->setShiftTraceEnabled(false);
        }

        // --- Phase 2: Stable drawing IDs survive moving keyframes in the drawing set ---
        KisSpriteLayerSP sprite = new KisSpriteLayer(image, "stable_sprite", OPACITY_OPAQUE_U8, cs());
        image->addNode(sprite);
        sprite->setDrawingSet(set);
        sprite->showDrawing(0, 5, nullptr); // blue drawing (currently at set frame 5)
        QCOMPARE(colorAt(image, sprite, 0, QPoint(15, 15)), QColor(Qt::blue));
        // Move blue drawing from frame 5 -> frame 12 in the drawing set!
        setCh->moveKeyframe(5, 12, nullptr);
        QCOMPARE(sprite->drawingAt(0), 12); // automatically tracked via stable physical frameID!
        QCOMPARE(colorAt(image, sprite, 0, QPoint(15, 15)), QColor(Qt::blue));
        setCh->moveKeyframe(12, 5, nullptr);

        // --- Phase 2: Stepped scalar curves (m_step = 2 on Linear tween) ---
        sprite->setPoseValue(KisKeyframeChannel::PositionX.id(), 0, 0, nullptr);
        sprite->setPoseValue(KisKeyframeChannel::PositionX.id(), 10, 10, nullptr);
        auto *xCh = dynamic_cast<KisScalarKeyframeChannel *>(sprite->getKeyframeChannel(KisKeyframeChannel::PositionX.id()));
        xCh->keyframeAt<KisScalarKeyframe>(0)->setInterpolationMode(KisScalarKeyframe::Linear);
        xCh->keyframeAt<KisScalarKeyframe>(0)->setStep(2);
        QCOMPARE(sprite->poseAt(0).x, 0.0);
        QCOMPARE(sprite->poseAt(1).x, 0.0); // held on 2s!
        QCOMPARE(sprite->poseAt(2).x, 2.0);
        QCOMPARE(sprite->poseAt(3).x, 2.0); // held on 2s!
        QCOMPARE(sprite->poseAt(4).x, 4.0);
        sprite->clearPoseKeys(0, nullptr);
        sprite->clearPoseKeys(10, nullptr);

        // --- Phase 3A: Multi-layer KisGroupLayer symbol (OpenToonz TXshChildLevel) ---
        KisGroupLayerSP symGroup = new KisGroupLayer(image, "char_symbol", OPACITY_OPAQUE_U8);
        image->addNode(symGroup);
        KisPaintLayerSP fillLayer = new KisPaintLayer(image, "fill", OPACITY_OPAQUE_U8);
        KisPaintLayerSP lineLayer = new KisPaintLayer(image, "line", OPACITY_OPAQUE_U8);
        image->addNode(fillLayer, symGroup);
        image->addNode(lineLayer, symGroup);
        fillLayer->enableAnimation();
        lineLayer->enableAnimation();
        auto *fCh = fillLayer->getKeyframeChannel(KisKeyframeChannel::Raster.id(), true);
        auto *lCh = lineLayer->getKeyframeChannel(KisKeyframeChannel::Raster.id(), true);
        if (!fCh->keyframeAt(0)) fCh->addKeyframe(0);
        fCh->addKeyframe(4);
        if (!lCh->keyframeAt(0)) lCh->addKeyframe(0);
        seek(image, 0);
        fillLayer->paintDevice()->fill(QRect(10, 10, 10, 10), KoColor(Qt::yellow, cs()));
        lineLayer->paintDevice()->fill(QRect(10, 10, 2, 10), KoColor(Qt::black, cs()));
        seek(image, 4);
        fillLayer->paintDevice()->fill(QRect(10, 10, 10, 10), KoColor(Qt::cyan, cs()));

        KisSpriteLayerSP symInst = new KisSpriteLayer(image, "sym_inst", OPACITY_OPAQUE_U8, cs());
        image->addNode(symInst);
        symInst->setDrawingSet(symGroup);
        QVERIFY(symInst->isSymbolGroup());
        QCOMPARE(symInst->drawings(), QList<int>({0, 4}));
        symInst->showDrawing(0, 0, nullptr);
        symInst->showDrawing(2, 4, nullptr);
        QCOMPARE(colorAt(image, symInst, 0, QPoint(11, 15)), QColor(Qt::black));  // line over fill
        QCOMPARE(colorAt(image, symInst, 0, QPoint(15, 15)), QColor(Qt::yellow)); // frame 0 fill
        QCOMPARE(colorAt(image, symInst, 2, QPoint(11, 15)), QColor(Qt::black));  // line held from 0
        QCOMPARE(colorAt(image, symInst, 2, QPoint(15, 15)), QColor(Qt::cyan));   // frame 4 fill

        // --- Phase 3B: Pegbar parenting + Per-Drawing Hooks (H1) ---
        KisSpriteLayerSP prop = new KisSpriteLayer(image, "prop", OPACITY_OPAQUE_U8, cs());
        image->addNode(prop);
        prop->setDrawingSet(set);
        prop->showDrawing(0, 0, nullptr); // 10x10 red square at (10,10), pivot = (15,15)

        // Pure Pegbar parenting: move symInst by (+10, +5) -> prop follows to (20, 15)
        KisSpriteLayer::Pose pegPose;
        pegPose.x = 10;
        pegPose.y = 5;
        symInst->setPose(0, pegPose, nullptr);
        prop->setParentPeg(symInst, 0);
        QCOMPARE(colorAt(image, prop, 0, QPoint(25, 20)), QColor(Qt::red));
        QCOMPARE(colorAt(image, prop, 0, QPoint(15, 15)).alpha(), 0);

        // Per-Drawing Hook H1 on symInst's drawing 0 at (30, 25):
        // prop's pivot (15, 15) snaps to hook (30, 25) in parent space, then parent peg (+10, +5) -> (40, 30)!
        KisSpriteLayer::setDrawingHook(image, symInst->drawingSetUuid(), 0, 1, QPointF(30, 25));
        prop->setParentPeg(symInst, 1);
        QCOMPARE(colorAt(image, prop, 0, QPoint(40, 30)), QColor(Qt::red));

        // .kra round-trip preserves multi-layer symbol, pegbar parent, hook, and materialized frames!
        doc->exportDocumentSync("phase3_roundtrip.kra", doc->mimeType());
        QScopedPointer<KisDocument> doc2(KisPart::instance()->createDocument());
        QVERIFY(doc2->loadNativeFormat("phase3_roundtrip.kra"));
        KisImageSP img2 = doc2->image();
        KisSpriteLayerSP sym2 = qobject_cast<KisSpriteLayer *>(
            KisLayerUtils::findNodeByName(img2->root(), "sym_inst").data());
        KisSpriteLayerSP prop2 = qobject_cast<KisSpriteLayer *>(
            KisLayerUtils::findNodeByName(img2->root(), "prop").data());
        QVERIFY(sym2 && sym2->isSymbolGroup());
        QVERIFY(prop2 && prop2->parentPeg().data() == sym2.data() && prop2->parentHookIndex() == 1);
        // sym2 still has pegPose (+10, +5), so its cyan fill at (10..20,10..20) sits at (20..30,15..25)
        QCOMPARE(colorAt(img2, sym2, 2, QPoint(25, 20)), QColor(Qt::cyan));
        QCOMPARE(colorAt(img2, prop2, 0, QPoint(40, 30)), QColor(Qt::red));
    }
};

#include "KisSpriteLayerTest.moc"

KISTEST_MAIN(KisSpriteLayerTest)
