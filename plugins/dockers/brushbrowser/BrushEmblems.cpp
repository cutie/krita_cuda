/*
 *  SPDX-FileCopyrightText: 2026
 *  SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "BrushEmblems.h"

#include <QFont>
#include <QFontMetrics>
#include <QHash>
#include <QPainterPath>
#include <QPen>
#include <QPixmap>
#include <cmath>

namespace BrushEmblems {

const QVector<PresetEmblemSpec> &allEmblems()
{
    static const QVector<PresetEmblemSpec> kEmblems = {
        {QStringLiteral("star"),     QStringLiteral("Favorite"),     QStringLiteral("★"), QColor("#eab308"), QColor("#18181b")},
        {QStringLiteral("heart"),    QStringLiteral("Love"),         QStringLiteral("♥"), QColor("#ef4444"), QColor("#ffffff")},
        {QStringLiteral("spark"),    QStringLiteral("Highlight"),    QStringLiteral("✦"), QColor("#06b6d4"), QColor("#082f49")},
        {QStringLiteral("pencil"),   QStringLiteral("Sketch / Ink"), QStringLiteral("✎"), QColor("#3b82f6"), QColor("#ffffff")},
        {QStringLiteral("drop"),     QStringLiteral("Blend"),        QStringLiteral("◈"), QColor("#6366f1"), QColor("#ffffff")},
        {QStringLiteral("eraser"),   QStringLiteral("Eraser"),       QStringLiteral("◧"), QColor("#ec4899"), QColor("#ffffff")},
        {QStringLiteral("check"),    QStringLiteral("Main"),         QStringLiteral("✓"), QColor("#22c55e"), QColor("#052e16")},
        {QStringLiteral("flag"),     QStringLiteral("Pin"),          QStringLiteral("⚑"), QColor("#f97316"), QColor("#18181b")},
        {QStringLiteral("sun"),      QStringLiteral("Warm / Light"), QStringLiteral("☀"), QColor("#f59e0b"), QColor("#18181b")},
        {QStringLiteral("moon"),     QStringLiteral("Cool / Shade"), QStringLiteral("☾"), QColor("#8b5cf6"), QColor("#ffffff")},
        {QStringLiteral("snow"),     QStringLiteral("Soft / Air"),   QStringLiteral("❄"), QColor("#14b8a6"), QColor("#042f2e")},
        {QStringLiteral("scissors"), QStringLiteral("Sharp / Cut"),  QStringLiteral("✂"), QColor("#84cc16"), QColor("#1a2e05")},
        {QStringLiteral("diamond"),  QStringLiteral("Texture"),      QStringLiteral("◆"), QColor("#d946ef"), QColor("#ffffff")},
        {QStringLiteral("triangle"), QStringLiteral("Experimental"), QStringLiteral("▲"), QColor("#facc15"), QColor("#18181b")},
        {QStringLiteral("bolt"),     QStringLiteral("Warp / FX"),    QStringLiteral("⚡"), QColor("#fb7185"), QColor("#18181b")},
        {QStringLiteral("cross"),    QStringLiteral("WIP / Avoid"),  QStringLiteral("✕"), QColor("#64748b"), QColor("#ffffff")},
    };
    return kEmblems;
}

const PresetEmblemSpec *findEmblem(const QString &iconId)
{
    if (iconId.isEmpty()) {
        return nullptr;
    }
    static QHash<QString, int> s_index;
    if (s_index.isEmpty()) {
        const auto &list = allEmblems();
        for (int i = 0; i < list.size(); ++i) {
            s_index.insert(list[i].id, i);
        }
    }
    auto it = s_index.constFind(iconId);
    if (it == s_index.constEnd()) {
        return nullptr;
    }
    return &allEmblems()[it.value()];
}

void drawPresetEmblem(QPainter *painter, const QRect &badgeRect, const QString &iconId)
{
    const PresetEmblemSpec *spec = findEmblem(iconId);
    if (!spec || badgeRect.width() < 8) {
        return;
    }
    painter->save();
    painter->setRenderHint(QPainter::Antialiasing, true);
    painter->setBrush(spec->bg);
    painter->setPen(QPen(QColor(12, 14, 18, 235), 1.3));
    painter->drawEllipse(badgeRect);

    QFont font = painter->font();
    font.setBold(true);
    font.setPixelSize(qMax(8, int(std::lround(badgeRect.height() * 0.66))));
    painter->setFont(font);
    painter->setPen(spec->fg);
    painter->drawText(badgeRect, Qt::AlignCenter, spec->glyph);
    painter->restore();
}

QIcon makePresetEmblemIcon(const QString &iconId, int size)
{
    QPixmap pm(size, size);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    drawPresetEmblem(&p, QRect(1, 1, size - 2, size - 2), iconId);
    p.end();
    return QIcon(pm);
}

void drawFolderIcon(QPainter *painter, const QRect &rect, int count, bool highlighted)
{
    painter->save();
    painter->setRenderHint(QPainter::Antialiasing, true);

    const int w = rect.width();
    const int h = rect.height();
    const int x = rect.x();
    const int y = rect.y();
    const int pad = qMax(2, int(qMin(w, h) * 0.08));
    const int fx = x + pad;
    const int fy = y + pad + int(h * 0.06);
    const int fw = w - 2 * pad;
    const int fh = h - 2 * pad - int(h * 0.08);
    const int tabW = int(fw * 0.44);
    const int tabH = qMax(6, int(fh * 0.18));
    const int rad = qMax(3, int(qMin(fw, fh) * 0.10));

    const QColor backColor = highlighted ? QColor("#4d7fb8") : QColor("#3f6794");
    const QColor frontColor = highlighted ? QColor("#6ba4e6") : QColor("#5485bd");
    const QColor borderColor = highlighted ? QColor("#9cc7f7") : QColor("#2c4869");

    QPainterPath backPath;
    backPath.moveTo(fx, fy + tabH);
    backPath.lineTo(fx, fy + rad);
    backPath.quadTo(fx, fy, fx + rad, fy);
    backPath.lineTo(fx + tabW - rad, fy);
    backPath.quadTo(fx + tabW, fy, fx + tabW + 4, fy + tabH);
    backPath.lineTo(fx + fw - rad, fy + tabH);
    backPath.quadTo(fx + fw, fy + tabH, fx + fw, fy + tabH + rad);
    backPath.lineTo(fx + fw, fy + fh - rad);
    backPath.quadTo(fx + fw, fy + fh, fx + fw - rad, fy + fh);
    backPath.lineTo(fx + rad, fy + fh);
    backPath.quadTo(fx, fy + fh, fx, fy + fh - rad);
    backPath.closeSubpath();

    painter->fillPath(backPath, backColor);
    painter->setPen(QPen(borderColor, 1.0));
    painter->drawPath(backPath);

    const int flapTop = fy + tabH + qMax(2, int(fh * 0.06));
    const QRect flapRect(fx, flapTop, fw, fy + fh - flapTop);
    QPainterPath flapPath;
    flapPath.addRoundedRect(flapRect, rad, rad);
    painter->fillPath(flapPath, frontColor);
    painter->setPen(QPen(borderColor, 1.0));
    painter->drawPath(flapPath);

    if (w >= 32) {
        const QString text = QString::number(count);
        QFont font = painter->font();
        font.setPointSize(qBound(7, int(h * 0.17), 10));
        font.setBold(true);
        painter->setFont(font);
        const QFontMetrics fm(font);
        const int tw = fm.horizontalAdvance(text) + 10;
        const int th = fm.height() + 2;
        const QRect pill(flapRect.center().x() - tw / 2,
                         flapRect.center().y() - th / 2,
                         tw,
                         th);
        painter->setPen(Qt::NoPen);
        painter->setBrush(QColor(20, 34, 52, 165));
        painter->drawRoundedRect(pill, th / 2.0, th / 2.0);
        painter->setPen(QColor(235, 245, 255));
        painter->drawText(pill, Qt::AlignCenter, text);
    }

    painter->restore();
}

QIcon makeSidebarIcon(bool sidebarOpen)
{
    QPixmap pm(16, 16);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing, true);
    const QColor fg = sidebarOpen ? QColor("#8ad6ff") : QColor("#b8bec8");
    p.setPen(QPen(fg, 1.3));
    p.drawRoundedRect(1, 2, 13, 11, 2, 2);
    if (sidebarOpen) {
        p.fillRect(2, 3, 4, 9, QColor(90, 185, 240, 175));
    }
    p.drawLine(6, 2, 6, 13);
    p.end();
    return QIcon(pm);
}

QIcon makeHotkeyGridIcon(bool gridOpen)
{
    QPixmap pm(16, 16);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing, true);
    const QColor fg = gridOpen ? QColor("#8ad6ff") : QColor("#b8bec8");
    p.setPen(QPen(fg, 1.2));
    p.setBrush(gridOpen ? QColor(90, 185, 240, 90) : Qt::NoBrush);
    p.drawRoundedRect(1, 2, 13, 11, 2, 2);
    // 3x2 miniature keycaps
    p.setPen(Qt::NoPen);
    p.setBrush(fg);
    for (int r = 0; r < 2; ++r) {
        for (int c = 0; c < 3; ++c) {
            p.drawRect(3 + c * 4, 4 + r * 4, 2, 2);
        }
    }
    p.end();
    return QIcon(pm);
}

} // namespace BrushEmblems
