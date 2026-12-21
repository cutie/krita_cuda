/*
 *  SPDX-FileCopyrightText: 2026
 *  SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef HOTKEY_GRID_WIDGET_H
#define HOTKEY_GRID_WIDGET_H

#include <QPoint>
#include <QString>
#include <QWidget>
#include <array>

#include "BrushBrowserStore.h"
#include "BrushBrowserWidgets.h"

class BrushBrowserController;
class QLabel;
class QPushButton;
class QToolButton;

class HotkeySlotButton : public QWidget
{
    Q_OBJECT
public:
    explicit HotkeySlotButton(int slot, BrushBrowserController *controller, QWidget *parent = nullptr);

    int slot() const { return m_slot; }
    void setActiveBrush(bool active);
    void setArmed(bool armed);
    void setDropHover(bool hover);
    void refreshVisuals();

    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

Q_SIGNALS:
    void slotClicked(int slot);
    void slotDoubleClicked(int slot);
    void slotClearRequested(int slot);
    void slotContextMenuRequested(int slot, const QPoint &globalPos);
    void slotSwapRequested(int srcSlot, int dstSlot);
    void presetsDroppedOnSlot(int startSlot, const QStringList &presetNames, const QStringList &nodeIds);

protected:
    void paintEvent(QPaintEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void enterEvent(QEnterEvent *event) override;
    void leaveEvent(QEvent *event) override;
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dragLeaveEvent(QDragLeaveEvent *event) override;
    void dropEvent(QDropEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;

private:
    int m_slot = 0;
    BrushBrowserController *m_controller = nullptr;
    bool m_isActiveBrush = false;
    bool m_isArmed = false;
    bool m_isHovered = false;
    bool m_isDropHover = false;
    QPoint m_pressPos;
    bool m_pressed = false;
    bool m_dragStarted = false;
};

class HotkeyGridWidget : public QWidget
{
    Q_OBJECT
public:
    explicit HotkeyGridWidget(BrushBrowserController *controller, bool showPopoutButton, QWidget *parent = nullptr);

    int armedSlot() const { return m_armedSlot; }
    void armSlot(int slot);
    void disarmSlot();
    void setActivePresetName(const QString &presetName);
    void setCompareMarkLabel(const QString &presetName, const QString &displayLabel);
    void refreshAll();

Q_SIGNALS:
    void armedSlotChanged(int slot);
    void activatePresetRequested(const QString &presetName, const QString &nodeId);
    void revealPresetRequested(const QString &presetName, const QString &nodeId);
    void editPresetRequested(const QString &presetName);
    void markForCompareRequested(const QString &presetName, const QString &displayLabel);
    void compareWithMarkRequested(const QString &presetName, const QString &displayLabel);
    void assignCurrentBrushRequested(int slot);
    void popoutRequested();

private Q_SLOTS:
    void onSlotClicked(int slot);
    void onSlotDoubleClicked(int slot);
    void onSlotClear(int slot);
    void onSlotSwap(int srcSlot, int dstSlot);
    void onPresetsDropped(int startSlot, const QStringList &presetNames, const QStringList &nodeIds);
    void onSlotContextMenu(int slot, const QPoint &globalPos);
    void showSettingsMenu();
    void renameRow(int row);

private:
    void buildUi(bool showPopoutButton);
    void updateToolbar();
    void updateRowHeaders();

    BrushBrowserController *m_controller = nullptr;
    int m_armedSlot = -1;
    QString m_activePresetName;
    QString m_compareMarkPreset;
    QString m_compareMarkLabel;

    QLabel *m_statusBanner = nullptr;
    QToolButton *m_btnAssignCurrent = nullptr;
    QToolButton *m_btnClear = nullptr;
    QToolButton *m_btnUndo = nullptr;
    QToolButton *m_btnRedo = nullptr;
    QToolButton *m_btnSettings = nullptr;
    QToolButton *m_btnPopout = nullptr;

    std::array<QPushButton *, BrushBrowserStore::kHotkeyRows> m_rowHeaders{};
    std::array<HotkeySlotButton *, BrushBrowserStore::kHotkeySlots> m_cells{};
};

#endif // HOTKEY_GRID_WIDGET_H
