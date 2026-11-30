/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <simpletest.h>
#include <testutil.h>
#include <kistest.h>

#include <KisDocument.h>
#include <KisPart.h>
#include <KoColor.h>
#include <KoColorSpaceRegistry.h>
#include <kis_undo_stores.h>

#include "KisSpriteLayer.h"
#include "kis_image.h"
#include "kis_image_animation_interface.h"
#include "kis_keyframe_channel.h"
#include "kis_layer_utils.h"
#include "kis_paint_layer.h"
#include "kis_raster_keyframe_channel.h"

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
    }

    QColor colorAt(KisImageSP image, KisNodeSP node, int t, const QPoint &p)
    {
        seek(image, t);
        KoColor c;
        node->paintDevice()->pixel(p.x(), p.y(), &c);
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
        QVERIFY(!thumb.isNull() && thumb.width() <= 48 && thumb.height() <= 48);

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
};

#include "KisSpriteLayerTest.moc"

KISTEST_MAIN(KisSpriteLayerTest)
