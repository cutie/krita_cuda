/*
 *  SPDX-FileCopyrightText: 2026
 *  SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef BRUSH_EMBLEMS_H
#define BRUSH_EMBLEMS_H

#include <QColor>
#include <QIcon>
#include <QPainter>
#include <QRect>
#include <QString>
#include <QVector>

struct PresetEmblemSpec {
    QString id;
    QString label;
    QString glyph;
    QColor bg;
    QColor fg;
};

namespace BrushEmblems {

const QVector<PresetEmblemSpec> &allEmblems();
const PresetEmblemSpec *findEmblem(const QString &iconId);

void drawPresetEmblem(QPainter *painter, const QRect &badgeRect, const QString &iconId);
QIcon makePresetEmblemIcon(const QString &iconId, int size = 22);

void drawFolderIcon(QPainter *painter, const QRect &rect, int count, bool highlighted);
QIcon makeSidebarIcon(bool sidebarOpen);
QIcon makeHotkeyGridIcon(bool gridOpen);

} // namespace BrushEmblems

#endif // BRUSH_EMBLEMS_H
