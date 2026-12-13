/*
 *  SPDX-FileCopyrightText: 2018 Dmitry Kazakov <dimula73@gmail.com>
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "KisDeselectActiveSelectionCommand.h"
#include "kis_image.h"
#include "kis_layer.h"
#include "kis_mask.h"
#include "kis_selection.h"
#include "kis_selection_mask.h"

KisDeselectActiveSelectionCommand::KisDeselectActiveSelectionCommand(KisSelectionSP activeSelection, KisImageWSP image, KUndo2Command *parent)
    : KisDeselectGlobalSelectionCommand(image, parent),
      m_activeSelection(activeSelection)
{
}

KisDeselectActiveSelectionCommand::KisDeselectActiveSelectionCommand(KisNodeSP activeNode, KisImageWSP image, KUndo2Command *parent)
    : KisDeselectGlobalSelectionCommand(image, parent),
      m_activeNode(activeNode),
      m_resolveFromNode(true)
{
}

KisDeselectActiveSelectionCommand::~KisDeselectActiveSelectionCommand()
{
}

void KisDeselectActiveSelectionCommand::redo()
{
    KisImageSP image = m_image.toStrongRef();
    KIS_SAFE_ASSERT_RECOVER_RETURN(image);

    if (m_firstRedo) {
        m_firstRedo = false;

        KisSelectionSP targetSelection = m_activeSelection;
        if (m_resolveFromNode) {
            KisNodeSP node = m_activeNode.toStrongRef();
            if (KisMask *mask = dynamic_cast<KisMask*>(node.data())) {
                node = mask->parent();
            }
            KisLayerSP layer = qobject_cast<KisLayer*>(node.data());
            targetSelection = layer ? layer->selection() : image->globalSelection();
        }

        if (targetSelection && targetSelection == image->globalSelection()) {
            m_deselectedGlobal = true;
            KisDeselectGlobalSelectionCommand::redo();
        } else if (targetSelection) {
            KisNodeSP parentNode = targetSelection->parentNode();
            if (parentNode && parentNode->parent() && parentNode->graphListener()) {
                KisSelectionMaskSP mask = dynamic_cast<KisSelectionMask*>(parentNode.data());
                if (mask) {
                    KIS_SAFE_ASSERT_RECOVER(mask->active()) {
                        return;
                    }
                    m_deselectedMask = mask;
                    m_deselectedMask->setActive(false);
                }
            }
        } else {
            image->notifySelectionChanged();
        }
        return;
    }

    if (m_deselectedMask) {
        m_deselectedMask->setActive(false);
    } else if (m_deselectedGlobal) {
        KisDeselectGlobalSelectionCommand::redo();
    }
}

void KisDeselectActiveSelectionCommand::undo()
{
    if (m_deselectedMask) {
        m_deselectedMask->setActive(true);
    } else if (m_deselectedGlobal) {
        KisDeselectGlobalSelectionCommand::undo();
    }
}
