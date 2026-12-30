/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef XSHEET_DOCKER_H
#define XSHEET_DOCKER_H

#include <QDockWidget>
#include <QLineEdit>
#include <QPointer>
#include <QScrollArea>
#include <QTimer>
#include <QVector>
#include <QWidget>

#include <KoCanvasObserverBase.h>
#include <kis_canvas2.h>
#include <kis_types.h>

class KisViewManager;
class KisSpriteLayer;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QPushButton;
class QToolButton;

/**
 * OpenToonz-style Vertical Xsheet (Exposure Sheet) grid widget:
 *  - Rows = frames top-to-bottom (0, 1, 2, ...)
 *  - Columns = scene layers left-to-right (bottom-to-top in Krita stack, excluding __Levels__)
 *  - Vertical hold lines, drawing labels, pose-key diamonds, inline cell-number editing,
 *    Smart-Tab extender handle (drag to extend / Ctrl+drag to cycle), and drag-and-drop
 *    exposure from the Level Docker.
 */
class XsheetGridWidget : public QWidget
{
    Q_OBJECT
public:
    explicit XsheetGridWidget(QWidget *parent = nullptr);

    void setCanvas(KisCanvas2 *canvas);
    void rebuildColumns();
    void updateGeometrySize();

    static constexpr int GUTTER_W = 46;
    static constexpr int HEADER_H = 54;
    static constexpr int COL_W = 84;
    static constexpr int ROW_H = 20;

protected:
    void paintEvent(QPaintEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dragMoveEvent(QDragMoveEvent *event) override;
    void dragLeaveEvent(QDragLeaveEvent *event) override;
    void dropEvent(QDropEvent *event) override;

private:
    KisImageSP image() const;
    KisViewManager *viewManager() const;
    int totalRows() const;
    int rowAtY(int y) const;
    int colAtX(int x) const;
    QRect cellRect(int row, int col) const;
    QRect extenderHandleRect() const;

    void selectCell(int row, int col, bool extendRange);
    void beginInlineEdit(int row, int col);
    void commitInlineEdit();
    void cancelInlineEdit();
    void applyExtenderDrag(int targetRow, bool cycleMode);

    QPointer<KisCanvas2> m_canvas;
    QVector<KisNodeSP> m_columns;

    int m_selCol {-1};
    int m_selRowStart {-1};
    int m_selRowEnd {-1};
    bool m_scrubbingGutter {false};
    bool m_selectingCells {false};
    bool m_draggingExtender {false};
    int m_extenderTargetRow {-1};

    // Drag-and-drop preview highlight
    int m_dropRow {-1};
    int m_dropCol {-1};

    // Inline cell rename / drawing substitution editor
    QLineEdit *m_inlineEdit {nullptr};
    int m_editRow {-1};
    int m_editCol {-1};
};

class XsheetDock : public QDockWidget, public KoCanvasObserverBase
{
    Q_OBJECT
public:
    XsheetDock();
    QString observerName() override { return QStringLiteral("XsheetDock"); }
    void setCanvas(KoCanvasBase *canvas) override;
    void unsetCanvas() override;

protected:
    void showEvent(QShowEvent *event) override;

private:
    void scheduleRefresh();
    void refreshNow();
    void refreshStagePanel();
    KisSpriteLayer *activeColumnSprite() const;
    int currentTime() const;
    void undoable(const KUndo2MagicString &title, const std::function<void(KUndo2Command *)> &fn);
    void onPoseEdited(const QString &channelId, qreal value);
    void onFlip(bool horizontal);
    void onSetPivot(const QPointF &pivot);
    void onSetInterpolation(int mode);
    void onSetCurveStep(int index);
    void onParentChanged();

    QPointer<KisCanvas2> m_canvas;
    QScrollArea *m_scroll {nullptr};
    XsheetGridWidget *m_grid {nullptr};
    QTimer m_refreshTimer;
    bool m_dirtyWhileHidden {false};
    bool m_updatingStage {false};

    // Collapsible OpenToonz Stage / Column inspector drawer
    QToolButton *m_stageToggle {nullptr};
    QWidget *m_stagePanel {nullptr};
    QLabel *m_stageHint {nullptr};
    QWidget *m_stageForm {nullptr};
    QLabel *m_stageFrameLabel {nullptr};
    QDoubleSpinBox *m_x {nullptr};
    QDoubleSpinBox *m_y {nullptr};
    QDoubleSpinBox *m_rotation {nullptr};
    QDoubleSpinBox *m_scale {nullptr};
    QToolButton *m_flipH {nullptr};
    QToolButton *m_flipV {nullptr};
    QDoubleSpinBox *m_pivotX {nullptr};
    QDoubleSpinBox *m_pivotY {nullptr};
    QToolButton *m_pivotCentre {nullptr};
    QComboBox *m_interp {nullptr};
    QComboBox *m_step {nullptr};
    QComboBox *m_sampling {nullptr};
    QComboBox *m_parentPeg {nullptr};
    QComboBox *m_parentHook {nullptr};
    QPushButton *m_keyBtn {nullptr};
    QPushButton *m_clearBtn {nullptr};
};

#endif // XSHEET_DOCKER_H
