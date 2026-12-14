/*
 *  SPDX-FileCopyrightText: 2012 Dmitry Kazakov <dimula73@gmail.com>
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "move_selection_stroke_strategy.h"

#include <klocalizedstring.h>
#include <KoColorSpace.h>
#include <KoCompositeOpRegistry.h>
#include "kis_image.h"
#include "kis_paint_layer.h"
#include "kis_painter.h"
#include "kis_paint_device.h"
#include "kis_image_animation_interface.h"
#include "kis_raster_keyframe_channel.h"
#include "kis_transaction.h"
#include "KisRunnableStrokeJobUtils.h"
#include <commands_new/kis_selection_move_command2.h>
#include "kis_lod_transform.h"
#include "KisAnimAutoKey.h"


MoveSelectionStrokeStrategy::MoveSelectionStrokeStrategy(KisPaintLayerSP paintLayer,
                                                         KisSelectionSP selection,
                                                         KisUpdatesFacade *updatesFacade,
                                                         KisStrokeUndoFacade *undoFacade)
    : MoveSelectionStrokeStrategy(paintLayer ? QVector<KisPaintLayerSP>{paintLayer} : QVector<KisPaintLayerSP>{},
                                  selection,
                                  updatesFacade,
                                  undoFacade)
{
}

MoveSelectionStrokeStrategy::MoveSelectionStrokeStrategy(const QVector<KisPaintLayerSP> &paintLayers,
                                                         KisSelectionSP selection,
                                                         KisUpdatesFacade *updatesFacade,
                                                         KisStrokeUndoFacade *undoFacade)
    : KisStrokeStrategyUndoCommandBased(kundo2_i18n("Move Selection"), false, undoFacade),
      m_paintLayers(paintLayers),
      m_selection(selection),
      m_updatesFacade(updatesFacade)
{
    /**
     * Selection might have some update projection jobs pending, so we should ensure
     * all of them are completed before we start our stroke.
     */
    enableJob(KisSimpleStrokeStrategy::JOB_INIT, true, KisStrokeJobData::BARRIER);
    enableJob(KisSimpleStrokeStrategy::JOB_FINISH);
    enableJob(KisSimpleStrokeStrategy::JOB_CANCEL);
}

MoveSelectionStrokeStrategy::MoveSelectionStrokeStrategy(const MoveSelectionStrokeStrategy &rhs)
    : QObject(),
      KisStrokeStrategyUndoCommandBased(rhs),
      m_paintLayers(rhs.m_paintLayers),
      // Intentionally do NOT copy m_activeLayers: the LoD clone populates its own
      // active layers in initStrokeCallback() against its LoD devices.
      m_selection(rhs.m_selection),
      m_updatesFacade(rhs.m_updatesFacade)
{
}

void MoveSelectionStrokeStrategy::initStrokeCallback()
{
    KisStrokeStrategyUndoCommandBased::initStrokeCallback();

    m_activeLayers.clear();
    m_initialSelectionOffset = QPoint(m_selection->x(), m_selection->y());

    const QRect copyRect = m_selection->selectedRect();
    QRect handlesRect;

    for (KisPaintLayerSP &paintLayer : m_paintLayers) {
        if (!paintLayer) continue;

        KisPaintDeviceSP paintDevice = paintLayer->paintDevice();
        if (!paintDevice) continue;

        // Skip layers whose pixels do not intersect the selection before touching
        // animation keyframes, undo transactions, or indirect painting targets.
        if (!paintDevice->exactBounds().intersects(copyRect)) {
            continue;
        }

        KisPaintDeviceSP movedDevice = new KisPaintDevice(paintLayer.data(), paintDevice->colorSpace());

        KisPainter gc(movedDevice);
        gc.setSelection(m_selection);
        gc.bitBlt(copyRect.topLeft(), paintDevice, copyRect);
        gc.end();

        const QRect movedBounds = movedDevice->exactBounds();
        if (movedBounds.isEmpty()) {
            continue;
        }

        KUndo2Command *autoKeyframeCommand =
            KisAutoKey::tryAutoCreateDuplicatedFrame(paintDevice,
                                                     KisAutoKey::SupportsLod);
        if (autoKeyframeCommand) {
            runAndSaveCommand(toQShared(autoKeyframeCommand), KisStrokeJobData::BARRIER, KisStrokeJobData::NORMAL);
        }

        KisTransaction cutTransaction(name(), paintDevice);
        paintDevice->clearSelection(m_selection);
        runAndSaveCommand(KUndo2CommandSP(cutTransaction.endAndTake()),
                          KisStrokeJobData::SEQUENTIAL,
                          KisStrokeJobData::NORMAL);

        KisIndirectPaintingSupport *indirect =
            static_cast<KisIndirectPaintingSupport*>(paintLayer.data());
        indirect->setTemporaryTarget(movedDevice);
        indirect->setTemporaryCompositeOp(COMPOSITE_OVER);
        indirect->setTemporaryOpacity(OPACITY_OPAQUE_F);
        indirect->setTemporarySelection(0);
        indirect->setTemporaryChannelFlags(QBitArray());

        m_activeLayers.append(ActiveLayer{paintLayer, QPoint(movedDevice->x(), movedDevice->y())});

        KisLodTransform t(paintDevice);
        handlesRect |= t.mapInverted(movedBounds);
    }

    if (!handlesRect.isEmpty()) {
        Q_EMIT this->sigHandlesRectCalculated(handlesRect);
    } else {
        Q_EMIT this->sigStrokeStartedEmpty();
    }
}

void MoveSelectionStrokeStrategy::finishStrokeCallback()
{
    if (!m_activeLayers.isEmpty()) {
        KUndo2CommandSP parentCommand(new KUndo2Command());

        for (ActiveLayer &entry : m_activeLayers) {
            KisIndirectPaintingSupport *indirect =
                static_cast<KisIndirectPaintingSupport*>(entry.layer.data());
            indirect->mergeToLayer(entry.layer, parentCommand.data(), name(), -1);
        }

        runAndSaveCommand(parentCommand,
                          KisStrokeJobData::SEQUENTIAL,
                          KisStrokeJobData::NORMAL);

        for (ActiveLayer &entry : m_activeLayers) {
            KisIndirectPaintingSupport *indirect =
                static_cast<KisIndirectPaintingSupport*>(entry.layer.data());
            indirect->setTemporaryTarget(0);
        }
    }

    m_updatesFacade->blockUpdates();

    KUndo2CommandSP moveSelectionCommand(
        new KisSelectionMoveCommand2(m_selection,
                                     m_initialSelectionOffset,
                                     m_initialSelectionOffset + m_finalOffset));

    runAndSaveCommand(
        moveSelectionCommand,
            KisStrokeJobData::SEQUENTIAL,
            KisStrokeJobData::EXCLUSIVE);

    m_updatesFacade->unblockUpdates();

    m_selection->setVisible(true);

    KisStrokeStrategyUndoCommandBased::finishStrokeCallback();
}

void MoveSelectionStrokeStrategy::cancelStrokeCallback()
{
    bool hadAnyTarget = false;
    for (ActiveLayer &entry : m_activeLayers) {
        KisIndirectPaintingSupport *indirect =
            static_cast<KisIndirectPaintingSupport*>(entry.layer.data());
        if (!indirect) continue;

        KisPaintDeviceSP t = indirect->temporaryTarget();
        if (t) {
            hadAnyTarget = true;
            KisRegion dirtyRegion = t->region();
            indirect->setTemporaryTarget(0);
            entry.layer->setDirty(dirtyRegion);
        }
    }

    if (hadAnyTarget) {
        m_selection->setX(m_initialSelectionOffset.x());
        m_selection->setY(m_initialSelectionOffset.y());
        m_selection->setVisible(true);
        m_selection->notifySelectionChanged();
    }

    KisStrokeStrategyUndoCommandBased::cancelStrokeCallback();
}

#include "tool/strokes/move_stroke_strategy.h"

void MoveSelectionStrokeStrategy::doStrokeCallback(KisStrokeJobData *data)
{
    MoveStrokeStrategy::Data *d = dynamic_cast<MoveStrokeStrategy::Data*>(data);
    ShowSelectionData *ssd = dynamic_cast<ShowSelectionData*>(data);

    if (d) {
        for (ActiveLayer &entry : m_activeLayers) {
            KisIndirectPaintingSupport *indirect =
                static_cast<KisIndirectPaintingSupport*>(entry.layer.data());
            if (!indirect) continue;

            KisPaintDeviceSP movedDevice = indirect->temporaryTarget();
            if (!movedDevice) continue;

            QRegion dirtyRegion = movedDevice->region().toQRegion();

            QPoint currentDeviceOffset(movedDevice->x(), movedDevice->y());
            QPoint newDeviceOffset(entry.initialDeviceOffset + d->offset);

            dirtyRegion |= dirtyRegion.translated(newDeviceOffset - currentDeviceOffset);

            movedDevice->setX(newDeviceOffset.x());
            movedDevice->setY(newDeviceOffset.y());

            entry.layer->setDirty(KisRegion::fromQRegion(dirtyRegion));
        }

        m_finalOffset = d->offset;

        m_selection->setX((m_initialSelectionOffset + d->offset).x());
        m_selection->setY((m_initialSelectionOffset + d->offset).y());

        if (m_selection->isVisible()) {
            m_selection->notifySelectionChanged();
        }

    } else if (ssd) {
        m_selection->setVisible(ssd->showSelection);
    } else {
        KisStrokeStrategyUndoCommandBased::doStrokeCallback(data);
    }
}

KisStrokeStrategy* MoveSelectionStrokeStrategy::createLodClone(int levelOfDetail)
{
    Q_UNUSED(levelOfDetail);

    // Vector selections don't support lod-moves
    if (m_selection->hasShapeSelection()) return 0;

    MoveSelectionStrokeStrategy *clone = new MoveSelectionStrokeStrategy(*this);
    connect(clone, SIGNAL(sigHandlesRectCalculated(QRect)), this, SIGNAL(sigHandlesRectCalculated(QRect)));
    return clone;
}

KisStrokeJobData *MoveSelectionStrokeStrategy::ShowSelectionData::createLodClone(int levelOfDetail)
{
    return new ShowSelectionData(*this, levelOfDetail);
}

MoveSelectionStrokeStrategy::ShowSelectionData::ShowSelectionData(const MoveSelectionStrokeStrategy::ShowSelectionData &rhs, int /*levelOfDetail*/)
    : KisStrokeJobData(rhs),
      showSelection(rhs.showSelection)
{
}
