/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "OkColorWheel.h"

#include <QConicalGradient>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QtMath>
#include <algorithm>
#include <cmath>

namespace {
constexpr double kPi = 3.14159265358979323846;
}

OkColorWheel::OkColorWheel(QWidget *parent)
    : QWidget(parent)
{
    setAttribute(Qt::WA_TranslucentBackground, true);
    setMouseTracking(true);
    setMinimumSize(140, 140);
}

void OkColorWheel::setColorSpace(OkColorSpace space)
{
    if (m_space == space) return;
    m_space = space;
    m_ringDirty = true;
    m_innerDirty = true;
    update();
}

void OkColorWheel::setPickerStyle(OkPickerStyle style)
{
    if (m_style == style) return;
    m_style = style;
    m_ringDirty = true;
    m_innerDirty = true;
    update();
}

void OkColorWheel::setRingMode(OkRingMode mode)
{
    if (m_ringMode == mode) return;
    m_ringMode = mode;
    m_ringDirty = true;
    update();
}

void OkColorWheel::toggleRingMode()
{
    setRingMode(m_ringMode == OkRingMode::Hue ? OkRingMode::Lightness : OkRingMode::Hue);
}

void OkColorWheel::setRingWidthPercent(int pct)
{
    pct = std::clamp(pct, 5, 30);
    if (m_ringWidthPct == pct) return;
    m_ringWidthPct = pct;
    m_ringDirty = true;
    m_innerDirty = true;
    update();
}

void OkColorWheel::setColor(double v1, double v2, double v3)
{
    const bool v1Changed = std::abs(m_v1 - v1) > 0.05;
    const bool v2Changed = std::abs(m_v2 - v2) > 0.05;
    const bool v3Changed = std::abs(m_v3 - v3) > 0.05;
    if (!v1Changed && !v2Changed && !v3Changed) return;

    m_v1 = v1;
    m_v2 = v2;
    m_v3 = v3;

    if (m_style == OkPickerStyle::RingSquare) {
        if (m_space == OkColorSpace::OkLab) {
            if (v1Changed) m_ringDirty = true;
            if (v3Changed) m_innerDirty = true;
        } else {
            if (v1Changed) m_innerDirty = true;
            if (v3Changed && m_ringMode == OkRingMode::Hue) m_ringDirty = true;
            if (v1Changed && m_ringMode == OkRingMode::Lightness) m_ringDirty = true;
        }
    } else {
        // Disc + outer lightness ring
        if (v3Changed) m_innerDirty = true;
        if (v1Changed || v2Changed) m_ringDirty = true;
    }
    update();
}

OkColorWheel::Geometry OkColorWheel::computeGeometry() const
{
    Geometry g;
    const int side = std::min(width(), height());
    g.cx = width() * 0.5;
    g.cy = height() * 0.5;
    g.outerR = std::max(10.0, side * 0.5 - 4.0);
    const double ringW = std::max(8.0, g.outerR * 2.0 * (m_ringWidthPct / 100.0));
    g.innerR = std::max(6.0, g.outerR - ringW);

    const double inscribed = (g.innerR - 4.0) * std::sqrt(2.0);
    g.sqSize = std::max(16.0, inscribed);
    g.sqLeft = g.cx - g.sqSize * 0.5;
    g.sqTop = g.cy - g.sqSize * 0.5;
    return g;
}

void OkColorWheel::rebuildRingImage()
{
    m_ringDirty = false;
    const int w = width();
    const int h = height();
    if (w < 4 || h < 4) return;

    const Geometry g = computeGeometry();
    m_ringImage = QImage(w, h, QImage::Format_ARGB32_Premultiplied);
    m_ringImage.fill(Qt::transparent);

    QPainter p(&m_ringImage);
    p.setRenderHint(QPainter::Antialiasing, true);

    const QPointF center(g.cx, g.cy);
    const int numSamples = 144;
    QConicalGradient grad(center, 0.0);

    if (m_style == OkPickerStyle::DiscSlider) {
        // Outer ring = Lightness: top (90 deg) = 100, bottom (270 deg) = 0
        for (int i = 0; i <= numSamples; ++i) {
            const double frac = double(i) / numSamples;
            const double angleDeg = frac * 360.0;
            const double distFromTop = std::abs(std::fmod(angleDeg - 90.0 + 540.0, 360.0) - 180.0);
            const double lv = std::clamp(100.0 * (1.0 - distFromTop / 180.0), 0.0, 100.0);
            const OkRGB rgb = (m_space == OkColorSpace::OkLab)
                                  ? OkColor::spaceToSrgb(OkColorSpace::OkLab, lv, 0.0, 0.0)
                                  : OkColor::spaceToSrgb(m_space, m_v1, m_v2, lv);
            grad.setColorAt(frac, OkColor::toQColor(rgb));
        }
    } else {
        for (int i = 0; i <= numSamples; ++i) {
            const double frac = double(i) / numSamples;
            const double angleDeg = frac * 360.0;
            OkRGB rgb;
            if (m_ringMode == OkRingMode::Hue) {
                if (m_space == OkColorSpace::OkLab) {
                    const double rad = angleDeg * (kPi / 180.0);
                    const double a = 0.15 * std::cos(rad);
                    const double b = 0.15 * std::sin(rad);
                    const OkRGB lin = OkColor::oklabToLinear(m_v1 / 100.0, a, b);
                    rgb = {OkColor::clamp01(OkColor::linearToSrgb(lin.r)),
                           OkColor::clamp01(OkColor::linearToSrgb(lin.g)),
                           OkColor::clamp01(OkColor::linearToSrgb(lin.b))};
                } else {
                    const double lv = std::clamp(m_v3, 12.0, 92.0);
                    rgb = OkColor::spaceToSrgb(m_space, angleDeg, 100.0, lv);
                }
            } else {
                const double lv = frac * 100.0;
                if (m_space == OkColorSpace::OkLab) {
                    rgb = OkColor::spaceToSrgb(OkColorSpace::OkLab, lv, 0.0, 0.0);
                } else {
                    rgb = OkColor::spaceToSrgb(m_space, m_v1, 0.0, lv);
                }
            }
            grad.setColorAt(frac, OkColor::toQColor(rgb));
        }
    }

    QPainterPath annulus;
    annulus.addEllipse(center, g.outerR, g.outerR);
    QPainterPath hole;
    hole.addEllipse(center, g.innerR, g.innerR);
    p.fillPath(annulus.subtracted(hole), grad);
    p.end();
}

void OkColorWheel::rebuildInnerImage()
{
    m_innerDirty = false;
    const Geometry g = computeGeometry();

    if (m_style == OkPickerStyle::RingSquare) {
        constexpr int N = 64;
        QImage low(N, N, QImage::Format_ARGB32);
        for (int y = 0; y < N; ++y) {
            QRgb *row = reinterpret_cast<QRgb *>(low.scanLine(y));
            const double yRatio = double(y) / (N - 1);
            for (int x = 0; x < N; ++x) {
                const double xRatio = double(x) / (N - 1);
                OkRGB rgb;
                if (m_space == OkColorSpace::OkLab) {
                    const double a = (xRatio - 0.5) * 0.8;
                    const double b = (m_v3 / 128.0) * 0.4;
                    const double L = 1.0 - yRatio;
                    const OkRGB lin = OkColor::oklabToLinear(L, a, b);
                    rgb = {OkColor::clamp01(OkColor::linearToSrgb(lin.r)),
                           OkColor::clamp01(OkColor::linearToSrgb(lin.g)),
                           OkColor::clamp01(OkColor::linearToSrgb(lin.b))};
                } else {
                    rgb = OkColor::spaceToSrgb(m_space, m_v1, xRatio * 100.0, (1.0 - yRatio) * 100.0);
                }
                row[x] = qRgba(int(rgb.r * 255.0 + 0.5),
                               int(rgb.g * 255.0 + 0.5),
                               int(rgb.b * 255.0 + 0.5), 255);
            }
        }
        const int sz = std::max(16, int(std::round(g.sqSize)));
        m_innerImage = low.scaled(sz, sz, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    } else {
        // Hue + Saturation disc
        constexpr int N = 128;
        const double half = (N - 1) * 0.5;
        QImage low(N, N, QImage::Format_ARGB32);
        low.fill(0);
        for (int y = 0; y < N; ++y) {
            QRgb *row = reinterpret_cast<QRgb *>(low.scanLine(y));
            const double dy = y - half;
            for (int x = 0; x < N; ++x) {
                const double dx = x - half;
                const double dist = std::hypot(dx, dy);
                if (dist <= half) {
                    double angle = std::atan2(-dy, dx);
                    if (angle < 0.0) angle += 2.0 * kPi;
                    const double hue = angle * (180.0 / kPi);
                    const double sat = (dist / half) * 100.0;
                    const OkRGB rgb = (m_space == OkColorSpace::OkLab)
                                          ? OkColor::spaceToSrgb(OkColorSpace::OkHSL, hue, sat, m_v1)
                                          : OkColor::spaceToSrgb(m_space, hue, sat, m_v3);
                    const double alpha = (dist > half - 1.0) ? std::clamp(half - dist + 1.0, 0.0, 1.0) : 1.0;
                    row[x] = qRgba(int(rgb.r * 255.0 + 0.5),
                                   int(rgb.g * 255.0 + 0.5),
                                   int(rgb.b * 255.0 + 0.5),
                                   int(alpha * 255.0 + 0.5));
                }
            }
        }
        const int discDiam = std::max(16, int(std::round((g.innerR - 4.0) * 2.0)));
        m_innerImage = low.scaled(discDiam, discDiam, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    }
}

void OkColorWheel::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    m_ringDirty = true;
    m_innerDirty = true;
}

void OkColorWheel::paintEvent(QPaintEvent * /*event*/)
{
    if (m_ringDirty || m_ringImage.size() != size()) {
        rebuildRingImage();
    }
    if (m_innerDirty || m_innerImage.isNull()) {
        rebuildInnerImage();
    }

    const Geometry g = computeGeometry();
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    p.drawImage(0, 0, m_ringImage);

    auto drawMarker = [&](const QPointF &pt, double r) {
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(QColor(0, 0, 0, 220), 2.5));
        p.drawEllipse(pt, r + 1.0, r + 1.0);
        p.setPen(QPen(QColor(255, 255, 255, 240), 2.0));
        p.drawEllipse(pt, r, r);
    };

    const double midR = 0.5 * (g.innerR + g.outerR);

    if (m_style == OkPickerStyle::RingSquare) {
        p.drawImage(QRectF(g.sqLeft, g.sqTop, g.sqSize, g.sqSize), m_innerImage);
        p.setPen(QPen(QColor(0, 0, 0, 160), 1.0));
        p.setBrush(Qt::NoBrush);
        p.drawRect(QRectF(g.sqLeft, g.sqTop, g.sqSize, g.sqSize));

        // Ring marker
        double ringAngleDeg = 0.0;
        if (m_ringMode == OkRingMode::Hue) {
            ringAngleDeg = (m_space == OkColorSpace::OkLab)
                               ? (std::atan2(m_v3, m_v2) * (180.0 / kPi))
                               : m_v1;
        } else {
            const double lv = (m_space == OkColorSpace::OkLab) ? m_v1 : m_v3;
            ringAngleDeg = (lv / 100.0) * 360.0;
        }
        const double rad = ringAngleDeg * (kPi / 180.0);
        drawMarker(QPointF(g.cx + midR * std::cos(rad), g.cy - midR * std::sin(rad)), 5.0);

        // Square marker
        double sx = 0.0, sy = 0.0;
        if (m_space == OkColorSpace::OkLab) {
            sx = std::clamp((m_v2 / 256.0) + 0.5, 0.0, 1.0);
            sy = std::clamp(1.0 - (m_v1 / 100.0), 0.0, 1.0);
        } else {
            sx = std::clamp(m_v2 / 100.0, 0.0, 1.0);
            sy = std::clamp(1.0 - (m_v3 / 100.0), 0.0, 1.0);
        }
        drawMarker(QPointF(g.sqLeft + sx * g.sqSize, g.sqTop + sy * g.sqSize), 6.0);
    } else {
        const double discR = g.innerR - 4.0;
        p.drawImage(QRectF(g.cx - discR, g.cy - discR, discR * 2.0, discR * 2.0), m_innerImage);

        // Outer lightness ring marker (top = 100, bottom = 0, right half)
        const double lv = (m_space == OkColorSpace::OkLab) ? m_v1 : m_v3;
        const double ringAngleDeg = 90.0 - (1.0 - std::clamp(lv / 100.0, 0.0, 1.0)) * 180.0;
        const double rad = ringAngleDeg * (kPi / 180.0);
        drawMarker(QPointF(g.cx + midR * std::cos(rad), g.cy - midR * std::sin(rad)), 5.0);

        // Disc marker
        const double hueRad = m_v1 * (kPi / 180.0);
        const double satR = std::clamp(m_v2 / 100.0, 0.0, 1.0) * discR;
        drawMarker(QPointF(g.cx + satR * std::cos(hueRad), g.cy - satR * std::sin(hueRad)), 6.0);
    }
}

void OkColorWheel::updateFromPos(const QPointF &pos, DragTarget target)
{
    const Geometry g = computeGeometry();
    const double dx = pos.x() - g.cx;
    const double dy = pos.y() - g.cy;

    if (target == DragTarget::Ring) {
        double angle = std::atan2(-dy, dx) * (180.0 / kPi);
        if (angle < 0.0) angle += 360.0;

        if (m_style == OkPickerStyle::DiscSlider) {
            const double distFromTop = std::abs(std::fmod(angle - 90.0 + 540.0, 360.0) - 180.0);
            const double lv = std::clamp(100.0 * (1.0 - distFromTop / 180.0), 0.0, 100.0);
            if (m_space == OkColorSpace::OkLab) m_v1 = lv;
            else m_v3 = lv;
            m_innerDirty = true;
        } else if (m_ringMode == OkRingMode::Hue) {
            if (m_space == OkColorSpace::OkLab) {
                const double chroma = std::max(20.0, std::hypot(m_v2, m_v3));
                const double rad = angle * (kPi / 180.0);
                m_v2 = std::clamp(chroma * std::cos(rad), -128.0, 128.0);
                m_v3 = std::clamp(chroma * std::sin(rad), -128.0, 128.0);
                m_innerDirty = true;
            } else {
                m_v1 = angle;
                m_innerDirty = true;
            }
        } else {
            const double lv = std::clamp((angle / 360.0) * 100.0, 0.0, 100.0);
            if (m_space == OkColorSpace::OkLab) m_v1 = lv;
            else m_v3 = lv;
        }
    } else if (target == DragTarget::Inner) {
        if (m_style == OkPickerStyle::RingSquare) {
            const double sx = std::clamp((pos.x() - g.sqLeft) / g.sqSize, 0.0, 1.0);
            const double sy = std::clamp((pos.y() - g.sqTop) / g.sqSize, 0.0, 1.0);
            if (m_space == OkColorSpace::OkLab) {
                m_v2 = (sx - 0.5) * 256.0;
                m_v1 = (1.0 - sy) * 100.0;
                m_ringDirty = true;
            } else {
                m_v2 = sx * 100.0;
                m_v3 = (1.0 - sy) * 100.0;
                if (m_ringMode == OkRingMode::Hue) m_ringDirty = true;
            }
        } else {
            const double discR = std::max(1.0, g.innerR - 4.0);
            double angle = std::atan2(-dy, dx) * (180.0 / kPi);
            if (angle < 0.0) angle += 360.0;
            const double dist = std::min(discR, std::hypot(dx, dy));
            m_v1 = angle;
            m_v2 = (dist / discR) * 100.0;
            m_ringDirty = true;
        }
    }

    update();
    Q_EMIT colorChanged(m_v1, m_v2, m_v3);
    Q_EMIT valueDragging();
}

void OkColorWheel::mousePressEvent(QMouseEvent *event)
{
    if (event->button() != Qt::LeftButton) {
        QWidget::mousePressEvent(event);
        return;
    }

    const Geometry g = computeGeometry();
    const QPointF pos = event->position();
    const double dist = std::hypot(pos.x() - g.cx, pos.y() - g.cy);

    if (dist >= g.innerR - 2.0 && dist <= g.outerR + 4.0) {
        m_drag = DragTarget::Ring;
    } else if (m_style == OkPickerStyle::RingSquare) {
        if (QRectF(g.sqLeft - 4, g.sqTop - 4, g.sqSize + 8, g.sqSize + 8).contains(pos)) {
            m_drag = DragTarget::Inner;
        }
    } else if (dist < g.innerR) {
        m_drag = DragTarget::Inner;
    }

    if (m_drag != DragTarget::None) {
        updateFromPos(pos, m_drag);
        event->accept();
    } else {
        QWidget::mousePressEvent(event);
    }
}

void OkColorWheel::mouseMoveEvent(QMouseEvent *event)
{
    if (m_drag != DragTarget::None && (event->buttons() & Qt::LeftButton)) {
        updateFromPos(event->position(), m_drag);
        event->accept();
        return;
    }
    QWidget::mouseMoveEvent(event);
}

void OkColorWheel::mouseReleaseEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton && m_drag != DragTarget::None) {
        m_drag = DragTarget::None;
        Q_EMIT dragEnded();
        event->accept();
        return;
    }
    QWidget::mouseReleaseEvent(event);
}
