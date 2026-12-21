/*
 *  SPDX-FileCopyrightText: 2026
 *  SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef BRUSH_BROWSER_WIDGET_H
#define BRUSH_BROWSER_WIDGET_H

#include <QPointer>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>
#include <QWidget>

#include "BrushBrowserWidgets.h"

class BrushBrowserController;
class HotkeyGridWidget;
class KisViewManager;
class PresetDiffDialog;
class QFrame;
class QKeyEvent;
class QLabel;
class QLineEdit;
class QMenu;
class QPushButton;
class QSlider;
class QSplitter;
class QToolButton;
class QTreeWidgetItem;

class BrushBrowserWidget : public QWidget
{
    Q_OBJECT
public:
    static constexpr int kIconMin = 32;
    static constexpr int kIconMax = 192;
    static constexpr int kIconDefault = 72;

    explicit BrushBrowserWidget(BrushBrowserController *controller,
                                bool isPopout = false,
                                QWidget *parent = nullptr);

    void setViewManager(KisViewManager *vm);
    void ensureInitialized();

    void setActivePresetName(const QString &presetName, const QString &nodeId = QString());
    void toggleHotkeyPanel();
    void setHotkeyPanelVisible(bool visible, bool persist = true);
    bool isHotkeyPanelVisible() const { return m_hotkeyPanelVisible; }

    void navigate(const QString &locationId, bool pushHistory = true, bool replaceCurrent = false);
    void goBack();
    void goForward();
    void goUp();
    bool focusPreset(const QString &presetName, bool jumpFolder = true, const QString &preferredNodeId = QString());

protected:
    bool eventFilter(QObject *obj, QEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void showEvent(QShowEvent *event) override;

private Q_SLOTS:
    void refreshUi(const QStringList &selectNodeIds = QStringList());
    void onStoreChanged();
    void onControllerSettingsChanged();
    void onPresetClicked(const QString &presetName, const QString &nodeId);
    void onPresetDoubleClicked(const QString &presetName);
    void onHandleDropOnFolder(const QString &targetFolderId, const BrushDragPayload &payload, bool isCopy);
    void onHandleDropAtIndex(int insertIndex, const BrushDragPayload &payload, bool isCopy);
    void onSplitterMoved(int pos, int index);
    void onSearchChanged(const QString &text);
    void onSearchScopeToggled(bool checked);
    void onToggleSearchBar(bool checked);
    void showOverflowMenu();
    void showViewContextMenu(const QPoint &pos);
    void showTreeContextMenu(const QPoint &pos);

    // Actions
    void setSidebarVisible(bool visible);
    void setFollowActive(bool enabled);
    void setListMode(bool listMode);
    void toggleViewMode();
    void setIconSize(int size);
    void adjustIconSize(int delta);
    void actionCut(const QStringList &nodeIds = {}, const QStringList &presetNames = {});
    void actionCopy(const QStringList &nodeIds = {}, const QStringList &presetNames = {});
    void actionPaste(const QString &targetFolderId = QString(), int insertIndex = -1);
    void actionDuplicate();
    void actionNewFolder(const QString &parentId = QString());
    void actionRename(const QString &nodeId = QString(), const QString &presetName = QString(), bool resetToOriginal = false);
    void actionDelete(const QStringList &nodeIds = {}, const QStringList &presetNames = {}, bool permanent = false);
    void actionRestore();
    void actionEmptyTrash();
    void actionSortCurrentFolder();
    void actionUndo();
    void actionRedo();
    void actionRefreshPresets();
    void actionImportKritaTags();
    void actionCompareSelected();
    void actionComparePresets(const QString &presetA, const QString &presetB,
                              const QString &labelA = QString(), const QString &labelB = QString());
    void actionMarkForCompare(const QString &presetName, const QString &displayLabel = QString());
    void actionClearCompareMark();

private:
    void buildUi();
    void connectSignals();
    static QToolButton *makeToolBtn(const QString &text, const QString &tooltip, bool checkable = false, QWidget *parent = nullptr);

    bool isHandledShortcut(QObject *obj, QKeyEvent *event) const;
    bool handleKeyPress(QObject *obj, QKeyEvent *event);

    QString locationTitle(const QString &locId) const;
    QString folderPathLabel(const QString &folderId) const;
    void updateNavButtons();
    void refreshBreadcrumb();
    void refreshSidebar();
    void populateTreeChildren(QTreeWidgetItem *parentItem, const QString &folderId, const QSet<QString> &expanded);
    QPair<QVector<BrowserEntry>, bool> buildEntries() const;
    QVector<BrowserEntry> buildSearchEntries(const QString &query) const;
    void refreshMainView(const QStringList &selectNodeIds = QStringList());
    void updateStatus();
    void updateSidebarButtonStyle();
    void updateHotkeyButtonStyle();
    void updateFollowButtonStyle();

    QVector<BrowserEntry> selectedEntries() const;
    QPair<QStringList, QStringList> selectedPayload() const;
    bool hasClipboard() const;
    void clearClipboard();
    void selectAndScrollRow(int row, QAbstractItemView::ScrollHint hint);
    void activateCurrentSelection();
    void revealNode(const QString &nodeId);
    void addPinIconSubmenu(QMenu *menu, const QVector<BrowserEntry> &presetEntries);
    void addAssignHotkeySubmenu(QMenu *menu, const QString &presetName, const QString &nodeId = QString());
    void setEntriesIcon(const QVector<BrowserEntry> &entries, const QString &iconId);
    void saveStoreWithFeedback();

    BrushBrowserController *m_controller = nullptr;
    QPointer<KisViewManager> m_viewManager;
    bool m_isPopout = false;
    bool m_initialized = false;

    // Navigation state
    QString m_currentLocation;
    QStringList m_history;
    int m_histPos = 0;

    // Local view state (synced from controller)
    bool m_listMode = false;
    int m_iconSize = kIconDefault;
    bool m_sidebarVisible = true;
    int m_lastSidebarWidth = 150;
    bool m_followActive = true;
    bool m_hotkeyPanelVisible = false;
    int m_lastHotkeyHeight = 360;
    bool m_searchActive = false;
    bool m_searchGlobal = true;

    // Clipboard state
    enum ClipMode { ClipNone, ClipCut, ClipCopy };
    ClipMode m_clipMode = ClipNone;
    QStringList m_clipNodeIds;
    QStringList m_clipPresetNames;

    // Compare state
    QString m_compareMarkPreset;
    QString m_compareMarkLabel;
    QPointer<PresetDiffDialog> m_diffDialog;

    // Widgets
    QSplitter *m_vSplitter = nullptr;
    HotkeyGridWidget *m_hotkeyGrid = nullptr;

    QToolButton *m_btnSidebar = nullptr;
    QToolButton *m_btnBack = nullptr;
    QToolButton *m_btnForward = nullptr;
    QToolButton *m_btnUp = nullptr;
    BreadcrumbBar *m_breadcrumb = nullptr;
    QToolButton *m_btnHotkeys = nullptr;
    QToolButton *m_btnFollow = nullptr;
    QToolButton *m_btnNewFolder = nullptr;
    QToolButton *m_btnViewMode = nullptr;
    QToolButton *m_btnSearch = nullptr;
    QToolButton *m_btnReload = nullptr;
    QToolButton *m_btnMenu = nullptr;

    QFrame *m_searchBar = nullptr;
    QLineEdit *m_searchEdit = nullptr;
    QPushButton *m_btnSearchScope = nullptr;

    QSplitter *m_hSplitter = nullptr;
    FolderTreeWidget *m_tree = nullptr;
    BrushListModel *m_model = nullptr;
    BrushItemDelegate *m_delegate = nullptr;
    BrushListView *m_listView = nullptr;

    QLabel *m_statusLabel = nullptr;
    QSlider *m_zoomSlider = nullptr;
    QLabel *m_zoomLabel = nullptr;
};

#endif // BRUSH_BROWSER_WIDGET_H
