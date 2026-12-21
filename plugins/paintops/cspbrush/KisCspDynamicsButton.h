/*
 * SPDX-FileCopyrightText: 2026 Krita Contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef KIS_CSP_DYNAMICS_BUTTON_H
#define KIS_CSP_DYNAMICS_BUTTON_H

#include "KisCspBrushOptionData.h"

#include <QToolButton>

/**
 * Compact Clip Studio Paint-style Dynamics icon button placed directly beside each slider.
 * Renders CSP's curve-dynamics glyph and highlights in blue when any sensor is active;
 * clicking opens a CSP-style popup with Pressure / Tilt / Velocity / Random checkboxes,
 * Min % sliders, Influence of tilt, and an interactive curve editor with presets.
 */
class KisCspDynamicsButton : public QToolButton
{
    Q_OBJECT
public:
    explicit KisCspDynamicsButton(const QString &paramTitle, QWidget *parent = nullptr);

    void setDynamics(const KisCspDynamics &dyn);
    KisCspDynamics dynamics() const;

Q_SIGNALS:
    void dynamicsChanged();

protected:
    void paintEvent(QPaintEvent *event) override;

private Q_SLOTS:
    void openDynamicsPopup();

private:
    void updateVisualState();

    QString m_paramTitle;
    KisCspDynamics m_dyn;
};

#endif // KIS_CSP_DYNAMICS_BUTTON_H
