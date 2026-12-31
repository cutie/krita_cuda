/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef OT_PALETTE_DOCKER_H
#define OT_PALETTE_DOCKER_H

#include <QDockWidget>
#include <QPointer>
#include <QTimer>

#include <KoCanvasObserverBase.h>
#include <KisLinkedPalette.h>
#include <kis_canvas2.h>
#include <kis_types.h>

class KisViewManager;
class QComboBox;
class QLabel;
class QListWidget;
class QListWidgetItem;
class QToolButton;

/**
 * OpenToonz: Palette — Linked Indexed Character Palette docker (Option B).
 *
 * - Manage named character palettes with numbered styles (#1 Line, #2 Skin, ...).
 * - Bind a palette to any Level, Sub-Xsheet, or paint layer.
 * - Single-click a swatch to paint/fill with its Style ID; double-click to live-recolor
 *   every frame of that character with zero color collisions.
 * - Create Day/Night/Sunset Palette Variants and share Studio Palettes across .kra files.
 */
class OtPaletteDock : public QDockWidget, public KoCanvasObserverBase
{
    Q_OBJECT
public:
    OtPaletteDock();
    QString observerName() override { return QStringLiteral("OtPaletteDock"); }
    void setCanvas(KoCanvasBase *canvas) override;
    void unsetCanvas() override;

protected:
    void showEvent(QShowEvent *event) override;

private:
    KisImageSP image() const;
    KisViewManager *viewManager() const;
    KisNodeSP activeTargetLevel() const;
    KisLinkedPalette currentPalette(bool *found = nullptr) const;
    int selectedStyleId() const;

    void refreshAll();
    void refreshPaletteCombo();
    void refreshVariantCombo();
    void refreshSwatches();
    void updateTargetStatus();
    void syncPaletteForActiveNode();

    void onNewPalette();
    void onRenamePalette();
    void onBindPalette();
    void onStudioMenu();
    void onPaletteComboChanged(int idx);
    void onVariantComboChanged(int idx);
    void onNewVariant();
    void onSwatchClicked(QListWidgetItem *item);
    void onSwatchDoubleClicked(QListWidgetItem *item);
    void onSwatchContextMenu(const QPoint &pos);
    void onAddStyle();
    void onEditSelectedStyleColor();
    void onDeleteSelectedStyle();
    void onIndexExistingArt();

    void editStyleColorLive(int styleId);

    QPointer<KisCanvas2> m_canvas;
    QString m_currentPaletteId;
    bool m_updating {false};
    bool m_dirtyWhileHidden {false};

    QLabel *m_targetLabel {nullptr};
    QComboBox *m_paletteCombo {nullptr};
    QToolButton *m_bindBtn {nullptr};
    QToolButton *m_studioBtn {nullptr};
    QComboBox *m_variantCombo {nullptr};
    QListWidget *m_swatchList {nullptr};
};

#endif // OT_PALETTE_DOCKER_H
