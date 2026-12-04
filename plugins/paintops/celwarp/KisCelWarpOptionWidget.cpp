/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisCelWarpOptionWidget.h"

#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QLabel>
#include <QPushButton>

#include <klocalizedstring.h>
#include <kis_slider_spin_box.h>
#include <kis_paintop_lod_limitations.h>
#include <lager/constant.hpp>

#include "KisCelWarpOptionData.h"
#include "KisCelWarpSession.h"

KisCelWarpOptionWidget::KisCelWarpOptionWidget()
    : KisPaintOpOption(i18n("Cel Warp"), KisPaintOpOption::GENERAL, true)
{
    setObjectName("KisCelWarpOption");
    m_checkable = false;

    QWidget *page = new QWidget();
    QFormLayout *form = new QFormLayout(page);

    m_mode = new QComboBox(page);
    m_mode->addItems({i18n("Move"), i18n("Grow"), i18n("Shrink"),
                      i18n("Swirl CW"), i18n("Swirl CCW"), i18n("Restore"),
                      i18n("Knife Edge")});
    m_mode->setToolTip(i18n("Restore brushes the warp back toward the original. "
                            "Knife Edge pushes along a straight blade oriented by Rotation."));
    form->addRow(i18n("Mode:"), m_mode);

    auto slider = [&](qreal lo, qreal hi, int dec, const QString &label, const QString &tip) {
        KisDoubleSliderSpinBox *s = new KisDoubleSliderSpinBox(page);
        s->setRange(lo, hi, dec);
        s->setSingleStep(hi > 10 ? 1.0 : 0.01);
        s->setToolTip(tip);
        form->addRow(label, s);
        connect(s, &KisDoubleSliderSpinBox::valueChanged, this, [this]() { emitSettingChanged(); });
        return s;
    };
    m_diameter = slider(2, 1000, 0, i18n("Diameter:"), QString());
    m_ratio = slider(0.01, 1.0, 2, i18n("Blade ratio:"),
                     i18n("Knife Edge: blade thickness as a share of the diameter."));
    m_amount = slider(0.01, 1.0, 2, i18n("Amount:"),
                      i18n("Move: how much of the cursor motion the centre follows. "
                           "Other modes: strength per dab."));
    m_spacing = slider(0.01, 0.5, 2, i18n("Spacing:"), i18n("Dab spacing, as a share of the diameter."));

    m_sampler = new QComboBox(page);
    m_sampler->addItems({i18n("Cel (flat colours, crisp edges)"), i18n("Bilinear (painterly)"),
                         i18n("Smooth regions (no new colours, drops 1-px lines)"),
                         i18n("Traced curves (no new colours)"),
                         i18n("Traced curves + coverage (no new colours, slower)"),
                         i18n("Traced curves + redrawn lines (no new colours)")});
    m_sampler->setToolTip(i18n("Traced modes trace each flat colour into Bezier curves (potrace) and redraw "
                               "the warped curves as pixels: smoothest when the warp stretches the art."));
    form->addRow(i18n("Resampling:"), m_sampler);
    m_smoothness = slider(0.0, 1.0, 2, i18n("Edge smoothing:"),
                          i18n("0 follows the pixels exactly; higher rounds off staircases. "
                               "Above 0.5, 1-px details can vanish and unwarped pixels may change."));
    m_lineBias = slider(0.0, 1.0, 2, i18n("Thin line bias:"),
                        i18n("Keeps 1-px outlines and highlights connected."));
    m_antialias = new QCheckBox(i18n("Antialias edges (blends colours)"), page);
    m_antialias->setToolTip(i18n("On: a 1-px blend between neighbouring colours, and squeezed areas are "
                                 "averaged. Off: every pixel stays one of the colours already in the art."));
    form->addRow(QString(), m_antialias);
    m_cleanup = new QComboBox(page);
    m_cleanup->addItems({i18n("Off"), i18n("Light (3x3)"), i18n("Medium (5x5)"), i18n("Strong (7x7)")});
    m_cleanup->setToolTip(i18n("Majority filter on warped areas: each pixel takes the most common colour around it. "
                               "Smooths staircase edges and removes specks, loses details smaller than the window. "
                               "Keeps the palette exact."));
    form->addRow(i18n("Edge cleanup:"), m_cleanup);
    connect(m_cleanup, qOverload<int>(&QComboBox::currentIndexChanged), this, [this]() { emitSettingChanged(); });

    QPushButton *commit = new QPushButton(i18n("Commit warp"), page);
    commit->setToolTip(i18n("Bake the piled-up warp: the next stroke starts from the pixels as they are now. "
                            "Painting over a warped area with another tool commits it too."));
    form->addRow(QString(), commit);
    connect(commit, &QPushButton::clicked, []() { KisCelWarpSession::commitAll(); });

    connect(m_mode, qOverload<int>(&QComboBox::currentIndexChanged), this, [this]() { emitSettingChanged(); });
    connect(m_sampler, qOverload<int>(&QComboBox::currentIndexChanged), this, [this]() { emitSettingChanged(); });
    connect(m_antialias, &QCheckBox::toggled, this, [this]() { emitSettingChanged(); });

    setConfigurationPage(page);
}

void KisCelWarpOptionWidget::writeOptionSetting(KisPropertiesConfigurationSP setting) const
{
    KisCelWarpOptionData d;
    d.mode = KisCelWarpOptionData::Mode(m_mode->currentIndex());
    d.amount = m_amount->value();
    d.diameter = m_diameter->value();
    d.ratio = m_ratio->value();
    d.spacing = m_spacing->value();
    d.sampler = KisCelSampler::Kind(m_sampler->currentIndex());
    d.smoothness = m_smoothness->value();
    d.lineBias = m_lineBias->value();
    d.antialias = m_antialias->isChecked();
    d.cleanup = m_cleanup->currentIndex();
    d.write(setting.data());
}

void KisCelWarpOptionWidget::readOptionSetting(const KisPropertiesConfigurationSP setting)
{
    KisCelWarpOptionData d;
    d.read(setting.data());
    m_mode->setCurrentIndex(int(d.mode));
    m_amount->setValue(d.amount);
    m_diameter->setValue(d.diameter);
    m_ratio->setValue(d.ratio);
    m_spacing->setValue(d.spacing);
    m_sampler->setCurrentIndex(int(d.sampler));
    m_smoothness->setValue(d.smoothness);
    m_lineBias->setValue(d.lineBias);
    m_antialias->setChecked(d.antialias);
    m_cleanup->setCurrentIndex(d.cleanup);
}

KisPaintOpOption::OptionalLodLimitationsReader KisCelWarpOptionWidget::lodLimitationsReader() const
{
    KisPaintopLodLimitations l;
    l.blockers << KoID("cel-warp", i18nc("PaintOp instant preview limitation", "Cel Warp (unsupported)"));
    return lager::make_constant(l);
}
