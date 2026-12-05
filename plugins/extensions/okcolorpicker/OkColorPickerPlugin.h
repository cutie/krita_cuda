/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef OK_COLOR_PICKER_PLUGIN_H
#define OK_COLOR_PICKER_PLUGIN_H

#include <QVariantList>
#include <KisActionPlugin.h>

class OkColorPickerPopup;
class OkColorValueOverlay;

class OkColorPickerPlugin : public KisActionPlugin
{
    Q_OBJECT
public:
    OkColorPickerPlugin(QObject *parent, const QVariantList &);
    ~OkColorPickerPlugin() override;

private Q_SLOTS:
    void slotShowPicker();
    void slotToggleRing();
    void slotShopStroke();
    void slotToggleOverlay();

private:
    OkColorPickerPopup *m_popup = nullptr;
    OkColorValueOverlay *m_valueOverlay = nullptr;
};

#endif // OK_COLOR_PICKER_PLUGIN_H
