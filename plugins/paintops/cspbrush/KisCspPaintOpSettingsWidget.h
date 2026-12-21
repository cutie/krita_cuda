/*
 * SPDX-FileCopyrightText: 2026 Krita Contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef KIS_CSP_PAINTOP_SETTINGS_WIDGET_H
#define KIS_CSP_PAINTOP_SETTINGS_WIDGET_H

#include <kis_paintop_settings_widget.h>

class KisCspPaintOpSettingsWidget : public KisPaintOpSettingsWidget
{
    Q_OBJECT
public:
    explicit KisCspPaintOpSettingsWidget(QWidget *parent = nullptr);
    ~KisCspPaintOpSettingsWidget() override = default;

    KisPropertiesConfigurationSP configuration() const override;
};

#endif // KIS_CSP_PAINTOP_SETTINGS_WIDGET_H
