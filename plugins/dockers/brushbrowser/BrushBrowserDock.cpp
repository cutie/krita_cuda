/*
 *  SPDX-FileCopyrightText: 2026
 *  SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "BrushBrowserDock.h"

#include "BrushBrowserController.h"
#include "BrushBrowserStore.h"
#include "BrushBrowserWidget.h"

#include <klocalizedstring.h>

#include <KoCanvasBase.h>
#include <KoCanvasResourceProvider.h>
#include <brushengine/kis_paintop_preset.h>
#include <kis_action.h>
#include <kis_action_manager.h>
#include <kis_canvas2.h>
#include <KisViewManager.h>

BrushBrowserDock::BrushBrowserDock()
    : QDockWidget(i18n("Brush Browser"))
{
    m_browser = new BrushBrowserWidget(BrushBrowserController::instance(), /*isPopout=*/false, this);
    setWidget(m_browser);
}

BrushBrowserDock::~BrushBrowserDock() = default;

void BrushBrowserDock::setViewManager(KisViewManager *viewManager)
{
    m_actionConnections.clear();
    m_viewManager = viewManager;
    m_browser->setViewManager(viewManager);

    if (!viewManager || !viewManager->actionManager()) {
        return;
    }

    KisActionManager *am = viewManager->actionManager();

    auto getOrCreate = [&](const QString &name) -> KisAction * {
        KisAction *a = am->actionByName(name);
        if (!a) {
            a = am->createAction(name);
        }
        return a;
    };

    if (KisAction *toggleAct = getOrCreate(QStringLiteral("hotkey_brushes"))) {
        toggleAct->setAutoRepeat(false);
        m_actionConnections.addConnection(toggleAct, &KisAction::triggered, this, &BrushBrowserDock::slotToggleHotkeys);
    }

    for (int row = 0; row < BrushBrowserStore::kHotkeyRows; ++row) {
        for (int modBank = 0; modBank < BrushBrowserStore::kHotkeyModBanks; ++modBank) {
            const QString actName = BrushBrowserStore::bankActionName(row, modBank);
            if (KisAction *act = getOrCreate(actName)) {
                act->setAutoRepeat(false);
                m_actionConnections.addConnection(act, &KisAction::triggered, this, [this, row, modBank]() {
                    BrushBrowserController::instance()->handleBankTrigger(m_viewManager, row, modBank);
                });
            }
        }
    }
}

void BrushBrowserDock::setCanvas(KoCanvasBase *canvas)
{
    m_canvasConnections.clear();
    m_canvas = dynamic_cast<KisCanvas2 *>(canvas);
    if (!m_canvas || !m_canvas->resourceManager()) {
        return;
    }

    m_canvasConnections.addConnection(
        m_canvas->resourceManager(),
        SIGNAL(canvasResourceChanged(int, QVariant)),
        this,
        SLOT(slotCanvasResourceChanged(int, QVariant)));

    const QVariant cur = m_canvas->resourceManager()->resource(KoCanvasResource::CurrentPaintOpPreset);
    slotCanvasResourceChanged(KoCanvasResource::CurrentPaintOpPreset, cur);
}

void BrushBrowserDock::unsetCanvas()
{
    m_canvasConnections.clear();
    m_canvas = nullptr;
}

void BrushBrowserDock::slotCanvasResourceChanged(int key, const QVariant &value)
{
    if (key != KoCanvasResource::CurrentPaintOpPreset) {
        return;
    }
    KisPaintOpPresetSP preset = value.value<KisPaintOpPresetSP>();
    if (preset) {
        m_browser->setActivePresetName(preset->name());
    }
}

void BrushBrowserDock::slotToggleHotkeys()
{
    if (!isVisible()) {
        show();
        raise();
        m_browser->ensureInitialized();
        m_browser->setHotkeyPanelVisible(true, true);
        return;
    }
    // If tabbed behind another dock or not open yet, ensure visible + open grid; otherwise toggle
    if (!m_browser->isHotkeyPanelVisible()) {
        raise();
        m_browser->ensureInitialized();
        m_browser->setHotkeyPanelVisible(true, true);
    } else {
        m_browser->setHotkeyPanelVisible(false, true);
    }
}
