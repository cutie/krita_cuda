/*
 * SPDX-FileCopyrightText: 2026 Krita Contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "KisCspDynamicsButton.h"

#include <kis_cubic_curve.h>
#include <kis_slider_spin_box.h>
#include <widgets/kis_curve_widget.h>

#include <QButtonGroup>
#include <QCheckBox>
#include <QDialog>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QStyleOptionToolButton>
#include <QVBoxLayout>

#include <klocalizedstring.h>

KisCspDynamicsButton::KisCspDynamicsButton(const QString &paramTitle, QWidget *parent)
    : QToolButton(parent)
    , m_paramTitle(paramTitle)
{
    setFixedSize(26, 24);
    setCursor(Qt::PointingHandCursor);
    connect(this, &QToolButton::clicked, this, &KisCspDynamicsButton::openDynamicsPopup);
    updateVisualState();
}

void KisCspDynamicsButton::setDynamics(const KisCspDynamics &dyn)
{
    m_dyn = dyn;
    updateVisualState();
}

KisCspDynamics KisCspDynamicsButton::dynamics() const
{
    return m_dyn;
}

void KisCspDynamicsButton::updateVisualState()
{
    QStringList active;
    if (m_dyn.pressureEnabled) active << i18n("Pressure");
    if (m_dyn.tiltEnabled)     active << i18n("Tilt");
    if (m_dyn.velocityEnabled) active << i18n("Velocity");
    if (m_dyn.randomEnabled)   active << i18n("Random");

    if (active.isEmpty()) {
        setToolTip(i18n("%1 dynamics (Off — click to configure Pressure / Tilt / Velocity / Random)", m_paramTitle));
    } else {
        setToolTip(i18n("%1 dynamics: %2", m_paramTitle, active.join(QStringLiteral(", "))));
    }
    update();
}

void KisCspDynamicsButton::paintEvent(QPaintEvent *event)
{
    Q_UNUSED(event);
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const bool active = m_dyn.hasAnyEnabled();
    const bool hovered = underMouse() && isEnabled();
    const QRectF r = QRectF(rect()).adjusted(1.0, 1.0, -1.0, -1.0);

    // Background & border (CSP blue when active, subtle recessed frame when inactive)
    if (!isEnabled()) {
        p.setBrush(palette().button().color().darker(110));
        p.setPen(QPen(palette().mid().color(), 1.0));
    } else if (active) {
        p.setBrush(hovered ? QColor(59, 140, 232) : QColor(45, 122, 212));
        p.setPen(QPen(QColor(28, 92, 168), 1.0));
    } else {
        p.setBrush(hovered ? palette().button().color().lighter(115) : palette().button().color());
        p.setPen(QPen(palette().mid().color(), 1.0));
    }
    p.drawRoundedRect(r, 3.0, 3.0);

    // Draw CSP-style dynamics glyph: mini curve graph + control dot + top/bottom tick bars
    const QColor fg = !isEnabled()
        ? palette().color(QPalette::Disabled, QPalette::ButtonText)
        : (active ? QColor(255, 255, 255) : palette().buttonText().color());

    const QRectF inner = r.adjusted(4.5, 4.5, -4.5, -4.5);
    // Faint axes
    QColor axisCol = fg;
    axisCol.setAlpha(active ? 110 : 80);
    p.setPen(QPen(axisCol, 1.0));
    p.drawLine(QPointF(inner.left(), inner.bottom()), QPointF(inner.right(), inner.bottom()));
    p.drawLine(QPointF(inner.left(), inner.top()), QPointF(inner.left(), inner.bottom()));

    // S-curve / ramp stroke
    QPainterPath path;
    path.moveTo(inner.left() + 0.5, inner.bottom() - 0.5);
    path.cubicTo(inner.left() + inner.width() * 0.45, inner.bottom() - 0.5,
                 inner.left() + inner.width() * 0.55, inner.top() + 0.5,
                 inner.right() - 0.5, inner.top() + 0.5);
    p.setPen(QPen(fg, 1.6, Qt::SolidLine, Qt::RoundCap));
    p.setBrush(Qt::NoBrush);
    p.drawPath(path);

    // Corner node dot
    p.setPen(Qt::NoPen);
    p.setBrush(fg);
    p.drawEllipse(QPointF(inner.right() - 0.5, inner.top() + 0.5), 1.6, 1.6);
}

void KisCspDynamicsButton::openDynamicsPopup()
{
    QDialog dlg(this, Qt::Popup | Qt::FramelessWindowHint);
    dlg.setObjectName(QStringLiteral("CspDynamicsPopup"));
    dlg.setStyleSheet(QStringLiteral(
        "#CspDynamicsPopup { border: 1px solid palette(mid); background: palette(window); }"));

    QVBoxLayout *root = new QVBoxLayout(&dlg);
    root->setContentsMargins(10, 10, 10, 10);
    root->setSpacing(6);

    QLabel *title = new QLabel(i18n("<b>%1 dynamics</b>", m_paramTitle), &dlg);
    root->addWidget(title);

    QFrame *sep1 = new QFrame(&dlg);
    sep1->setFrameShape(QFrame::HLine);
    sep1->setFrameShadow(QFrame::Sunken);
    root->addWidget(sep1);

    QGridLayout *grid = new QGridLayout();
    grid->setSpacing(5);

    auto makeMinSlider = [&](double val, double maxV = 100.0, const QString &prefix = i18n("Min: ")) {
        KisDoubleSliderSpinBox *s = new KisDoubleSliderSpinBox(&dlg);
        s->setRange(0.0, maxV, 0);
        s->setSuffix(QStringLiteral("%"));
        s->setPrefix(prefix);
        s->setValue(val);
        s->setMinimumWidth(155);
        return s;
    };

    QCheckBox *chkPressure = new QCheckBox(i18n("Pen pressure"), &dlg);
    chkPressure->setChecked(m_dyn.pressureEnabled);
    KisDoubleSliderSpinBox *slPressureMin = makeMinSlider(m_dyn.pressureMin);
    grid->addWidget(chkPressure, 0, 0);
    grid->addWidget(slPressureMin, 0, 1);

    QCheckBox *chkTilt = new QCheckBox(i18n("Tilt"), &dlg);
    chkTilt->setChecked(m_dyn.tiltEnabled);
    KisDoubleSliderSpinBox *slTiltMin = makeMinSlider(m_dyn.tiltMin);
    grid->addWidget(chkTilt, 1, 0);
    grid->addWidget(slTiltMin, 1, 1);

    QLabel *lblTiltMax = new QLabel(i18n("  Influence of tilt:"), &dlg);
    KisDoubleSliderSpinBox *slTiltMax = makeMinSlider(m_dyn.tiltMaxScale, 500.0, QString());
    slTiltMax->setRange(10.0, 500.0, 0);
    slTiltMax->setValue(m_dyn.tiltMaxScale);
    grid->addWidget(lblTiltMax, 2, 0);
    grid->addWidget(slTiltMax, 2, 1);

    QCheckBox *chkVelocity = new QCheckBox(i18n("Velocity"), &dlg);
    chkVelocity->setChecked(m_dyn.velocityEnabled);
    KisDoubleSliderSpinBox *slVelocityMin = makeMinSlider(m_dyn.velocityMin);
    grid->addWidget(chkVelocity, 3, 0);
    grid->addWidget(slVelocityMin, 3, 1);

    QCheckBox *chkRandom = new QCheckBox(i18n("Random"), &dlg);
    chkRandom->setChecked(m_dyn.randomEnabled);
    KisDoubleSliderSpinBox *slRandomMin = makeMinSlider(m_dyn.randomMin);
    grid->addWidget(chkRandom, 4, 0);
    grid->addWidget(slRandomMin, 4, 1);

    root->addLayout(grid);

    QFrame *sep2 = new QFrame(&dlg);
    sep2->setFrameShape(QFrame::HLine);
    sep2->setFrameShadow(QFrame::Sunken);
    root->addWidget(sep2);

    // CSP-style Curve target tabs
    QHBoxLayout *tabRow = new QHBoxLayout();
    tabRow->setSpacing(3);
    QButtonGroup *curveTabs = new QButtonGroup(&dlg);
    curveTabs->setExclusive(true);
    auto makeTabBtn = [&](const QString &label, int id) {
        QPushButton *b = new QPushButton(label, &dlg);
        b->setCheckable(true);
        b->setFlat(false);
        b->setFixedHeight(22);
        curveTabs->addButton(b, id);
        tabRow->addWidget(b, 1);
        return b;
    };
    QPushButton *tabPress = makeTabBtn(i18n("Pressure"), 0);
    makeTabBtn(i18n("Tilt"), 1);
    makeTabBtn(i18n("Velocity"), 2);
    tabPress->setChecked(true);
    root->addLayout(tabRow);

    KisCurveWidget *curveWidget = new KisCurveWidget(&dlg);
    curveWidget->setFixedSize(250, 155);
    curveWidget->setCurve(KisCubicCurve(m_dyn.pressureCurve.isEmpty() ? QStringLiteral("0,0;1,1;") : m_dyn.pressureCurve));
    root->addWidget(curveWidget, 0, Qt::AlignHCenter);

    // Quick CSP curve presets row
    QHBoxLayout *presetRow = new QHBoxLayout();
    presetRow->setSpacing(3);
    auto addCurvePreset = [&](const QString &lbl, const QString &curveStr) {
        QPushButton *b = new QPushButton(lbl, &dlg);
        b->setFixedHeight(21);
        presetRow->addWidget(b);
        return qMakePair(b, curveStr);
    };
    auto pLin  = addCurvePreset(i18n("Linear"), QStringLiteral("0,0;1,1;"));
    auto pSoft = addCurvePreset(i18n("Soft"),   QStringLiteral("0,0;0.3,0.65;1,1;"));
    auto pHard = addCurvePreset(i18n("Hard"),   QStringLiteral("0,0;0.7,0.35;1,1;"));
    auto pS    = addCurvePreset(i18n("S"),      QStringLiteral("0,0;0.25,0.15;0.75,0.85;1,1;"));
    auto pInv  = addCurvePreset(i18n("Invert"), QStringLiteral("0,1;1,0;"));
    root->addLayout(presetRow);

    auto syncEnabledStates = [&]() {
        slPressureMin->setEnabled(chkPressure->isChecked());
        slTiltMin->setEnabled(chkTilt->isChecked());
        lblTiltMax->setEnabled(chkTilt->isChecked());
        slTiltMax->setEnabled(chkTilt->isChecked());
        slVelocityMin->setEnabled(chkVelocity->isChecked());
        slRandomMin->setEnabled(chkRandom->isChecked());
    };
    syncEnabledStates();

    auto saveCurrentCurve = [&](int idx) {
        const QString s = curveWidget->curve().toString();
        if (idx == 0) m_dyn.pressureCurve = s;
        else if (idx == 1) m_dyn.tiltCurve = s;
        else if (idx == 2) m_dyn.velocityCurve = s;
    };

    auto loadCurve = [&](int idx) {
        const QString s = (idx == 0) ? m_dyn.pressureCurve
                        : (idx == 1) ? m_dyn.tiltCurve
                                     : m_dyn.velocityCurve;
        curveWidget->blockSignals(true);
        curveWidget->setCurve(KisCubicCurve(s.isEmpty() ? QStringLiteral("0,0;1,1;") : s));
        curveWidget->blockSignals(false);
    };

    int activeCurveIdx = 0;
    connect(curveTabs, &QButtonGroup::idClicked, &dlg, [&](int newIdx) {
        saveCurrentCurve(activeCurveIdx);
        activeCurveIdx = newIdx;
        loadCurve(newIdx);
    });

    auto emitUpdate = [&]() {
        syncEnabledStates();
        m_dyn.pressureEnabled = chkPressure->isChecked();
        m_dyn.tiltEnabled     = chkTilt->isChecked();
        m_dyn.velocityEnabled = chkVelocity->isChecked();
        m_dyn.randomEnabled   = chkRandom->isChecked();
        m_dyn.pressureMin  = slPressureMin->value();
        m_dyn.tiltMin      = slTiltMin->value();
        m_dyn.tiltMaxScale = slTiltMax->value();
        m_dyn.velocityMin  = slVelocityMin->value();
        m_dyn.randomMin    = slRandomMin->value();
        saveCurrentCurve(activeCurveIdx);
        updateVisualState();
        Q_EMIT dynamicsChanged();
    };

    connect(chkPressure, &QCheckBox::toggled, &dlg, emitUpdate);
    connect(chkTilt, &QCheckBox::toggled, &dlg, emitUpdate);
    connect(chkVelocity, &QCheckBox::toggled, &dlg, emitUpdate);
    connect(chkRandom, &QCheckBox::toggled, &dlg, emitUpdate);
    connect(slPressureMin, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), &dlg, emitUpdate);
    connect(slTiltMin, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), &dlg, emitUpdate);
    connect(slTiltMax, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), &dlg, emitUpdate);
    connect(slVelocityMin, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), &dlg, emitUpdate);
    connect(slRandomMin, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), &dlg, emitUpdate);
    connect(curveWidget, &KisCurveWidget::modified, &dlg, emitUpdate);

    for (const auto &pr : {pLin, pSoft, pHard, pS, pInv}) {
        connect(pr.first, &QPushButton::clicked, &dlg, [&, curveStr = pr.second]() {
            curveWidget->setCurve(KisCubicCurve(curveStr));
            emitUpdate();
        });
    }

    const QPoint pos = mapToGlobal(QPoint(width() + 2, 0));
    dlg.move(pos);
    dlg.exec();
}
