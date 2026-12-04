/*
 *  SPDX-FileCopyrightText: 2012 Dmitry Kazakov <dimula73@gmail.com>
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "kis_node_manager_test.h"

#include <simpletest.h>
#include <kis_filter_configuration.h>

#include <testui.h>
#include <testutil.h>


#include "ui_manager_test.h"

class NodeManagerTester : public TestUtil::UiManagerTest
{
public:
    NodeManagerTester()
        : UiManagerTest(false, true,  "node_manager_test")
    {
        nodeManager = view->nodeManager();
    }

    void activateShapeLayer() {
        KisNodeSP shape = findNode(image->root(), "shape");
        Q_ASSERT(shape);
        nodeManager->slotNonUiActivatedNode(shape);
    }

    KisNodeSP findCloneLayer() {
        return findNode(image->root(), "clone1");
    }

    void activateCloneLayer() {
        KisNodeSP node = findCloneLayer();
        Q_ASSERT(node);
        nodeManager->slotNonUiActivatedNode(findCloneLayer());
    }

    KisNodeSP findBlurLayer() {
        return findNode(image->root(), "blur1");
    }

    void activateBlurLayer() {
        KisNodeSP node = findBlurLayer();
        Q_ASSERT(node);
        nodeManager->slotNonUiActivatedNode(findBlurLayer());
    }

    void checkUndoWait() {
        undoStore->undo();
        QTest::qWait(1000);
        image->waitForDone();
        QVERIFY(checkLayersInitial());
    }

    KisNodeManager *nodeManager;
};

void testMirrorNode(bool useShapeLayer, const QString &name, bool mirrorX)
{
    NodeManagerTester t;
    if(useShapeLayer) {
        t.activateShapeLayer();
    }

    if (mirrorX) {
        t.nodeManager->mirrorNodeX();
    } else {
        t.nodeManager->mirrorNodeY();
    }
    QTest::qWait(1000);
    t.image->waitForDone();
    QVERIFY(t.checkLayersFuzzy(name));

    t.checkUndoWait();
    t.startConcurrentTask();

    if (mirrorX) {
        t.nodeManager->mirrorNodeX();
    } else {
        t.nodeManager->mirrorNodeY();
    }
    QTest::qWait(1000);
    t.image->waitForDone();

    QEXPECT_FAIL("", "The user may run Mirror Layer concurrently, but it is not ported to strokes yet. At least it doesn't crash.", Continue);
    QVERIFY(t.checkLayersFuzzy(name));
}

void KisNodeManagerTest::testMirrorXPaintNode()
{
    testMirrorNode(false, "paint_mirrorX", true);
}

void KisNodeManagerTest::testMirrorYPaintNode()
{
    testMirrorNode(false, "paint_mirrorY", false);
}

void KisNodeManagerTest::testMirrorShapeNode()
{
    testMirrorNode(true, "shape_mirrorX", true);
}

void KisNodeManagerTest::testConvertCloneToPaintLayer()
{
    NodeManagerTester t;
    t.activateCloneLayer();

    QVERIFY(t.checkLayersInitial());

    t.nodeManager->convertNode("KisPaintLayer");

    KisNodeSP node = t.findCloneLayer();

    QTest::qWait(1000);
    t.image->waitForDone();

    QVERIFY(dynamic_cast<KisPaintLayer*>(node.data()));

    // No visible change should happen!
    QVERIFY(t.checkLayersInitial());
}

void testConvertToSelectionMask(bool fromClone)
{
    NodeManagerTester t;

    if (fromClone) {
        t.activateCloneLayer();
    } else {
        t.activateBlurLayer();
    }

    QVERIFY(t.checkLayersInitial());
    QVERIFY(!t.image->globalSelection());

    t.nodeManager->convertNode("KisSelectionMask");

    QTest::qWait(1000);
    t.image->waitForDone();

    KisNodeSP node;

    if (fromClone) {
        node = t.findCloneLayer();
    } else {
        node = t.findBlurLayer();
    }

    QVERIFY(!node);

    KisSelectionSP selection = t.image->globalSelection();

    QVERIFY(selection);
    QVERIFY(!selection->outlineCacheValid() ||
            !selection->outlineCache().isEmpty());


    QString testName = fromClone ?
        "selection_from_clone_layer" : "selection_from_blur_layer";

    QVERIFY(t.checkSelectionOnly(testName));
}

void KisNodeManagerTest::testConvertCloneToSelectionMask()
{
    testConvertToSelectionMask(true);
}

void KisNodeManagerTest::testConvertBlurToSelectionMask()
{
    testConvertToSelectionMask(false);
}

void KisNodeManagerTest::testNavigateLayerSelectionModes()
{
    NodeManagerTester t;

    KisNodeSP root = t.image->root();
    KisNodeSP layer1 = new KisPaintLayer(t.image, "nav1", OPACITY_OPAQUE_U8);
    KisNodeSP layer2 = new KisPaintLayer(t.image, "nav2", OPACITY_OPAQUE_U8);
    KisNodeSP layer3 = new KisPaintLayer(t.image, "nav3", OPACITY_OPAQUE_U8);
    KisNodeSP layer4 = new KisPaintLayer(t.image, "nav4", OPACITY_OPAQUE_U8);
    t.image->addNode(layer1, root, root->lastChild());
    t.image->addNode(layer2, root, layer1);
    t.image->addNode(layer3, root, layer2);
    t.image->addNode(layer4, root, layer3);

    t.nodeManager->slotNonUiActivatedNode(layer1);
    t.nodeManager->slotSetSelectedNodes({layer1});
    QCOMPARE(t.nodeManager->activeNode(), layer1);
    QCOMPARE(t.nodeManager->selectedNodes().size(), 1);

    // Shift + up: selects current (layer1) and layer above (layer2)
    t.nodeManager->activateNextNodeAndSelect();
    QCOMPARE(t.nodeManager->activeNode(), layer2);
    QCOMPARE(t.nodeManager->selectedNodes().size(), 2);
    QVERIFY(t.nodeManager->selectedNodes().contains(layer1));
    QVERIFY(t.nodeManager->selectedNodes().contains(layer2));

    // Shift + up again: adds layer3
    t.nodeManager->activateNextNodeAndSelect();
    QCOMPARE(t.nodeManager->activeNode(), layer3);
    QCOMPARE(t.nodeManager->selectedNodes().size(), 3);
    QVERIFY(t.nodeManager->selectedNodes().contains(layer3));

    // Shift + down: additive, keeps layer1, layer2, layer3 selected
    t.nodeManager->activatePreviousNodeAndSelect();
    QCOMPARE(t.nodeManager->activeNode(), layer2);
    QCOMPARE(t.nodeManager->selectedNodes().size(), 3);

    // Ctrl + up twice: moves active to layer4 without changing selection
    t.nodeManager->activateNextNodeKeepSelection();
    t.nodeManager->activateNextNodeKeepSelection();
    QCOMPARE(t.nodeManager->activeNode(), layer4);
    QCOMPARE(t.nodeManager->selectedNodes().size(), 3);
    QVERIFY(!t.nodeManager->selectedNodes().contains(layer4));

    // Normal down: deselects others and selects only layer3
    t.nodeManager->activatePreviousNode();
    QCOMPARE(t.nodeManager->activeNode(), layer3);
    QCOMPARE(t.nodeManager->selectedNodes(), KisNodeList({layer3}));

    // Ctrl + down twice: active moves to layer1, selection stays {layer3}
    t.nodeManager->activatePreviousNodeKeepSelection();
    t.nodeManager->activatePreviousNodeKeepSelection();
    QCOMPARE(t.nodeManager->activeNode(), layer1);
    QCOMPARE(t.nodeManager->selectedNodes(), KisNodeList({layer3}));

    // Shift + up from unselected active (layer1): selects layer1 and layer2 while keeping layer3
    t.nodeManager->activateNextNodeAndSelect();
    QCOMPARE(t.nodeManager->activeNode(), layer2);
    QCOMPARE(t.nodeManager->selectedNodes().size(), 3);
    QVERIFY(t.nodeManager->selectedNodes().contains(layer1));
    QVERIFY(t.nodeManager->selectedNodes().contains(layer2));
    QVERIFY(t.nodeManager->selectedNodes().contains(layer3));
}

KISTEST_MAIN(KisNodeManagerTest)
