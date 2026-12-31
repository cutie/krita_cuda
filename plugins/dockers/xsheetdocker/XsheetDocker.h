/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef XSHEET_DOCKER_H
#define XSHEET_DOCKER_H

#include <QDockWidget>
#include <QHash>
#include <QLineEdit>
#include <QPixmap>
#include <QPointer>
#include <QScrollArea>
#include <QSet>
#include <QTimer>
#include <QVector>
#include <QWidget>

#include <KoCanvasObserverBase.h>
#include <kis_canvas2.h>
#include <kis_types.h>

class KisViewManager;
class KisSpriteLayer;
class KisTimeSpan;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QPushButton;
class QSpinBox;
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
    void clearThumbnailCache();
    void invalidateGridCache();
    void updatePlayhead();
    bool selectedRowSpan(int &startRow, int &endRow, KisNodeSP &node) const;

    static constexpr int GUTTER_W = 54;
    static constexpr int HEADER_H = 88;
    static constexpr int COL_W = 84;
    static constexpr int ROW_H = 20;

protected:
    void paintEvent(QPaintEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void leaveEvent(QEvent *event) override;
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
    QRect rowRect(int row) const;
    QRect extenderHandleRect() const;
    QRect upperExtenderHandleRect() const;
    QRect moveHandleRect() const;
    void renderStaticGrid(QPainter &p, const QRect &clip, KisImageSP img, int rows, const KisTimeSpan &clipSpan);
    void renderPlayheadRow(QPainter &p, int row, const QRect &clip);
    void renderHeader(QPainter &p, const QRect &clip, int curTime);
    QString cachedDrawingLabel(KisImageSP img, KisNodeSP set, int drawingId) const;

    void selectCell(int row, int col, bool extendRange);
    void beginInlineEdit(int row, int col);
    void commitInlineEdit();
    void cancelInlineEdit();
    void applyExtenderDrag(int targetRow, bool cycleMode);
    void applyUpperExtenderDrag(int targetRow, bool cycleMode);
    void applyMoveCellsDrag(int deltaRows);
    QPixmap columnHeaderThumb(KisNodeSP node, int curTime);
    void scheduleHoverPreview(const QPoint &localPos);
    void showScheduledHoverPreview();
    void hideHoverPreview();

    QPointer<KisCanvas2> m_canvas;
    QVector<KisNodeSP> m_columns;

    int m_selCol {-1};
    QSet<int> m_selCols;
    int m_selRowStart {-1};
    int m_selRowEnd {-1};
    bool m_scrubbingGutter {false};
    int m_draggingRangeMarker {0}; // 0 = none, 1 = start marker, 2 = end marker
    bool m_selectingCells {false};
    bool m_draggingExtender {false};
    bool m_draggingUpperExtender {false};
    bool m_draggingMoveCells {false};
    int m_extenderTargetRow {-1};
    int m_moveAnchorRow {-1};
    int m_moveTargetDelta {0};

    // Cached column header thumbnails & debounced cell hover preview popup
    QHash<QString, QPair<quint64, QPixmap>> m_headerThumbCache;
    QHash<QString, QPixmap> m_hoverThumbCache;
    mutable QHash<QString, QList<int>> m_levelDrawingsCache;
    mutable QHash<QString, QString> m_drawingLabelCache;

    // Static backing pixmap cache for zero-cost playhead movement during playback
    QPixmap m_gridCache;
    QRect m_gridCacheRect;
    qreal m_gridCacheDpr {1.0};
    bool m_gridCacheDirty {true};
    int m_lastPlayheadRow {-1};
    QPointer<QLabel> m_hoverPopup;
    QTimer m_hoverTimer;
    int m_pendingHoverRow {-1};
    int m_pendingHoverCol {-1};
    int m_hoverRow {-1};
    int m_hoverCol {-1};
    int m_hoverDrawingId {-999};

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
    void refreshTransportBar();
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
    void stopAltPlayback();
    void toggleAltPlayback(int mode); // 1 = reverse, 2 = ping-pong
    void onRetimeStep(int step);
    void onReverseSpan();
    void onPinRangeBound(bool isStart);

    QPointer<KisCanvas2> m_canvas;
    QScrollArea *m_scroll {nullptr};
    XsheetGridWidget *m_grid {nullptr};
    QToolButton *m_prevFrameBtn {nullptr};
    QToolButton *m_revPlayBtn {nullptr};
    QToolButton *m_playBtn {nullptr};
    QToolButton *m_pingPongBtn {nullptr};
    QToolButton *m_nextFrameBtn {nullptr};
    QToolButton *m_pinStartBtn {nullptr};
    QToolButton *m_pinEndBtn {nullptr};
    QSpinBox *m_fpsSpin {nullptr};
    QLabel *m_rangeLabel {nullptr};
    QComboBox *m_stepModeCombo {nullptr};
    QTimer m_altPlayTimer;
    int m_altPlayMode {0}; // 0 = off, 1 = reverse, 2 = ping-pong
    int m_altPlayDir {-1};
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
