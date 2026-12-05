/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "OkColorSliders.h"

#include <QFontMetrics>
#include <QLinearGradient>
#include <QMouseEvent>
#include <QPainter>
#include <QPen>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>

namespace {

void drawStrokedText(QPainter &p, int x, int y, const QString &text)
{
    p.setPen(QPen(QColor(0, 0, 0, 255)));
    for (int dx = -2; dx <= 2; ++dx) {
        for (int dy = -2; dy <= 2; ++dy) {
            if (dx != 0 || dy != 0) {
                p.drawText(x + dx, y + dy, text);
            }
        }
    }
    p.setPen(QPen(QColor(255, 255, 255)));
    p.drawText(x, y, text);
}

QStringList readOrder(const QString &key, const QStringList &def)
{
    const QString s = OkColor::readSetting(key, QString());
    if (!s.isEmpty()) {
        const QStringList parts = s.split(QLatin1Char(','), Qt::SkipEmptyParts);
        bool allValid = !parts.isEmpty();
        for (const QString &c : parts) {
            if (!def.contains(c)) {
                allValid = false;
                break;
            }
        }
        if (allValid) return parts;
    }
    return def;
}

QHash<QString, bool> readVisibility()
{
    QHash<QString, bool> vis;
    const QString s = OkColor::readSetting(QStringLiteral("slider_visibility"), QString());
    if (!s.isEmpty()) {
        for (const QString &item : s.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            const int colon = item.indexOf(QLatin1Char(':'));
            if (colon > 0) {
                vis.insert(item.left(colon), item.mid(colon + 1) == QLatin1String("1"));
            }
        }
    }
    return vis;
}

} // namespace

// ---------------------------------------------------------------------------
// OkValuesTooltip
// ---------------------------------------------------------------------------

OkValuesTooltip::OkValuesTooltip(QWidget *parent)
    : QWidget(parent)
{
    setWindowFlags(Qt::ToolTip | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint
                   | Qt::WindowTransparentForInput);
    setAttribute(Qt::WA_TranslucentBackground, true);
    setAttribute(Qt::WA_TransparentForMouseEvents, true);
    setAttribute(Qt::WA_ShowWithoutActivating, true);
    setFocusPolicy(Qt::NoFocus);
    hide();
}

QFont OkValuesTooltip::valueFont() const
{
    QFont f = font();
    f.setBold(true);
    f.setPointSize(f.pointSize() + 2);
    return f;
}

void OkValuesTooltip::showValues(const QStringList &lines, const QPoint &globalPos)
{
    if (lines.isEmpty()) {
        hide();
        return;
    }
    m_lines = lines;
    const QFontMetrics fm(valueFont());
    int maxW = 0;
    for (const QString &l : m_lines) {
        maxW = std::max(maxW, fm.horizontalAdvance(l));
    }
    constexpr int pad = 3;
    const QSize targetSz(maxW + pad * 2, fm.height() * m_lines.size() + pad * 2);
    if (size() != targetSz) {
        resize(targetSz);
    }
    const QPoint targetPos(globalPos.x() + 15, globalPos.y() - height() - 10);
    if (pos() != targetPos) {
        move(targetPos);
    }
    if (!isVisible()) {
        show();
        raise();
    } else {
        update();
    }
}

void OkValuesTooltip::paintEvent(QPaintEvent * /*event*/)
{
    if (m_lines.isEmpty()) return;
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setFont(valueFont());
    const QFontMetrics fm = p.fontMetrics();
    const int lh = fm.height();
    int y = 3 + fm.ascent();
    for (const QString &line : m_lines) {
        drawStrokedText(p, 3, y, line);
        y += lh;
    }
}

// ---------------------------------------------------------------------------
// OkGradientSlider
// ---------------------------------------------------------------------------

OkGradientSlider::OkGradientSlider(const QString &channelId, const QString &label,
                                   double minVal, double maxVal, QWidget *parent)
    : QWidget(parent)
    , m_channelId(channelId)
    , m_label(label)
    , m_min(minVal)
    , m_max(maxVal)
{
    setFixedHeight(28);
    setMinimumWidth(120);
    setAttribute(Qt::WA_TranslucentBackground, true);
}

void OkGradientSlider::setValue(double v)
{
    v = std::clamp(v, m_min, m_max);
    if (std::abs(m_value - v) > 0.01) {
        m_value = v;
        update();
    }
}

void OkGradientSlider::setRange(double minVal, double maxVal)
{
    m_min = minVal;
    m_max = maxVal;
    m_value = std::clamp(m_value, m_min, m_max);
    update();
}

void OkGradientSlider::setLabel(const QString &label)
{
    if (m_label != label) {
        m_label = label;
        update();
    }
}

void OkGradientSlider::setGradientColors(const QVector<QColor> &colors)
{
    m_colors = colors;
    update();
}

void OkGradientSlider::paintEvent(QPaintEvent * /*event*/)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    constexpr int margin = 2;
    const int w = width();
    const int h = height();

    p.setPen(Qt::NoPen);
    if (!m_colors.isEmpty()) {
        QLinearGradient grad(margin, 0, w - margin, 0);
        const int n = m_colors.size();
        for (int i = 0; i < n; ++i) {
            grad.setColorAt(double(i) / std::max(1, n - 1), m_colors[i]);
        }
        p.setBrush(grad);
        p.drawRoundedRect(margin, margin, w - 2 * margin, h - 2 * margin, 4, 4);
    }

    const double ratio = (m_max > m_min) ? ((m_value - m_min) / (m_max - m_min)) : 0.0;
    const int cx = int(std::round(margin + ratio * (w - 2 * margin)));
    p.setBrush(QColor(255, 255, 255, 230));
    p.drawRoundedRect(cx - 3, margin, 6, h - 2 * margin, 2, 2);

    QFont f = p.font();
    f.setBold(true);
    f.setPointSize(f.pointSize() + 2);
    p.setFont(f);

    if (!m_label.isEmpty()) {
        drawStrokedText(p, margin + 6, h - 8, m_label);
    }

    const QString valText = (m_min < 0.0)
                                ? QString::number(m_value, 'f', 1)
                                : QString::number(int(std::round(m_value)));
    const int valW = p.fontMetrics().horizontalAdvance(valText);
    drawStrokedText(p, w - margin - valW - 6, h - 8, valText);
}

void OkGradientSlider::updateFromX(double x)
{
    constexpr double margin = 2.0;
    const double span = std::max(1.0, double(width()) - 2.0 * margin);
    const double ratio = std::clamp((x - margin) / span, 0.0, 1.0);
    m_value = m_min + ratio * (m_max - m_min);
    update();
    Q_EMIT valueChanged(m_value);
    Q_EMIT valueDragging();
}

void OkGradientSlider::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton) {
        m_dragging = true;
        updateFromX(event->position().x());
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

void OkGradientSlider::mouseMoveEvent(QMouseEvent *event)
{
    if (m_dragging && (event->buttons() & Qt::LeftButton)) {
        updateFromX(event->position().x());
        event->accept();
        return;
    }
    QWidget::mouseMoveEvent(event);
}

void OkGradientSlider::mouseReleaseEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton && m_dragging) {
        m_dragging = false;
        Q_EMIT dragEnded();
        event->accept();
        return;
    }
    QWidget::mouseReleaseEvent(event);
}

// ---------------------------------------------------------------------------
// OkColorSliders
// ---------------------------------------------------------------------------

OkColorSliders::OkColorSliders(QWidget *parent)
    : QWidget(parent)
{
    setAttribute(Qt::WA_TranslucentBackground, true);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(4);
    rebuildLayout();
}

void OkColorSliders::setColorSpace(OkColorSpace space)
{
    if (m_space == space) return;
    m_space = space;
    rebuildLayout();
    setColor(m_v1, m_v2, m_v3, m_v4);
}

void OkColorSliders::rebuildLayout()
{
    auto *layout = qobject_cast<QVBoxLayout *>(this->layout());
    while (QLayoutItem *item = layout->takeAt(0)) {
        if (QWidget *w = item->widget()) {
            w->deleteLater();
        }
        delete item;
    }
    m_sliders.clear();

    QStringList order;
    if (m_space == OkColorSpace::OkLab) {
        order = readOrder(QStringLiteral("slider_order_lab"),
                          {QStringLiteral("Lab_L"), QStringLiteral("Lab_C"),
                           QStringLiteral("Lab_a"), QStringLiteral("Lab_b")});
    } else if (m_space == OkColorSpace::OkHSV) {
        order = readOrder(QStringLiteral("slider_order_hsv"),
                          {QStringLiteral("H"), QStringLiteral("S"),
                           QStringLiteral("V"), QStringLiteral("L")});
    } else {
        order = readOrder(QStringLiteral("slider_order_hsl"),
                          {QStringLiteral("H"), QStringLiteral("S"),
                           QStringLiteral("L"), QStringLiteral("V")});
    }

    const QHash<QString, bool> vis = readVisibility();
    for (const QString &ch : order) {
        if (!vis.value(ch, true)) continue;
        QString label = ch;
        double minV = 0.0, maxV = 100.0;
        if (ch == QLatin1String("H")) { label = QStringLiteral("H"); maxV = 360.0; }
        else if (ch == QLatin1String("S")) { label = QStringLiteral("S"); }
        else if (ch == QLatin1String("L")) { label = QStringLiteral("L"); }
        else if (ch == QLatin1String("V")) { label = QStringLiteral("V"); }
        else if (ch == QLatin1String("Lab_L")) { label = QStringLiteral("L"); }
        else if (ch == QLatin1String("Lab_C")) { label = QStringLiteral("C"); }
        else if (ch == QLatin1String("Lab_a")) { label = QStringLiteral("a"); minV = -128.0; maxV = 128.0; }
        else if (ch == QLatin1String("Lab_b")) { label = QStringLiteral("b"); minV = -128.0; maxV = 128.0; }

        auto *sl = new OkGradientSlider(ch, label, minV, maxV, this);
        connect(sl, &OkGradientSlider::valueChanged, this, [this, ch](double val) {
            onSliderMoved(ch, val);
        });
        connect(sl, &OkGradientSlider::valueDragging, this, &OkColorSliders::valueDragging);
        connect(sl, &OkGradientSlider::dragEnded, this, &OkColorSliders::dragEnded);
        layout->addWidget(sl);
        m_sliders.insert(ch, sl);
    }
    updateGradients();
}

void OkColorSliders::setColor(double v1, double v2, double v3, double v4)
{
    m_v1 = v1;
    m_v2 = v2;
    m_v3 = v3;
    m_v4 = v4;
    m_updating = true;

    auto setIf = [&](const QString &ch, double val) {
        if (auto *s = m_sliders.value(ch, nullptr)) {
            s->setValue(val);
        }
    };

    if (m_space == OkColorSpace::OkLab) {
        setIf(QStringLiteral("Lab_L"), v1);
        setIf(QStringLiteral("Lab_a"), v2);
        setIf(QStringLiteral("Lab_b"), v3);
        const double chroma = std::clamp(std::hypot(v2, v3) / 128.0 * 100.0, 0.0, 100.0);
        setIf(QStringLiteral("Lab_C"), chroma);
    } else if (m_space == OkColorSpace::OkHSV) {
        setIf(QStringLiteral("H"), v1);
        setIf(QStringLiteral("S"), v2);
        setIf(QStringLiteral("V"), v3);
        setIf(QStringLiteral("L"), v4);
    } else {
        setIf(QStringLiteral("H"), v1);
        setIf(QStringLiteral("S"), v2);
        setIf(QStringLiteral("L"), v3);
        setIf(QStringLiteral("V"), v4);
    }

    updateGradients();
    m_updating = false;
}

void OkColorSliders::updateGradients()
{
    constexpr int kStops = 16;
    auto buildGrad = [&](const QString &ch, auto fn) {
        auto *sl = m_sliders.value(ch, nullptr);
        if (!sl) return;
        QVector<QColor> cols;
        cols.reserve(kStops);
        for (int i = 0; i < kStops; ++i) {
            cols.append(OkColor::toQColor(fn(double(i) / (kStops - 1))));
        }
        sl->setGradientColors(cols);
    };

    if (m_space == OkColorSpace::OkLab) {
        buildGrad(QStringLiteral("Lab_L"), [&](double t) { return OkColor::spaceToSrgb(OkColorSpace::OkLab, t * 100.0, m_v2, m_v3); });
        buildGrad(QStringLiteral("Lab_a"), [&](double t) { return OkColor::spaceToSrgb(OkColorSpace::OkLab, m_v1, (t - 0.5) * 256.0, m_v3); });
        buildGrad(QStringLiteral("Lab_b"), [&](double t) { return OkColor::spaceToSrgb(OkColorSpace::OkLab, m_v1, m_v2, (t - 0.5) * 256.0); });
        const double ang = std::atan2(m_v3, m_v2);
        buildGrad(QStringLiteral("Lab_C"), [&](double t) {
            const double c = t * 128.0;
            return OkColor::spaceToSrgb(OkColorSpace::OkLab, m_v1, c * std::cos(ang), c * std::sin(ang));
        });
    } else if (m_space == OkColorSpace::OkHSV) {
        buildGrad(QStringLiteral("H"), [&](double t) { return OkColor::okhsvToSrgb(t * 360.0, m_v2, m_v3); });
        buildGrad(QStringLiteral("S"), [&](double t) { return OkColor::okhsvToSrgb(m_v1, t * 100.0, m_v3); });
        buildGrad(QStringLiteral("V"), [&](double t) { return OkColor::okhsvToSrgb(m_v1, m_v2, t * 100.0); });
        buildGrad(QStringLiteral("L"), [&](double t) { return OkColor::okhslToSrgb(m_v1, m_v2, t * 100.0); });
    } else {
        buildGrad(QStringLiteral("H"), [&](double t) { return OkColor::spaceToSrgb(m_space, t * 360.0, m_v2, m_v3); });
        buildGrad(QStringLiteral("S"), [&](double t) { return OkColor::spaceToSrgb(m_space, m_v1, t * 100.0, m_v3); });
        buildGrad(QStringLiteral("L"), [&](double t) { return OkColor::spaceToSrgb(m_space, m_v1, m_v2, t * 100.0); });
        buildGrad(QStringLiteral("V"), [&](double t) { return OkColor::okhsvToSrgb(m_v1, m_v2, t * 100.0); });
    }
}

void OkColorSliders::onSliderMoved(const QString &ch, double val)
{
    if (m_updating) return;

    if (m_space == OkColorSpace::OkLab) {
        if (ch == QLatin1String("Lab_L")) m_v1 = val;
        else if (ch == QLatin1String("Lab_a")) m_v2 = val;
        else if (ch == QLatin1String("Lab_b")) m_v3 = val;
        else if (ch == QLatin1String("Lab_C")) {
            const double ang = std::atan2(m_v3, m_v2);
            const double c = (val / 100.0) * 128.0;
            m_v2 = std::clamp(c * std::cos(ang), -128.0, 128.0);
            m_v3 = std::clamp(c * std::sin(ang), -128.0, 128.0);
        }
        updateGradients();
        Q_EMIT colorChanged(m_v1, m_v2, m_v3);
        return;
    }

    if (m_space == OkColorSpace::OkHSV) {
        if (ch == QLatin1String("L")) {
            m_v4 = val;
            Q_EMIT alternateValueChanged(val);
            return;
        }
        if (ch == QLatin1String("H")) m_v1 = val;
        else if (ch == QLatin1String("S")) m_v2 = val;
        else if (ch == QLatin1String("V")) m_v3 = val;
        updateGradients();
        Q_EMIT colorChanged(m_v1, m_v2, m_v3);
    } else {
        if (ch == QLatin1String("V")) {
            m_v4 = val;
            Q_EMIT alternateValueChanged(val);
            return;
        }
        if (ch == QLatin1String("H")) m_v1 = val;
        else if (ch == QLatin1String("S")) m_v2 = val;
        else if (ch == QLatin1String("L")) m_v3 = val;
        updateGradients();
        Q_EMIT colorChanged(m_v1, m_v2, m_v3);
    }
}
