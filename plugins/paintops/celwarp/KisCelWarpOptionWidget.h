/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_CEL_WARP_OPTION_WIDGET_H
#define KIS_CEL_WARP_OPTION_WIDGET_H

#include <kis_paintop_option.h>

class QComboBox;
class QCheckBox;
class KisDoubleSliderSpinBox;

/// Every Cel Warp setting on one page, plus the Commit button.
class KisCelWarpOptionWidget : public KisPaintOpOption
{
public:
    KisCelWarpOptionWidget();

    void writeOptionSetting(KisPropertiesConfigurationSP setting) const override;
    void readOptionSetting(const KisPropertiesConfigurationSP setting) override;
    OptionalLodLimitationsReader lodLimitationsReader() const override;

private:
    QComboBox *m_mode;
    QComboBox *m_sampler;
    KisDoubleSliderSpinBox *m_amount;
    KisDoubleSliderSpinBox *m_diameter;
    KisDoubleSliderSpinBox *m_ratio;
    KisDoubleSliderSpinBox *m_spacing;
    KisDoubleSliderSpinBox *m_smoothness;
    KisDoubleSliderSpinBox *m_lineBias;
    QCheckBox *m_antialias;
    QComboBox *m_cleanup;
};

#endif
