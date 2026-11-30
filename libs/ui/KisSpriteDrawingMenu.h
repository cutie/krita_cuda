/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_SPRITE_DRAWING_MENU_H
#define KIS_SPRITE_DRAWING_MENU_H

#include "kritaui_export.h"
#include "kis_types.h"
#include "KisSpriteLayer.h"

class QMenu;
class QWidget;

/**
 * The drawing picker for sprite layers: one entry per drawing of the set
 * (thumbnail, name, the shown one checked) and "Rename Drawing...". Used by
 * the timeline's frame menu and the "Sprite: Pick Drawing" action.
 */
namespace KisSpriteDrawingMenu
{
/// Add the picker entries for `sprite` at `time` to `menu`.
KRITAUI_EXPORT void populate(QMenu *menu, KisSpriteLayerSP sprite, KisImageSP image, int time);

/// Show `drawing` from `time` on, as one undoable "Show Drawing" step.
KRITAUI_EXPORT void showDrawing(KisImageSP image, KisSpriteLayerSP sprite, int time, int drawing);

/// Ask for a new name for `drawing` of the sprite's set.
KRITAUI_EXPORT void renameDrawing(QWidget *parent, KisImageSP image, KisSpriteLayerSP sprite, int drawing);

/// "A" or "Drawing 2": the name to show for `drawing`.
KRITAUI_EXPORT QString displayName(KisImageSP image, KisSpriteLayerSP sprite, int drawing);
}

#endif
