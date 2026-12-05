/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "OkColorPickerPlugin.h"
#include "OkColorPickerPopup.h"

#include <kpluginfactory.h>
#include <kis_action.h>
#include <KisViewManager.h>

K_PLUGIN_FACTORY_WITH_JSON(OkColorPickerPluginFactory, "kritaokcolorpicker.json",
                           registerPlugin<OkColorPickerPlugin>();)

OkColorPickerPlugin::OkColorPickerPlugin(QObject *parent, const QVariantList &)
    : KisActionPlugin(parent)
{
    KisAction *showAct = createAction(QStringLiteral("ok_color_picker"));
    connect(showAct, &KisAction::triggered, this, &OkColorPickerPlugin::slotShowPicker);

    KisAction *ringAct = createAction(QStringLiteral("ok_color_picker_toggle_ring"));
    connect(ringAct, &KisAction::triggered, this, &OkColorPickerPlugin::slotToggleRing);

    KisAction *shopAct = createAction(QStringLiteral("ok_color_shop_stroke"));
    connect(shopAct, &KisAction::triggered, this, &OkColorPickerPlugin::slotShopStroke);

    KisAction *ovAct = createAction(QStringLiteral("toggle_overlay"));
    connect(ovAct, &KisAction::triggered, this, &OkColorPickerPlugin::slotToggleOverlay);

    m_popup = new OkColorPickerPopup(viewManager());
    m_valueOverlay = new OkColorValueOverlay(viewManager(), this);
}

OkColorPickerPlugin::~OkColorPickerPlugin()
{
    delete m_popup;
    m_popup = nullptr;
}

void OkColorPickerPlugin::slotShowPicker()
{
    if (m_popup) {
        m_popup->showAtCursor();
    }
}

void OkColorPickerPlugin::slotToggleRing()
{
    if (m_popup) {
        m_popup->toggleRingMode();
    }
}

void OkColorPickerPlugin::slotShopStroke()
{
    if (m_popup) {
        m_popup->shopLastStroke();
    }
}

void OkColorPickerPlugin::slotToggleOverlay()
{
    if (m_popup) {
        m_popup->toggleCanvasOverlay();
    }
}

#include "OkColorPickerPlugin.moc"
