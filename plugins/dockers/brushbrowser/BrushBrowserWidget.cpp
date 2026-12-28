/*
 *  SPDX-FileCopyrightText: 2026
 *  SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "BrushBrowserWidget.h"

#include "BrushBrowserController.h"
#include "BrushBrowserStore.h"
#include "BrushEmblems.h"
#include "HotkeyGridWidget.h"
#include "PresetDiffDialog.h"

#include <QAbstractItemView>
#include <QAction>
#include <QActionGroup>
#include <QColorDialog>
#include <QEvent>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QItemSelectionModel>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPushButton>
#include <QSizePolicy>
#include <QSlider>
#include <QSplitter>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidgetItem>
#include <QVBoxLayout>
#include <QWidgetAction>
#include <algorithm>

#include <KisViewManager.h>
#include <kis_config.h>
#include <kis_config_notifier.h>

BrushBrowserWidget::BrushBrowserWidget(BrushBrowserController *controller, bool isPopout, QWidget *parent)
    : QWidget(parent)
    , m_controller(controller)
    , m_isPopout(isPopout)
    , m_currentLocation(BrushBrowserStore::kRootId)
    , m_history({BrushBrowserStore::kRootId})
    , m_histPos(0)
{
    m_listMode = m_controller->listMode();
    m_iconSize = m_controller->iconSize();
    m_sidebarVisible = m_controller->sidebarVisible();
    m_followActive = m_controller->followActive();
    m_hotkeyPanelVisible = isPopout ? true : m_controller->hotkeyPanelVisible();

    buildUi();
    connectSignals();
}

QToolButton *BrushBrowserWidget::makeToolBtn(const QString &text, const QString &tooltip, bool checkable, QWidget *parent)
{
    auto *btn = new QToolButton(parent);
    btn->setText(text);
    btn->setToolTip(tooltip);
    btn->setCheckable(checkable);
    btn->setAutoRaise(true);
    btn->setFixedHeight(24);
    return btn;
}

void BrushBrowserWidget::buildUi()
{
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(4, 4, 4, 4);
    outer->setSpacing(2);

    m_vSplitter = new QSplitter(Qt::Vertical, this);
    m_vSplitter->setChildrenCollapsible(true);

    // --- Top collapsible Hotkey Grid panel ---
    m_hotkeyGrid = new HotkeyGridWidget(m_controller, /*showPopoutButton=*/!m_isPopout, m_vSplitter);
    m_hotkeyGrid->setVisible(m_hotkeyPanelVisible);
    m_hotkeyGrid->installEventFilter(this);

    // --- Bottom Brush Browser container ---
    auto *browserPane = new QWidget(m_vSplitter);
    auto *rootLayout = new QVBoxLayout(browserPane);
    rootLayout->setContentsMargins(0, 0, 0, 0);
    rootLayout->setSpacing(4);

    // Top toolbar
    auto *bar = new QHBoxLayout();
    bar->setContentsMargins(0, 0, 0, 0);
    bar->setSpacing(2);

    m_btnSidebar = makeToolBtn(QString(), QString(), true, browserPane);
    m_btnSidebar->setChecked(m_sidebarVisible);
    updateSidebarButtonStyle();
    bar->addWidget(m_btnSidebar);

    m_btnBack = makeToolBtn(QStringLiteral("◀"), QStringLiteral("Back (Alt+Left)"), false, browserPane);
    m_btnForward = makeToolBtn(QStringLiteral("▶"), QStringLiteral("Forward (Alt+Right)"), false, browserPane);
    m_btnUp = makeToolBtn(QStringLiteral("▲"), QStringLiteral("Up to parent folder (Alt+Up / Backspace)"), false, browserPane);
    bar->addWidget(m_btnBack);
    bar->addWidget(m_btnForward);
    bar->addWidget(m_btnUp);

    m_breadcrumb = new BreadcrumbBar(browserPane);
    m_breadcrumb->setMinimumWidth(24);
    m_breadcrumb->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    m_breadcrumb->installEventFilter(this);
    bar->addWidget(m_breadcrumb, 1);

    m_btnHotkeys = makeToolBtn(QString(), QString(), true, browserPane);
    m_btnHotkeys->setChecked(m_hotkeyPanelVisible);
    updateHotkeyButtonStyle();

    m_btnFollow = makeToolBtn(QStringLiteral("◎"), QString(), true, browserPane);
    m_btnFollow->setChecked(m_followActive);
    updateFollowButtonStyle();

    m_btnNewFolder = makeToolBtn(QStringLiteral("+📁"), QStringLiteral("New Folder (Ctrl+Shift+N)"), false, browserPane);
    m_btnViewMode = makeToolBtn(m_listMode ? QStringLiteral("⊞") : QStringLiteral("≡"),
                                QStringLiteral("Toggle Icon Grid / List View (Alt+1 / Alt+2)"),
                                false,
                                browserPane);
    m_btnSearch = makeToolBtn(QStringLiteral("🔍"), QStringLiteral("Search (Ctrl+F)"), true, browserPane);
    m_btnReload = makeToolBtn(QStringLiteral("⟳"), QStringLiteral("Reload brushes from disk (F5)"), false, browserPane);
    m_btnMenu = makeToolBtn(QStringLiteral("⋮"), QStringLiteral("More actions"), false, browserPane);

    for (QToolButton *b : {m_btnHotkeys, m_btnFollow, m_btnNewFolder, m_btnViewMode, m_btnSearch, m_btnReload, m_btnMenu}) {
        bar->addWidget(b);
    }
    rootLayout->addLayout(bar);

    // Collapsible search bar
    m_searchBar = new QFrame(browserPane);
    auto *searchLay = new QHBoxLayout(m_searchBar);
    searchLay->setContentsMargins(2, 0, 2, 0);
    searchLay->setSpacing(4);

    m_searchEdit = new QLineEdit(m_searchBar);
    m_searchEdit->setPlaceholderText(QStringLiteral("Search brushes, folders, or hotkey (e.g. 3N1)… (Esc to close)"));
    m_searchEdit->setClearButtonEnabled(true);
    m_searchEdit->installEventFilter(this);

    m_btnSearchScope = new QPushButton(QStringLiteral("Everywhere"), m_searchBar);
    m_btnSearchScope->setCheckable(true);
    m_btnSearchScope->setChecked(m_searchGlobal);
    m_btnSearchScope->setFixedHeight(24);
    m_btnSearchScope->setToolTip(QStringLiteral("Toggle searching all brushes vs current folder"));

    searchLay->addWidget(m_searchEdit, 1);
    searchLay->addWidget(m_btnSearchScope);
    m_searchBar->setVisible(false);
    rootLayout->addWidget(m_searchBar);

    // Main horizontal splitter (Sidebar + ListView)
    m_hSplitter = new QSplitter(Qt::Horizontal, browserPane);
    m_hSplitter->setChildrenCollapsible(true);

    m_tree = new FolderTreeWidget(m_hSplitter);
    m_tree->installEventFilter(this);
    m_tree->viewport()->installEventFilter(this);

    m_model = new BrushListModel(this);
    m_delegate = new BrushItemDelegate(
        [this](const QString &name, int sz) {
            return m_controller->registry()->thumbnailPixmap(name, sz);
        },
        this);
    m_delegate->showHotkeyBadges = m_controller->showHotkeyBadges();
    m_listView = new BrushListView(m_delegate, m_hSplitter);
    m_listView->setModel(m_model);
    m_listView->applyViewMode(m_listMode, m_iconSize);
    m_listView->installEventFilter(this);
    m_listView->viewport()->installEventFilter(this);

    m_hSplitter->addWidget(m_tree);
    m_hSplitter->addWidget(m_listView);
    m_hSplitter->setCollapsible(0, true);
    m_hSplitter->setCollapsible(1, false);
    m_hSplitter->setStretchFactor(0, 0);
    m_hSplitter->setStretchFactor(1, 1);
    m_hSplitter->setSizes({m_sidebarVisible ? m_lastSidebarWidth : 0, 420});
    m_tree->setVisible(m_sidebarVisible);

    rootLayout->addWidget(m_hSplitter, 1);

    // Bottom status bar
    auto *statusRow = new QHBoxLayout();
    statusRow->setContentsMargins(2, 0, 2, 0);
    statusRow->setSpacing(6);

    m_statusLabel = new QLabel(browserPane);
    m_statusLabel->setStyleSheet(QStringLiteral("color: rgba(190, 195, 205, 200); font-size: 11px;"));
    statusRow->addWidget(m_statusLabel, 1);

    m_zoomSlider = new QSlider(Qt::Horizontal, browserPane);
    m_zoomSlider->setRange(kIconMin, kIconMax);
    m_zoomSlider->setValue(m_iconSize);
    m_zoomSlider->setFixedWidth(110);
    m_zoomSlider->setToolTip(QStringLiteral("Zoom brush icons (or Ctrl+Scroll)"));
    statusRow->addWidget(m_zoomSlider);

    m_zoomLabel = new QLabel(QStringLiteral("%1px").arg(m_iconSize), browserPane);
    m_zoomLabel->setStyleSheet(QStringLiteral("color: rgba(190, 195, 205, 200); font-size: 11px;"));
    m_zoomLabel->setFixedWidth(36);
    m_zoomLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    statusRow->addWidget(m_zoomLabel);

    rootLayout->addLayout(statusRow);

    m_vSplitter->addWidget(m_hotkeyGrid);
    m_vSplitter->addWidget(browserPane);
    m_vSplitter->setCollapsible(0, true);
    m_vSplitter->setCollapsible(1, false);
    m_vSplitter->setStretchFactor(0, 0);
    m_vSplitter->setStretchFactor(1, 1);
    if (m_hotkeyPanelVisible) {
        m_vSplitter->setSizes({m_lastHotkeyHeight, 360});
    } else {
        m_vSplitter->setSizes({0, 600});
    }

    outer->addWidget(m_vSplitter, 1);
}

void BrushBrowserWidget::connectSignals()
{
    connect(m_btnBack, &QToolButton::clicked, this, &BrushBrowserWidget::goBack);
    connect(m_btnForward, &QToolButton::clicked, this, &BrushBrowserWidget::goForward);
    connect(m_btnUp, &QToolButton::clicked, this, &BrushBrowserWidget::goUp);
    connect(m_btnHotkeys, &QToolButton::toggled, this, [this](bool on) {
        setHotkeyPanelVisible(on, /*persist=*/!m_isPopout);
    });
    connect(m_btnFollow, &QToolButton::toggled, this, &BrushBrowserWidget::setFollowActive);
    connect(m_btnNewFolder, &QToolButton::clicked, this, [this]() { actionNewFolder(); });
    connect(m_btnSidebar, &QToolButton::toggled, this, &BrushBrowserWidget::setSidebarVisible);
    connect(m_btnViewMode, &QToolButton::clicked, this, &BrushBrowserWidget::toggleViewMode);
    connect(m_btnSearch, &QToolButton::toggled, this, &BrushBrowserWidget::onToggleSearchBar);
    connect(m_btnReload, &QToolButton::clicked, this, &BrushBrowserWidget::actionRefreshPresets);
    connect(m_btnMenu, &QToolButton::clicked, this, &BrushBrowserWidget::showOverflowMenu);

    connect(m_searchEdit, &QLineEdit::textChanged, this, &BrushBrowserWidget::onSearchChanged);
    connect(m_btnSearchScope, &QPushButton::toggled, this, &BrushBrowserWidget::onSearchScopeToggled);

    connect(m_breadcrumb, &BreadcrumbBar::folderClicked, this, [this](const QString &id) { navigate(id); });
    connect(m_breadcrumb, &BreadcrumbBar::droppedOnFolder, this, &BrushBrowserWidget::onHandleDropOnFolder);

    connect(m_tree, &FolderTreeWidget::locationSelected, this, [this](const QString &id) { navigate(id); });
    connect(m_tree, &FolderTreeWidget::droppedOnFolder, this, &BrushBrowserWidget::onHandleDropOnFolder);
    connect(m_tree, &FolderTreeWidget::customContextMenuRequested, this, &BrushBrowserWidget::showTreeContextMenu);
    connect(m_hSplitter, &QSplitter::splitterMoved, this, &BrushBrowserWidget::onSplitterMoved);

    connect(m_listView, &BrushListView::presetClicked, this, &BrushBrowserWidget::onPresetClicked);
    connect(m_listView, &BrushListView::presetDoubleClicked, this, &BrushBrowserWidget::onPresetDoubleClicked);
    connect(m_listView, &BrushListView::folderActivated, this, [this](const QString &id) { navigate(id); });
    connect(m_listView, &BrushListView::droppedOnFolder, this, &BrushBrowserWidget::onHandleDropOnFolder);
    connect(m_listView, &BrushListView::droppedAtIndex, this, &BrushBrowserWidget::onHandleDropAtIndex);
    connect(m_listView, &BrushListView::zoomDelta, this, &BrushBrowserWidget::adjustIconSize);
    connect(m_listView, &BrushListView::customContextMenuRequested, this, &BrushBrowserWidget::showViewContextMenu);
    connect(m_listView->selectionModel(), &QItemSelectionModel::selectionChanged, this, [this]() { updateStatus(); });

    connect(m_zoomSlider, &QSlider::valueChanged, this, &BrushBrowserWidget::setIconSize);

    // HotkeyGridWidget signals
    connect(m_hotkeyGrid, &HotkeyGridWidget::activatePresetRequested, this, [this](const QString &p, const QString &nid) {
        m_controller->activatePreset(m_viewManager, p, false, nid);
    });
    connect(m_hotkeyGrid, &HotkeyGridWidget::revealPresetRequested, this, [this](const QString &p, const QString &nid) {
        focusPreset(p, true, nid);
    });
    connect(m_hotkeyGrid, &HotkeyGridWidget::editPresetRequested, this, [this](const QString &p) {
        m_controller->openBrushEditor(m_viewManager, p);
    });
    connect(m_hotkeyGrid, &HotkeyGridWidget::markForCompareRequested, this, &BrushBrowserWidget::actionMarkForCompare);
    connect(m_hotkeyGrid, &HotkeyGridWidget::compareWithMarkRequested, this, [this](const QString &p, const QString &lbl) {
        if (!m_compareMarkPreset.isEmpty()) {
            actionComparePresets(m_compareMarkPreset, p, m_compareMarkLabel, lbl);
        }
    });
    connect(m_hotkeyGrid, &HotkeyGridWidget::assignCurrentBrushRequested, this, [this](int slot) {
        const QString cur = m_controller->currentPresetName(m_viewManager);
        const QString curNid = (cur == m_delegate->activePresetName) ? m_delegate->activeNodeId : QString();
        if (!cur.isEmpty() && m_controller->store()->setHotkeySlot(slot, cur, curNid)) {
            saveStoreWithFeedback();
            m_hotkeyGrid->disarmSlot();
        }
    });
    connect(m_hotkeyGrid, &HotkeyGridWidget::popoutRequested, this, [this]() {
        m_controller->openPopoutWindow(m_viewManager);
    });

    // Shared store / registry / settings signals (keeps dock & popout synced)
    connect(m_controller->store(), &BrushBrowserStore::storeChanged, this, &BrushBrowserWidget::onStoreChanged);
    connect(m_controller->registry(), &BrushPresetRegistry::presetsChanged, this, [this]() { refreshUi(); });
    connect(m_controller, &BrushBrowserController::settingsChanged, this, &BrushBrowserWidget::onControllerSettingsChanged);
    connect(m_controller, &BrushBrowserController::activePresetHintChanged, this, &BrushBrowserWidget::setActivePresetName);
}

void BrushBrowserWidget::setViewManager(KisViewManager *vm)
{
    m_viewManager = vm;
    if (m_initialized) {
        const QString cur = m_controller->currentPresetName(m_viewManager);
        if (!cur.isEmpty()) {
            setActivePresetName(cur);
        }
    }
}

void BrushBrowserWidget::ensureInitialized()
{
    if (m_initialized) {
        return;
    }
    m_initialized = true;
    m_controller->ensureLoaded();
    const QString activeName = m_controller->currentPresetName(m_viewManager);
    m_delegate->activePresetName = activeName;
    m_hotkeyGrid->setActivePresetName(activeName);
    refreshUi();
    if (m_followActive && !activeName.isEmpty()) {
        focusPreset(activeName, true);
    }
}

void BrushBrowserWidget::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    if (!m_initialized) {
        QTimer::singleShot(0, this, &BrushBrowserWidget::ensureInitialized);
    } else {
        const QString cur = m_controller->currentPresetName(m_viewManager);
        if (!cur.isEmpty()) {
            setActivePresetName(cur);
        }
    }
}

void BrushBrowserWidget::setActivePresetName(const QString &presetName, const QString &nodeId)
{
    const bool presetChanged = (presetName != m_delegate->activePresetName);
    bool nodeChanged = false;
    if (!nodeId.isEmpty()) {
        nodeChanged = (nodeId != m_delegate->activeNodeId);
        m_delegate->activeNodeId = nodeId;
    } else if (presetChanged) {
        nodeChanged = !m_delegate->activeNodeId.isEmpty();
        m_delegate->activeNodeId.clear();
    }
    if (presetChanged || nodeChanged) {
        m_delegate->activePresetName = presetName;
        m_hotkeyGrid->setActivePresetName(presetName);
        m_listView->viewport()->update();
        updateStatus();
    }
    if (m_followActive && !presetName.isEmpty() && m_initialized) {
        focusPreset(presetName, true, m_delegate->activeNodeId);
    }
}

void BrushBrowserWidget::toggleHotkeyPanel()
{
    setHotkeyPanelVisible(!m_hotkeyPanelVisible, /*persist=*/!m_isPopout);
}

void BrushBrowserWidget::setHotkeyPanelVisible(bool visible, bool persist)
{
    m_hotkeyPanelVisible = visible;
    if (!m_hotkeyPanelVisible) {
        const QList<int> sizes = m_vSplitter->sizes();
        if (!sizes.isEmpty() && sizes[0] > 80) {
            m_lastHotkeyHeight = sizes[0];
        }
        m_hotkeyGrid->disarmSlot();
        m_hotkeyGrid->setVisible(false);
    } else {
        m_hotkeyGrid->setVisible(true);
        const int total = qMax(m_vSplitter->height(), 560);
        const int h = qBound(240, m_lastHotkeyHeight, (total * 62) / 100);
        m_vSplitter->setSizes({h, qMax(140, total - h)});
        m_hotkeyGrid->refreshAll();
    }
    const bool prev = m_btnHotkeys->blockSignals(true);
    m_btnHotkeys->setChecked(m_hotkeyPanelVisible);
    m_btnHotkeys->blockSignals(prev);
    updateHotkeyButtonStyle();
    if (persist) {
        m_controller->setHotkeyPanelVisible(m_hotkeyPanelVisible);
    }
}

void BrushBrowserWidget::onStoreChanged()
{
    if (m_initialized) {
        refreshUi();
    }
}

void BrushBrowserWidget::onControllerSettingsChanged()
{
    if (m_delegate->showHotkeyBadges != m_controller->showHotkeyBadges()) {
        m_delegate->showHotkeyBadges = m_controller->showHotkeyBadges();
        m_listView->viewport()->update();
    }
}

// ------------------------------------------------------------------
// Keyboard & ShortcutOverride isolation
// ------------------------------------------------------------------

bool BrushBrowserWidget::eventFilter(QObject *obj, QEvent *event)
{
    const QEvent::Type et = event->type();
    if (et == QEvent::MouseButtonPress || et == QEvent::MouseButtonDblClick || et == QEvent::MouseButtonRelease) {
        auto *me = static_cast<QMouseEvent *>(event);
        if (me->button() == Qt::BackButton || me->button() == Qt::ForwardButton) {
            if (et == QEvent::MouseButtonPress || et == QEvent::MouseButtonDblClick) {
                if (me->button() == Qt::BackButton) goBack();
                else goForward();
            }
            event->accept();
            return true;
        }
    } else if (et == QEvent::ShortcutOverride) {
        auto *ke = static_cast<QKeyEvent *>(event);
        if (isHandledShortcut(obj, ke)) {
            event->accept();
            return true;
        }
    } else if (et == QEvent::KeyPress) {
        auto *ke = static_cast<QKeyEvent *>(event);
        if (handleKeyPress(obj, ke)) {
            event->accept();
            return true;
        }
    }
    return QWidget::eventFilter(obj, event);
}

void BrushBrowserWidget::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::BackButton) {
        goBack();
        event->accept();
        return;
    }
    if (event->button() == Qt::ForwardButton) {
        goForward();
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

bool BrushBrowserWidget::isHandledShortcut(QObject *obj, QKeyEvent *event) const
{
    const int key = event->key();
    const Qt::KeyboardModifiers mods = event->modifiers();
    const bool ctrl = mods.testFlag(Qt::ControlModifier);
    const bool shift = mods.testFlag(Qt::ShiftModifier);
    const bool alt = mods.testFlag(Qt::AltModifier);

    if (obj == m_searchEdit) {
        if (key == Qt::Key_Escape) return true;
        if (ctrl && (key == Qt::Key_A || key == Qt::Key_C || key == Qt::Key_X
                     || key == Qt::Key_V || key == Qt::Key_Z || key == Qt::Key_Y || key == Qt::Key_F)) {
            return true;
        }
        if (key == Qt::Key_Backspace || key == Qt::Key_Delete) return true;
        return false;
    }

    // NOTE: Ctrl+1..6 are intentionally NOT intercepted here so top-row brush hotkeys always work!
    if (ctrl && !alt) {
        if (key == Qt::Key_X || key == Qt::Key_C || key == Qt::Key_V || key == Qt::Key_D
            || key == Qt::Key_Z || key == Qt::Key_Y || key == Qt::Key_A || key == Qt::Key_F) {
            return true;
        }
        if (shift && key == Qt::Key_N) return true;
    }
    if (alt && !ctrl && (key == Qt::Key_Left || key == Qt::Key_Right || key == Qt::Key_Up
                         || key == Qt::Key_1 || key == Qt::Key_2)) {
        return true;
    }
    if (!ctrl && !alt && (key == Qt::Key_F2 || key == Qt::Key_F5 || key == Qt::Key_F9
                          || key == Qt::Key_Delete || key == Qt::Key_Backspace
                          || key == Qt::Key_Escape || key == Qt::Key_Return || key == Qt::Key_Enter
                          || key == Qt::Key_Back || key == Qt::Key_Forward)) {
        return true;
    }
    return false;
}

bool BrushBrowserWidget::handleKeyPress(QObject *obj, QKeyEvent *event)
{
    const int key = event->key();
    const Qt::KeyboardModifiers mods = event->modifiers();
    const bool ctrl = mods.testFlag(Qt::ControlModifier);
    const bool shift = mods.testFlag(Qt::ShiftModifier);
    const bool alt = mods.testFlag(Qt::AltModifier);

    if (obj == m_searchEdit) {
        if (key == Qt::Key_Escape) {
            m_btnSearch->setChecked(false);
            m_listView->setFocus();
            return true;
        }
        if (ctrl && key == Qt::Key_F) {
            m_searchEdit->selectAll();
            return true;
        }
        return false;
    }

    if (obj == m_tree) {
        QTreeWidgetItem *item = m_tree->currentItem();
        const QString locId = item ? item->data(0, TreeRoleId).toString() : QString();
        const bool isUserFolder = !locId.isEmpty() && !BrushBrowserStore::isVirtualPlace(locId)
                                  && locId != BrushBrowserStore::kRootId && locId != BrushBrowserStore::kTrashId;
        if (ctrl && !alt) {
            if (key == Qt::Key_X && isUserFolder) { actionCut({locId}); return true; }
            if (key == Qt::Key_C && isUserFolder) { actionCopy({locId}); return true; }
            if (key == Qt::Key_V && !locId.isEmpty() && !BrushBrowserStore::isVirtualPlace(locId)) {
                actionPaste(locId);
                return true;
            }
        }
        if (!ctrl && !alt) {
            if (key == Qt::Key_F2 && isUserFolder) { actionRename(locId); return true; }
            if (key == Qt::Key_Delete && isUserFolder) { actionDelete({locId}, {}, shift); return true; }
        }
    }

    if (ctrl && !alt) {
        if (key == Qt::Key_X) { actionCut(); return true; }
        if (key == Qt::Key_C) { actionCopy(); return true; }
        if (key == Qt::Key_V) { actionPaste(); return true; }
        if (key == Qt::Key_D && shift) { actionCompareSelected(); return true; }
        if (key == Qt::Key_D) { actionDuplicate(); return true; }
        if (key == Qt::Key_Z && !shift) { actionUndo(); return true; }
        if ((key == Qt::Key_Z && shift) || key == Qt::Key_Y) { actionRedo(); return true; }
        if (key == Qt::Key_N && shift) { actionNewFolder(); return true; }
        if (key == Qt::Key_A) { m_listView->selectAll(); return true; }
        if (key == Qt::Key_F) {
            m_btnSearch->setChecked(true);
            m_searchEdit->setFocus();
            m_searchEdit->selectAll();
            return true;
        }
    }

    if (alt && !ctrl) {
        if (key == Qt::Key_Left) { goBack(); return true; }
        if (key == Qt::Key_Right) { goForward(); return true; }
        if (key == Qt::Key_Up) { goUp(); return true; }
        if (key == Qt::Key_1) { setListMode(false); return true; }
        if (key == Qt::Key_2) { setListMode(true); return true; }
    }

    if (!ctrl && !alt) {
        if (key == Qt::Key_F2) { actionRename(); return true; }
        if (key == Qt::Key_F5) { actionRefreshPresets(); return true; }
        if (key == Qt::Key_F9) { m_btnSidebar->setChecked(!m_sidebarVisible); return true; }
        if (key == Qt::Key_Delete) { actionDelete({}, {}, shift); return true; }
        if (key == Qt::Key_Backspace) { goUp(); return true; }
        if (key == Qt::Key_Back) { goBack(); return true; }
        if (key == Qt::Key_Forward) { goForward(); return true; }
        if (key == Qt::Key_Escape) {
            if (m_hotkeyGrid->armedSlot() >= 0) {
                m_hotkeyGrid->disarmSlot();
                return true;
            }
            if (m_searchActive) {
                m_btnSearch->setChecked(false);
                return true;
            }
            if (m_clipMode == ClipCut) {
                clearClipboard();
                return true;
            }
        }
        if (key == Qt::Key_Return || key == Qt::Key_Enter) {
            activateCurrentSelection();
            return true;
        }
    }
    return false;
}

// ------------------------------------------------------------------
// Navigation
// ------------------------------------------------------------------

void BrushBrowserWidget::navigate(const QString &locationId, bool pushHistory, bool replaceCurrent)
{
    QString target = locationId;
    if (!BrushBrowserStore::isVirtualPlace(target) && !m_controller->store()->isFolder(target)) {
        target = BrushBrowserStore::kRootId;
    }
    if (m_searchActive && !m_searchEdit->text().isEmpty()) {
        m_searchEdit->blockSignals(true);
        m_searchEdit->clear();
        m_searchEdit->blockSignals(false);
        m_searchActive = false;
        m_btnSearch->blockSignals(true);
        m_btnSearch->setChecked(false);
        m_btnSearch->blockSignals(false);
        m_searchBar->setVisible(false);
    }

    m_currentLocation = target;
    if (pushHistory) {
        if (m_histPos < m_history.size() - 1) {
            m_history = m_history.mid(0, m_histPos + 1);
        }
        if (m_history.isEmpty() || m_history.last() != target) {
            m_history.append(target);
            m_histPos = m_history.size() - 1;
        }
    } else if (replaceCurrent && !m_history.isEmpty()) {
        m_history[m_histPos] = target;
    }
    refreshUi();
}

void BrushBrowserWidget::goBack()
{
    if (m_histPos > 0) {
        --m_histPos;
        navigate(m_history[m_histPos], false);
        return;
    }
    const QString parent = BrushBrowserStore::isVirtualPlace(m_currentLocation)
                               ? BrushBrowserStore::kRootId
                               : m_controller->store()->parentOf(m_currentLocation);
    if (!parent.isEmpty() && parent != m_currentLocation) {
        m_history.prepend(parent);
        m_histPos = 0;
        navigate(parent, false);
    }
}

void BrushBrowserWidget::goForward()
{
    if (m_histPos < m_history.size() - 1) {
        ++m_histPos;
        navigate(m_history[m_histPos], false);
    }
}

void BrushBrowserWidget::goUp()
{
    if (BrushBrowserStore::isVirtualPlace(m_currentLocation)) {
        navigate(BrushBrowserStore::kRootId);
        return;
    }
    const QString parent = m_controller->store()->parentOf(m_currentLocation);
    if (!parent.isEmpty()) {
        navigate(parent);
    }
}

void BrushBrowserWidget::updateNavButtons()
{
    const bool canUp = BrushBrowserStore::isVirtualPlace(m_currentLocation)
                       || !m_controller->store()->parentOf(m_currentLocation).isEmpty();
    m_btnBack->setEnabled(m_histPos > 0 || canUp);
    m_btnForward->setEnabled(m_histPos < m_history.size() - 1);
    m_btnUp->setEnabled(canUp);
}

// ------------------------------------------------------------------
// Refreshing UI
// ------------------------------------------------------------------

void BrushBrowserWidget::refreshUi(const QStringList &selectNodeIds)
{
    if (!BrushBrowserStore::isVirtualPlace(m_currentLocation)
        && !m_controller->store()->isFolder(m_currentLocation)) {
        m_currentLocation = BrushBrowserStore::kRootId;
    }
    updateNavButtons();
    refreshBreadcrumb();
    refreshSidebar();
    refreshMainView(selectNodeIds);
    updateStatus();
}

QString BrushBrowserWidget::locationTitle(const QString &locId) const
{
    if (locId == BrushBrowserStore::kRootId) return QStringLiteral("Home");
    if (locId == BrushBrowserStore::kTrashId) return QStringLiteral("Trash");
    if (locId == BrushBrowserStore::kAllPresetsId) return QStringLiteral("All Presets");
    if (locId == BrushBrowserStore::kUnfiledId) return QStringLiteral("Unfiled");
    if (locId == BrushBrowserStore::kHotkeysPlaceId) return QStringLiteral("Hotkeys");
    const QString lbl = m_controller->store()->displayLabel(locId);
    return lbl.isEmpty() ? QStringLiteral("Folder") : lbl;
}

QString BrushBrowserWidget::folderPathLabel(const QString &folderId) const
{
    if (folderId.isEmpty()) return {};
    const QStringList chain = m_controller->store()->pathTo(folderId);
    QStringList titles;
    for (const QString &fid : chain) {
        titles.append(locationTitle(fid));
    }
    return titles.join(QStringLiteral(" / "));
}

void BrushBrowserWidget::refreshBreadcrumb()
{
    if (m_searchActive && !m_searchEdit->text().trimmed().isEmpty()) {
        const QString q = m_searchEdit->text().trimmed();
        m_breadcrumb->setCrumbs({{m_currentLocation, QStringLiteral("Search: \"%1\"").arg(q)}});
        return;
    }
    const QStringList chain = m_controller->store()->pathTo(m_currentLocation);
    QVector<QPair<QString, QString>> crumbs;
    crumbs.reserve(chain.size());
    for (const QString &fid : chain) {
        crumbs.append({fid, locationTitle(fid)});
    }
    m_breadcrumb->setCrumbs(crumbs);
}

void BrushBrowserWidget::refreshSidebar()
{
    QSet<QString> expanded = m_tree->expandedFolderIds();
    if (expanded.isEmpty()) {
        expanded.insert(BrushBrowserStore::kRootId);
    }

    const bool prev = m_tree->blockSignals(true);
    m_tree->clear();

    auto *store = m_controller->store();
    const QStringList allNames = m_controller->registry()->allPresetNames();
    const QStringList unfiled = store->unfiledPresetNames(allNames);
    const int trashCount = store->folderItemCount(BrushBrowserStore::kTrashId);
    const int hkCount = store->assignedHotkeyCount();

    auto *homeItem = new QTreeWidgetItem(m_tree, {QStringLiteral("🏠 Home")});
    homeItem->setData(0, TreeRoleKind, QStringLiteral("folder"));
    homeItem->setData(0, TreeRoleId, BrushBrowserStore::kRootId);
    populateTreeChildren(homeItem, BrushBrowserStore::kRootId, expanded);
    homeItem->setExpanded(true);

    auto *hkItem = new QTreeWidgetItem(m_tree, {QStringLiteral("⌨ Hotkeys (%1/%2)").arg(hkCount).arg(BrushBrowserStore::kHotkeySlots)});
    hkItem->setData(0, TreeRoleKind, QStringLiteral("place"));
    hkItem->setData(0, TreeRoleId, BrushBrowserStore::kHotkeysPlaceId);

    auto *allItem = new QTreeWidgetItem(m_tree, {QStringLiteral("★ All Presets (%1)").arg(allNames.size())});
    allItem->setData(0, TreeRoleKind, QStringLiteral("place"));
    allItem->setData(0, TreeRoleId, BrushBrowserStore::kAllPresetsId);

    const QString unfiledLbl = unfiled.isEmpty()
                                   ? QStringLiteral("📥 Unfiled")
                                   : QStringLiteral("📥 Unfiled (%1)").arg(unfiled.size());
    auto *unfiledItem = new QTreeWidgetItem(m_tree, {unfiledLbl});
    unfiledItem->setData(0, TreeRoleKind, QStringLiteral("place"));
    unfiledItem->setData(0, TreeRoleId, BrushBrowserStore::kUnfiledId);

    const QString trashLbl = trashCount > 0
                                 ? QStringLiteral("🗑 Trash (%1)").arg(trashCount)
                                 : QStringLiteral("🗑 Trash");
    auto *trashItem = new QTreeWidgetItem(m_tree, {trashLbl});
    trashItem->setData(0, TreeRoleKind, QStringLiteral("folder"));
    trashItem->setData(0, TreeRoleId, BrushBrowserStore::kTrashId);

    m_tree->selectLocation(m_currentLocation);
    m_tree->blockSignals(prev);
}

void BrushBrowserWidget::populateTreeChildren(QTreeWidgetItem *parentItem, const QString &folderId, const QSet<QString> &expanded)
{
    auto *store = m_controller->store();
    for (const QString &fid : store->iterSubfolders(folderId)) {
        const QString lbl = store->displayLabel(fid);
        const int count = store->folderItemCount(fid);
        const QString text = count > 0 ? QStringLiteral("📁 %1 (%2)").arg(lbl).arg(count) : QStringLiteral("📁 %1").arg(lbl);
        auto *child = new QTreeWidgetItem(parentItem, {text});
        child->setData(0, TreeRoleKind, QStringLiteral("folder"));
        child->setData(0, TreeRoleId, fid);
        populateTreeChildren(child, fid, expanded);
        if (expanded.contains(fid)) {
            child->setExpanded(true);
        }
    }
}

QPair<QVector<BrowserEntry>, bool> BrushBrowserWidget::buildEntries() const
{
    const QString query = m_searchActive ? m_searchEdit->text().trimmed() : QString();
    if (!query.isEmpty()) {
        return {buildSearchEntries(query), false};
    }

    auto *store = m_controller->store();
    auto *reg = m_controller->registry();
    QVector<BrowserEntry> entries;

    if (m_currentLocation == BrushBrowserStore::kHotkeysPlaceId) {
        for (int s = 0; s < BrushBrowserStore::kHotkeySlots; ++s) {
            const QString pname = store->hotkeySlot(s);
            if (pname.isEmpty()) continue;
            const QString nid = store->hotkeySlotNodeId(s);
            BrowserEntry e;
            e.nodeId = nid;
            e.isFolder = false;
            e.presetName = pname;
            e.label = store->presetDisplayLabel(pname, nid);
            e.subtitle = QStringLiteral("%1 · %2").arg(BrushBrowserStore::slotCode(s), BrushBrowserStore::slotHumanTrigger(s));
            e.missing = !reg->presetExists(pname);
            e.iconId = store->presetIcon(pname, nid);
            e.hotkeySlots = {s};
            entries.append(std::move(e));
        }
        return {entries, false};
    }

    if (m_currentLocation == BrushBrowserStore::kAllPresetsId) {
        QStringList names = reg->allPresetNames();
        std::sort(names.begin(), names.end(), [&](const QString &a, const QString &b) {
            return BrushBrowserStore::naturalLessThan(store->presetDisplayLabel(a), store->presetDisplayLabel(b));
        });
        entries.reserve(names.size());
        for (const QString &n : names) {
            BrowserEntry e;
            e.isFolder = false;
            e.presetName = n;
            e.label = store->presetDisplayLabel(n);
            e.missing = false;
            e.iconId = store->presetIcon(n);
            e.hotkeySlots = store->slotsForPreset(n);
            entries.append(std::move(e));
        }
        return {entries, false};
    }

    if (m_currentLocation == BrushBrowserStore::kUnfiledId) {
        QStringList names = store->unfiledPresetNames(reg->allPresetNames());
        std::sort(names.begin(), names.end(), [&](const QString &a, const QString &b) {
            return BrushBrowserStore::naturalLessThan(store->presetDisplayLabel(a), store->presetDisplayLabel(b));
        });
        entries.reserve(names.size());
        for (const QString &n : names) {
            BrowserEntry e;
            e.isFolder = false;
            e.presetName = n;
            e.label = store->presetDisplayLabel(n);
            e.missing = false;
            e.iconId = store->presetIcon(n);
            e.hotkeySlots = store->slotsForPreset(n);
            entries.append(std::move(e));
        }
        return {entries, false};
    }

    const QStringList children = store->childrenOf(m_currentLocation);
    entries.reserve(children.size());
    for (const QString &cid : children) {
        const auto *node = store->getNode(cid);
        if (!node) continue;
        BrowserEntry e;
        e.nodeId = cid;
        e.isFolder = node->isFolder;
        if (node->isFolder) {
            e.label = node->name.isEmpty() ? QStringLiteral("Folder") : node->name;
            e.itemCount = node->children.size();
        } else {
            e.presetName = node->presetName;
            e.label = store->displayLabel(cid);
            e.missing = !reg->presetExists(node->presetName);
            e.iconId = store->presetIcon(node->presetName, cid);
            e.hotkeySlots = store->slotsForEntry(node->presetName, cid);
        }
        entries.append(std::move(e));
    }
    return {entries, true};
}

QVector<BrowserEntry> BrushBrowserWidget::buildSearchEntries(const QString &query) const
{
    auto *store = m_controller->store();
    auto *reg = m_controller->registry();
    const QStringList tokens = query.toLower().split(QLatin1Char(' '), Qt::SkipEmptyParts);
    QVector<BrowserEntry> entries;
    QSet<QString> seenPresets;

    const QString scope = (m_searchGlobal || BrushBrowserStore::isVirtualPlace(m_currentLocation))
                              ? BrushBrowserStore::kRootId
                              : m_currentLocation;

    for (const QString &nid : store->searchNodes(query, scope)) {
        const auto *node = store->getNode(nid);
        if (!node) continue;
        const QString parentLbl = folderPathLabel(store->parentOf(nid));
        BrowserEntry e;
        e.nodeId = nid;
        e.isFolder = node->isFolder;
        e.subtitle = parentLbl;
        if (node->isFolder) {
            e.label = node->name.isEmpty() ? QStringLiteral("Folder") : node->name;
            e.itemCount = node->children.size();
        } else {
            e.presetName = node->presetName;
            seenPresets.insert(node->presetName);
            e.label = store->displayLabel(nid);
            e.missing = !reg->presetExists(node->presetName);
            e.iconId = store->presetIcon(node->presetName, nid);
            e.hotkeySlots = store->slotsForEntry(node->presetName, nid);
        }
        entries.append(std::move(e));
    }

    if (m_searchGlobal) {
        QStringList allNames = reg->allPresetNames();
        std::sort(allNames.begin(), allNames.end(), BrushBrowserStore::naturalLessThan);
        for (const QString &pname : allNames) {
            if (seenPresets.contains(pname)) continue;
            const QString disp = store->presetDisplayLabel(pname);
            const QVector<int> slotsList = store->slotsForPreset(pname);
            QString hay = (disp + QLatin1Char(' ') + pname).toLower();
            if (!slotsList.isEmpty()) {
                hay += QStringLiteral(" hotkey bound");
                for (int s : slotsList) {
                    hay += QLatin1Char(' ') + BrushBrowserStore::slotCode(s).toLower() + QStringLiteral(" #%1").arg(s + 1);
                }
            }
            bool ok = true;
            for (const QString &tok : tokens) {
                if (!hay.contains(tok)) { ok = false; break; }
            }
            if (ok) {
                BrowserEntry e;
                e.isFolder = false;
                e.presetName = pname;
                e.label = disp;
                e.subtitle = QStringLiteral("Unfiled");
                e.missing = false;
                e.iconId = store->presetIcon(pname);
                e.hotkeySlots = slotsList;
                entries.append(std::move(e));
            }
        }
    }
    return entries;
}

void BrushBrowserWidget::refreshMainView(const QStringList &selectNodeIds)
{
    const auto built = buildEntries();
    m_listView->allowReorder = built.second;
    m_delegate->cutNodeIds = (m_clipMode == ClipCut)
                                 ? QSet<QString>(m_clipNodeIds.begin(), m_clipNodeIds.end())
                                 : QSet<QString>();
    m_model->setEntries(built.first, m_currentLocation);

    if (!selectNodeIds.isEmpty()) {
        QItemSelectionModel *sm = m_listView->selectionModel();
        sm->clearSelection();
        QModelIndex firstIdx;
        for (const QString &nid : selectNodeIds) {
            const int row = m_model->rowOfNode(nid);
            if (row >= 0) {
                const QModelIndex idx = m_model->index(row, 0);
                sm->select(idx, QItemSelectionModel::Select);
                if (!firstIdx.isValid()) firstIdx = idx;
            }
        }
        if (firstIdx.isValid()) {
            m_listView->setCurrentIndex(firstIdx);
            m_listView->scrollTo(firstIdx);
        }
    }
}

void BrushBrowserWidget::updateStatus()
{
    const int total = m_model->rowCount();
    const int sel = m_listView->selectionModel() ? m_listView->selectionModel()->selectedIndexes().size() : 0;
    QStringList parts;
    parts.append(QStringLiteral("%1 item%2").arg(total).arg(total == 1 ? QString() : QStringLiteral("s")));
    if (sel > 0) parts.append(QStringLiteral("%1 selected").arg(sel));
    if (m_clipMode == ClipCut) {
        parts.append(QStringLiteral("%1 cut (Ctrl+V)").arg(m_clipNodeIds.size() + m_clipPresetNames.size()));
    } else if (m_clipMode == ClipCopy) {
        parts.append(QStringLiteral("%1 copied (Ctrl+V)").arg(m_clipNodeIds.size() + m_clipPresetNames.size()));
    }
    if (!m_compareMarkPreset.isEmpty()) {
        parts.append(QStringLiteral("Compare A: %1").arg(m_compareMarkLabel));
    }
    if (!m_delegate->activePresetName.isEmpty()) {
        parts.append(QStringLiteral("Active: %1").arg(m_controller->store()->presetDisplayLabel(m_delegate->activePresetName)));
    }
    m_statusLabel->setText(parts.join(QStringLiteral(" · ")));
}

// ------------------------------------------------------------------
// Selection & Clipboard
// ------------------------------------------------------------------

QVector<BrowserEntry> BrushBrowserWidget::selectedEntries() const
{
    QVector<int> rows;
    QSet<int> seen;
    if (m_listView->selectionModel()) {
        for (const QModelIndex &idx : m_listView->selectionModel()->selectedIndexes()) {
            if (idx.isValid() && !seen.contains(idx.row())) {
                seen.insert(idx.row());
                rows.append(idx.row());
            }
        }
    }
    std::sort(rows.begin(), rows.end());
    QVector<BrowserEntry> out;
    out.reserve(rows.size());
    for (int r : rows) {
        if (const BrowserEntry *e = m_model->entryAt(r)) {
            out.append(*e);
        }
    }
    return out;
}

QPair<QStringList, QStringList> BrushBrowserWidget::selectedPayload() const
{
    QStringList nodeIds;
    QStringList presetNames;
    for (const BrowserEntry &e : selectedEntries()) {
        if (!e.nodeId.isEmpty()) nodeIds.append(e.nodeId);
        else if (!e.presetName.isEmpty()) presetNames.append(e.presetName);
    }
    return {nodeIds, presetNames};
}

bool BrushBrowserWidget::hasClipboard() const
{
    return m_clipMode != ClipNone && (!m_clipNodeIds.isEmpty() || !m_clipPresetNames.isEmpty());
}

void BrushBrowserWidget::clearClipboard()
{
    m_clipMode = ClipNone;
    m_clipNodeIds.clear();
    m_clipPresetNames.clear();
    m_delegate->cutNodeIds.clear();
    m_listView->viewport()->update();
    updateStatus();
}

// ------------------------------------------------------------------
// View controls
// ------------------------------------------------------------------

void BrushBrowserWidget::updateSidebarButtonStyle()
{
    m_btnSidebar->setIcon(BrushEmblems::makeSidebarIcon(m_sidebarVisible));
    m_btnSidebar->setToolTip(m_sidebarVisible ? QStringLiteral("Hide Sidebar (F9)") : QStringLiteral("Show Sidebar (F9)"));
}

void BrushBrowserWidget::updateHotkeyButtonStyle()
{
    m_btnHotkeys->setIcon(BrushEmblems::makeHotkeyGridIcon(m_hotkeyPanelVisible));
    if (m_hotkeyPanelVisible) {
        m_btnHotkeys->setStyleSheet(QStringLiteral(
            "QToolButton { background: rgba(56, 189, 248, 55); border: 1px solid #38bdf8; border-radius: 3px; }"));
        m_btnHotkeys->setToolTip(QStringLiteral("Hide Hotkey Grid (F4)"));
    } else {
        m_btnHotkeys->setStyleSheet(QString());
        m_btnHotkeys->setToolTip(QStringLiteral("Show 7×9 Hotkey Grid (F4)"));
    }
}

void BrushBrowserWidget::updateFollowButtonStyle()
{
    if (m_followActive) {
        m_btnFollow->setStyleSheet(QStringLiteral(
            "QToolButton { background: rgba(56, 198, 255, 55); border: 1px solid #38c6ff; border-radius: 3px; color: #b8eeff; }"));
        m_btnFollow->setToolTip(QStringLiteral("Follow active brush: ON"));
    } else {
        m_btnFollow->setStyleSheet(QString());
        m_btnFollow->setToolTip(QStringLiteral("Follow active brush: OFF"));
    }
}

void BrushBrowserWidget::onSplitterMoved(int /*pos*/, int /*index*/)
{
    const QList<int> sizes = m_hSplitter->sizes();
    if (sizes.isEmpty()) return;
    const int left = sizes[0];
    if (left > 0) {
        m_lastSidebarWidth = qMax(110, left);
        if (!m_sidebarVisible) {
            m_sidebarVisible = true;
            m_btnSidebar->blockSignals(true);
            m_btnSidebar->setChecked(true);
            m_btnSidebar->blockSignals(false);
            updateSidebarButtonStyle();
            m_controller->setSidebarVisible(true);
        }
    } else if (m_sidebarVisible) {
        m_sidebarVisible = false;
        m_tree->setVisible(false);
        m_btnSidebar->blockSignals(true);
        m_btnSidebar->setChecked(false);
        m_btnSidebar->blockSignals(false);
        updateSidebarButtonStyle();
        m_controller->setSidebarVisible(false);
    }
}

void BrushBrowserWidget::setSidebarVisible(bool visible)
{
    m_sidebarVisible = visible;
    if (!m_sidebarVisible) {
        const QList<int> sizes = m_hSplitter->sizes();
        if (!sizes.isEmpty() && sizes[0] > 0) {
            m_lastSidebarWidth = qMax(110, sizes[0]);
        }
        m_tree->setVisible(false);
    } else {
        m_tree->setVisible(true);
        const int total = qMax(m_hSplitter->width(), 400);
        const int w = qBound(115, m_lastSidebarWidth, total / 2);
        m_hSplitter->setSizes({w, qMax(100, total - w)});
    }
    m_btnSidebar->blockSignals(true);
    m_btnSidebar->setChecked(m_sidebarVisible);
    m_btnSidebar->blockSignals(false);
    updateSidebarButtonStyle();
    m_controller->setSidebarVisible(m_sidebarVisible);
}

void BrushBrowserWidget::setFollowActive(bool enabled)
{
    m_followActive = enabled;
    m_btnFollow->blockSignals(true);
    m_btnFollow->setChecked(m_followActive);
    m_btnFollow->blockSignals(false);
    updateFollowButtonStyle();
    m_controller->setFollowActive(m_followActive);
    if (m_followActive) {
        const QString act = !m_delegate->activePresetName.isEmpty()
                                ? m_delegate->activePresetName
                                : m_controller->currentPresetName(m_viewManager);
        if (!act.isEmpty()) {
            focusPreset(act, true);
        }
    }
}

void BrushBrowserWidget::setListMode(bool listMode)
{
    m_listMode = listMode;
    m_btnViewMode->setText(m_listMode ? QStringLiteral("⊞") : QStringLiteral("≡"));
    m_listView->applyViewMode(m_listMode, m_iconSize);
    m_controller->setListMode(m_listMode);
}

void BrushBrowserWidget::toggleViewMode()
{
    setListMode(!m_listMode);
}

void BrushBrowserWidget::setIconSize(int size)
{
    const int clamped = qBound(kIconMin, size, kIconMax);
    if (clamped == m_iconSize) return;
    m_iconSize = clamped;
    m_zoomSlider->blockSignals(true);
    m_zoomSlider->setValue(clamped);
    m_zoomSlider->blockSignals(false);
    m_zoomLabel->setText(QStringLiteral("%1px").arg(clamped));
    m_listView->applyViewMode(m_listMode, m_iconSize);
    m_controller->setIconSize(m_iconSize);
}

void BrushBrowserWidget::adjustIconSize(int delta)
{
    setIconSize(m_iconSize + delta);
}

void BrushBrowserWidget::onToggleSearchBar(bool checked)
{
    m_searchActive = checked;
    m_searchBar->setVisible(m_searchActive);
    if (m_searchActive) {
        m_searchEdit->setFocus();
    } else {
        m_searchEdit->blockSignals(true);
        m_searchEdit->clear();
        m_searchEdit->blockSignals(false);
    }
    refreshUi();
}

void BrushBrowserWidget::onSearchChanged(const QString & /*text*/)
{
    refreshUi();
}

void BrushBrowserWidget::onSearchScopeToggled(bool checked)
{
    m_searchGlobal = checked;
    m_btnSearchScope->setText(checked ? QStringLiteral("Everywhere") : QStringLiteral("This Folder"));
    if (m_searchActive) {
        refreshUi();
    }
}

// ------------------------------------------------------------------
// Focus & Preset Activation (with One-Shot Hotkey Assign!)
// ------------------------------------------------------------------

bool BrushBrowserWidget::focusPreset(const QString &presetName, bool jumpFolder, const QString &preferredNodeId)
{
    if (presetName.isEmpty()) return false;

    const QVector<BrowserEntry> sel = selectedEntries();
    if (sel.size() == 1 && !sel[0].isFolder && sel[0].presetName == presetName
        && (preferredNodeId.isEmpty() || sel[0].nodeId == preferredNodeId)) {
        const QModelIndex cur = m_listView->currentIndex();
        if (cur.isValid()) {
            m_listView->scrollTo(cur, QAbstractItemView::EnsureVisible);
        }
        return true;
    }

    if (!preferredNodeId.isEmpty()) {
        int nodeRow = m_model->rowOfNode(preferredNodeId);
        if (nodeRow >= 0) {
            selectAndScrollRow(nodeRow, QAbstractItemView::EnsureVisible);
            return true;
        }
        if (jumpFolder) {
            const QString parentFolder = m_controller->store()->parentOf(preferredNodeId);
            if (!parentFolder.isEmpty()) {
                navigate(parentFolder, false, true);
                nodeRow = m_model->rowOfNode(preferredNodeId);
                if (nodeRow >= 0) {
                    selectAndScrollRow(nodeRow, QAbstractItemView::PositionAtCenter);
                    return true;
                }
            }
        }
    }

    int row = m_model->rowOfPreset(presetName);
    if (row >= 0) {
        selectAndScrollRow(row, QAbstractItemView::EnsureVisible);
        return true;
    }
    if (!jumpFolder) return false;

    auto *store = m_controller->store();
    const QStringList nodeIds = store->findPresetNodes(presetName, false);
    if (!nodeIds.isEmpty()) {
        const QString targetNode = nodeIds.first();
        const QString parentFolder = store->parentOf(targetNode);
        if (!parentFolder.isEmpty()) {
            navigate(parentFolder, false, true);
            row = m_model->rowOfNode(targetNode);
            if (row >= 0) {
                selectAndScrollRow(row, QAbstractItemView::PositionAtCenter);
                return true;
            }
        }
    }

    if (store->unfiledPresetNames(m_controller->registry()->allPresetNames()).contains(presetName)) {
        navigate(BrushBrowserStore::kUnfiledId, false, true);
    } else {
        navigate(BrushBrowserStore::kAllPresetsId, false, true);
    }
    row = m_model->rowOfPreset(presetName);
    if (row >= 0) {
        selectAndScrollRow(row, QAbstractItemView::PositionAtCenter);
        return true;
    }
    return false;
}

void BrushBrowserWidget::selectAndScrollRow(int row, QAbstractItemView::ScrollHint hint)
{
    const QModelIndex idx = m_model->index(row, 0);
    if (!idx.isValid()) return;
    m_listView->selectionModel()->setCurrentIndex(idx, QItemSelectionModel::ClearAndSelect);
    m_listView->scrollTo(idx, hint);
    updateStatus();
}

void BrushBrowserWidget::onPresetClicked(const QString &presetName, const QString &nodeId)
{
    // One-shot hotkey assignment when a slot in the Hotkey Grid is armed!
    const int armed = m_hotkeyGrid->armedSlot();
    if (armed >= 0) {
        const QString code = BrushBrowserStore::slotCode(armed);
        if (m_controller->store()->setHotkeySlot(armed, presetName, nodeId)) {
            saveStoreWithFeedback();
        }
        m_hotkeyGrid->disarmSlot();
        m_controller->activatePreset(m_viewManager, presetName, false, nodeId);
        m_statusLabel->setText(
            QStringLiteral("Assigned \"%1\" to %2 (#%3)")
                .arg(m_controller->store()->presetDisplayLabel(presetName, nodeId), code)
                .arg(armed + 1));
        return;
    }
    m_controller->activatePreset(m_viewManager, presetName, false, nodeId);
}

void BrushBrowserWidget::onPresetDoubleClicked(const QString &presetName)
{
    m_controller->openBrushEditor(m_viewManager, presetName);
}

void BrushBrowserWidget::activateCurrentSelection()
{
    const QVector<BrowserEntry> entries = selectedEntries();
    if (entries.size() != 1) return;
    const BrowserEntry &e = entries[0];
    if (e.isFolder && !e.nodeId.isEmpty()) {
        navigate(e.nodeId);
    } else if (!e.isFolder && !e.presetName.isEmpty()) {
        onPresetClicked(e.presetName, e.nodeId);
    }
}

// ------------------------------------------------------------------
// File-manager & Hotkey actions
// ------------------------------------------------------------------

void BrushBrowserWidget::saveStoreWithFeedback()
{
    QString err;
    if (!m_controller->store()->save(&err)) {
        m_statusLabel->setText(QStringLiteral("Save failed: %1").arg(err));
    }
}

void BrushBrowserWidget::actionCut(const QStringList &nodeIds, const QStringList &presetNames)
{
    QStringList nids = nodeIds;
    QStringList pnames = presetNames;
    if (nids.isEmpty() && pnames.isEmpty()) {
        const auto p = selectedPayload();
        nids = p.first;
        pnames = p.second;
    }
    if (nids.isEmpty() && pnames.isEmpty()) return;
    m_clipMode = ClipCut;
    m_clipNodeIds = nids;
    m_clipPresetNames = pnames;
    m_delegate->cutNodeIds = QSet<QString>(nids.begin(), nids.end());
    m_listView->viewport()->update();
    updateStatus();
}

void BrushBrowserWidget::actionCopy(const QStringList &nodeIds, const QStringList &presetNames)
{
    QStringList nids = nodeIds;
    QStringList pnames = presetNames;
    if (nids.isEmpty() && pnames.isEmpty()) {
        const auto p = selectedPayload();
        nids = p.first;
        pnames = p.second;
    }
    if (nids.isEmpty() && pnames.isEmpty()) return;
    m_clipMode = ClipCopy;
    m_clipNodeIds = nids;
    m_clipPresetNames = pnames;
    m_delegate->cutNodeIds.clear();
    m_listView->viewport()->update();
    updateStatus();
}

void BrushBrowserWidget::actionPaste(const QString &targetFolderId, int insertIndex)
{
    if (!hasClipboard()) return;
    const QString dest = targetFolderId.isEmpty() ? m_currentLocation : targetFolderId;
    if (BrushBrowserStore::isVirtualPlace(dest) || !m_controller->store()->isFolder(dest)) return;

    auto *store = m_controller->store();
    QStringList affected;
    if (m_clipMode == ClipCut) {
        if (!m_clipNodeIds.isEmpty()) affected += store->move(m_clipNodeIds, dest, insertIndex);
        if (!m_clipPresetNames.isEmpty()) affected += store->addPresets(m_clipPresetNames, dest, insertIndex);
        clearClipboard();
    } else if (m_clipMode == ClipCopy) {
        if (!m_clipNodeIds.isEmpty()) affected += store->copy(m_clipNodeIds, dest, insertIndex);
        if (!m_clipPresetNames.isEmpty()) affected += store->addPresets(m_clipPresetNames, dest, insertIndex);
    }
    if (!affected.isEmpty()) {
        saveStoreWithFeedback();
        refreshUi(dest == m_currentLocation ? affected : QStringList());
    }
}

void BrushBrowserWidget::actionDuplicate()
{
    const QStringList nids = selectedPayload().first;
    if (nids.isEmpty()) return;
    const QStringList created = m_controller->store()->duplicate(nids);
    if (!created.isEmpty()) {
        saveStoreWithFeedback();
        refreshUi(created);
    }
}

void BrushBrowserWidget::actionNewFolder(const QString &parentId)
{
    QString dest = parentId.isEmpty() ? m_currentLocation : parentId;
    if (BrushBrowserStore::isVirtualPlace(dest) || !m_controller->store()->isFolder(dest)) {
        dest = BrushBrowserStore::kRootId;
    }
    bool ok = false;
    const QString text = QInputDialog::getText(this, QStringLiteral("New Folder"),
                                               QStringLiteral("Folder name:"),
                                               QLineEdit::Normal, QStringLiteral("New Folder"), &ok);
    if (!ok || text.trimmed().isEmpty()) return;
    const QString fid = m_controller->store()->createFolder(dest, text.trimmed(), 0);
    if (!fid.isEmpty()) {
        saveStoreWithFeedback();
        refreshUi(dest == m_currentLocation ? QStringList{fid} : QStringList());
    }
}

void BrushBrowserWidget::actionRename(const QString &nodeId, const QString &presetName, bool resetToOriginal)
{
    QString nid = nodeId;
    QString pname = presetName;
    if (nid.isEmpty() && pname.isEmpty()) {
        const QVector<BrowserEntry> entries = selectedEntries();
        if (entries.size() != 1) return;
        nid = entries[0].nodeId;
        if (nid.isEmpty() && !entries[0].isFolder) {
            pname = entries[0].presetName;
        }
    }

    auto *store = m_controller->store();
    if (!nid.isEmpty()) {
        const auto *node = store->getNode(nid);
        if (!node || nid == BrushBrowserStore::kRootId || nid == BrushBrowserStore::kTrashId) return;
        QString newName;
        if (!resetToOriginal) {
            const QString curLabel = store->displayLabel(nid);
            const QString prompt = node->isFolder
                                       ? QStringLiteral("Folder name:")
                                       : QStringLiteral("New preset name (leave blank to reset to Krita name):");
            bool ok = false;
            newName = QInputDialog::getText(this, QStringLiteral("Rename"), prompt, QLineEdit::Normal, curLabel, &ok);
            if (!ok) return;
        }
        if (store->rename(nid, newName)) {
            saveStoreWithFeedback();
            refreshUi({nid});
        }
        return;
    }

    if (pname.isEmpty()) return;
    QString newName;
    if (!resetToOriginal) {
        const QString curLabel = store->presetDisplayLabel(pname);
        bool ok = false;
        newName = QInputDialog::getText(this, QStringLiteral("Rename Preset"),
                                        QStringLiteral("New preset name (leave blank to reset to Krita name):"),
                                        QLineEdit::Normal, curLabel, &ok);
        if (!ok) return;
    }
    if (store->renamePresetAlias(pname, newName)) {
        saveStoreWithFeedback();
        refreshUi();
        const int row = m_model->rowOfPreset(pname);
        if (row >= 0) selectAndScrollRow(row, QAbstractItemView::EnsureVisible);
    }
}

void BrushBrowserWidget::actionDelete(const QStringList &nodeIds, const QStringList &presetNames, bool permanent)
{
    QStringList nids = nodeIds;
    QStringList pnames = presetNames;
    if (nids.isEmpty() && pnames.isEmpty()) {
        const auto p = selectedPayload();
        nids = p.first;
        pnames = p.second;
    }
    if (nids.isEmpty() && pnames.isEmpty()) return;

    auto *store = m_controller->store();
    const bool inTrash = (m_currentLocation == BrushBrowserStore::kTrashId
                          || store->isInTrash(m_currentLocation));
    bool changed = false;
    if (permanent || inTrash) {
        if (!nids.isEmpty()) changed = !store->deletePermanently(nids).isEmpty();
    } else {
        if (!nids.isEmpty()) changed = !store->trash(nids).isEmpty() || changed;
        if (!pnames.isEmpty()) changed = !store->trashPresets(pnames).isEmpty() || changed;
    }
    if (changed) {
        if (m_clipMode == ClipCut) {
            const QSet<QString> removed(nids.begin(), nids.end());
            QStringList remaining;
            for (const QString &id : m_clipNodeIds) {
                if (!removed.contains(id)) remaining.append(id);
            }
            m_clipNodeIds = remaining;
            if (m_clipNodeIds.isEmpty() && m_clipPresetNames.isEmpty()) clearClipboard();
        }
        saveStoreWithFeedback();
        refreshUi();
    }
}

void BrushBrowserWidget::actionRestore()
{
    const QStringList nids = selectedPayload().first;
    if (nids.isEmpty()) return;
    if (!m_controller->store()->restoreFromTrash(nids).isEmpty()) {
        saveStoreWithFeedback();
        refreshUi();
    }
}

void BrushBrowserWidget::actionEmptyTrash()
{
    if (m_controller->store()->emptyTrash() > 0) {
        saveStoreWithFeedback();
        refreshUi();
    }
}

void BrushBrowserWidget::actionSortCurrentFolder()
{
    if (BrushBrowserStore::isVirtualPlace(m_currentLocation)) return;
    if (m_controller->store()->sortFolder(m_currentLocation, true)) {
        saveStoreWithFeedback();
        refreshUi();
    }
}

void BrushBrowserWidget::actionUndo()
{
    if (m_controller->store()->undo()) {
        saveStoreWithFeedback();
    }
}

void BrushBrowserWidget::actionRedo()
{
    if (m_controller->store()->redo()) {
        saveStoreWithFeedback();
    }
}

void BrushBrowserWidget::actionRefreshPresets()
{
    const auto res = m_controller->registry()->rescanDisk();
    refreshUi();
    if (res.first) {
        if (res.second > 0) {
            m_statusLabel->setText(QStringLiteral("Reloaded from disk (+%1 new)").arg(res.second));
        } else if (res.second < 0) {
            m_statusLabel->setText(QStringLiteral("Reloaded from disk (%1)").arg(res.second));
        } else {
            m_statusLabel->setText(QStringLiteral("Reloaded from disk (up to date)"));
        }
    } else {
        m_statusLabel->setText(QStringLiteral("Refreshed presets"));
    }
}

void BrushBrowserWidget::actionImportKritaTags()
{
    const QMap<QString, QStringList> tagMap = m_controller->registry()->readKritaTags();
    if (tagMap.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("Import Krita Tags"),
                                 QStringLiteral("No Krita brush tags found."));
        return;
    }
    const QString fid = m_controller->store()->importTagFolders(tagMap, BrushBrowserStore::kRootId);
    if (!fid.isEmpty()) {
        saveStoreWithFeedback();
        navigate(fid);
    }
}

// ------------------------------------------------------------------
// Compare / XML Diff
// ------------------------------------------------------------------

void BrushBrowserWidget::actionMarkForCompare(const QString &presetName, const QString &displayLabel)
{
    if (presetName.isEmpty()) return;
    m_compareMarkPreset = presetName;
    m_compareMarkLabel = displayLabel.isEmpty()
                             ? m_controller->store()->presetDisplayLabel(presetName)
                             : displayLabel;
    m_hotkeyGrid->setCompareMarkLabel(m_compareMarkPreset, m_compareMarkLabel);
    updateStatus();
}

void BrushBrowserWidget::actionClearCompareMark()
{
    m_compareMarkPreset.clear();
    m_compareMarkLabel.clear();
    m_hotkeyGrid->setCompareMarkLabel(QString(), QString());
    updateStatus();
}

void BrushBrowserWidget::actionCompareSelected()
{
    QVector<BrowserEntry> presets;
    for (const BrowserEntry &e : selectedEntries()) {
        if (!e.isFolder && !e.presetName.isEmpty()) presets.append(e);
    }
    if (presets.size() == 2) {
        actionComparePresets(presets[0].presetName, presets[1].presetName, presets[0].label, presets[1].label);
    } else if (presets.size() == 1 && !m_compareMarkPreset.isEmpty()) {
        actionComparePresets(m_compareMarkPreset, presets[0].presetName, m_compareMarkLabel, presets[0].label);
    }
}

void BrushBrowserWidget::actionComparePresets(const QString &presetA, const QString &presetB,
                                              const QString &labelA, const QString &labelB)
{
    if (presetA.isEmpty() || presetB.isEmpty()) return;
    const QString xmlA = m_controller->registry()->presetXml(presetA);
    const QString xmlB = m_controller->registry()->presetXml(presetB);
    const QString dispA = labelA.isEmpty() ? m_controller->store()->presetDisplayLabel(presetA) : labelA;
    const QString dispB = labelB.isEmpty() ? m_controller->store()->presetDisplayLabel(presetB) : labelB;
    const QPixmap pixA = m_controller->registry()->thumbnailPixmap(presetA, 64);
    const QPixmap pixB = m_controller->registry()->thumbnailPixmap(presetB, 64);

    if (m_diffDialog) {
        m_diffDialog->close();
    }
    m_diffDialog = new PresetDiffDialog(dispA, dispB, xmlA, xmlB, pixA, pixB, this);
    m_diffDialog->show();
    m_diffDialog->raise();
    m_diffDialog->activateWindow();
}

// ------------------------------------------------------------------
// Drag & Drop handlers
// ------------------------------------------------------------------

void BrushBrowserWidget::onHandleDropOnFolder(const QString &targetFolderId, const BrushDragPayload &payload, bool isCopy)
{
    auto *store = m_controller->store();
    if (BrushBrowserStore::isVirtualPlace(targetFolderId) || !store->isFolder(targetFolderId)) return;

    QStringList affected;
    if (!payload.nodeIds.isEmpty()) {
        if (isCopy) affected += store->copy(payload.nodeIds, targetFolderId);
        else if (targetFolderId == BrushBrowserStore::kTrashId) affected += store->trash(payload.nodeIds);
        else affected += store->move(payload.nodeIds, targetFolderId);
    }
    if (!payload.virtualPresetNames.isEmpty()) {
        affected += store->addPresets(payload.virtualPresetNames, targetFolderId);
    }
    if (!affected.isEmpty()) {
        saveStoreWithFeedback();
        refreshUi(targetFolderId == m_currentLocation ? affected : QStringList());
    }
}

void BrushBrowserWidget::onHandleDropAtIndex(int insertIndex, const BrushDragPayload &payload, bool isCopy)
{
    auto *store = m_controller->store();
    if (BrushBrowserStore::isVirtualPlace(m_currentLocation) || !store->isFolder(m_currentLocation)) return;

    QStringList affected;
    if (!payload.nodeIds.isEmpty()) {
        if (isCopy) affected += store->copy(payload.nodeIds, m_currentLocation, insertIndex);
        else affected += store->move(payload.nodeIds, m_currentLocation, insertIndex);
    }
    if (!payload.virtualPresetNames.isEmpty()) {
        affected += store->addPresets(payload.virtualPresetNames, m_currentLocation, insertIndex);
    }
    if (!affected.isEmpty()) {
        saveStoreWithFeedback();
        refreshUi(affected);
    }
}

// ------------------------------------------------------------------
// Menus
// ------------------------------------------------------------------

void BrushBrowserWidget::showOverflowMenu()
{
    QMenu menu(this);

    QAction *actHk = menu.addAction(QStringLiteral("Show Hotkey Grid\tF4"));
    actHk->setCheckable(true);
    actHk->setChecked(m_hotkeyPanelVisible);
    connect(actHk, &QAction::triggered, this, [this](bool on) {
        setHotkeyPanelVisible(on, /*persist=*/!m_isPopout);
    });

    if (!m_isPopout) {
        QAction *actPop = menu.addAction(QStringLiteral("Open Floating Hotkeys && Browser Window…"));
        connect(actPop, &QAction::triggered, this, [this]() { m_controller->openPopoutWindow(m_viewManager); });
    }

    QAction *actSb = menu.addAction(QStringLiteral("Show Sidebar\tF9"));
    actSb->setCheckable(true);
    actSb->setChecked(m_sidebarVisible);
    connect(actSb, &QAction::triggered, this, &BrushBrowserWidget::setSidebarVisible);

    QAction *actBadges = menu.addAction(QStringLiteral("Show Hotkey Badges on Tiles"));
    actBadges->setCheckable(true);
    actBadges->setChecked(m_controller->showHotkeyBadges());
    connect(actBadges, &QAction::triggered, m_controller, &BrushBrowserController::setShowHotkeyBadges);

    // Brush Cursor Outline contrast mode (live updates open canvas immediately)
    {
        QMenu *cursorMenu = menu.addMenu(QStringLiteral("Brush Cursor Outline"));
        KisConfig cfg(true);
        const int curMode = cfg.cursorOutlineMode();
        auto *grp = new QActionGroup(cursorMenu);
        grp->setExclusive(true);

        const QPair<QString, int> modes[] = {
            {QStringLiteral("Negative (Default)"), 0},
            {QStringLiteral("High-Contrast Halo (Black + Color)"), 1},
            {QStringLiteral("Snap Black/White (1px)"), 2},
        };
        for (const auto &m : modes) {
            QAction *a = cursorMenu->addAction(m.first);
            a->setCheckable(true);
            a->setChecked(curMode == m.second);
            grp->addAction(a);
            connect(a, &QAction::triggered, this, [mode = m.second]() {
                KisConfig wcfg(false);
                wcfg.setCursorOutlineMode(mode);
                KisConfigNotifier::instance()->notifyConfigChanged();
            });
        }

        cursorMenu->addSeparator();
        QAction *actCol = cursorMenu->addAction(QStringLiteral("Outline Color…"));
        connect(actCol, &QAction::triggered, this, [this]() {
            KisConfig rcfg(true);
            const QColor cur = rcfg.getCursorMainColor();
            const QColor chosen = QColorDialog::getColor(cur, this, QStringLiteral("Brush Outline Color"));
            if (chosen.isValid()) {
                KisConfig wcfg(false);
                wcfg.setCursorMainColor(chosen);
                KisConfigNotifier::instance()->notifyConfigChanged();
            }
        });
    }

    menu.addSeparator();
    QAction *actNew = menu.addAction(QStringLiteral("New Folder…\tCtrl+Shift+N"));
    connect(actNew, &QAction::triggered, this, [this]() { actionNewFolder(); });

    QAction *actSort = menu.addAction(QStringLiteral("Sort Folder by Name"));
    actSort->setEnabled(!BrushBrowserStore::isVirtualPlace(m_currentLocation));
    connect(actSort, &QAction::triggered, this, &BrushBrowserWidget::actionSortCurrentFolder);

    int presetSelCount = 0;
    for (const BrowserEntry &e : selectedEntries()) {
        if (!e.isFolder && !e.presetName.isEmpty()) ++presetSelCount;
    }
    if (presetSelCount == 2 || (presetSelCount == 1 && !m_compareMarkPreset.isEmpty())) {
        QAction *actCmp = menu.addAction(QStringLiteral("Compare Presets…\tCtrl+Shift+D"));
        connect(actCmp, &QAction::triggered, this, &BrushBrowserWidget::actionCompareSelected);
    }

    menu.addSeparator();
    QAction *actUndo = menu.addAction(QStringLiteral("Undo\tCtrl+Z"));
    actUndo->setEnabled(m_controller->store()->canUndo());
    connect(actUndo, &QAction::triggered, this, &BrushBrowserWidget::actionUndo);

    QAction *actRedo = menu.addAction(QStringLiteral("Redo\tCtrl+Shift+Z"));
    actRedo->setEnabled(m_controller->store()->canRedo());
    connect(actRedo, &QAction::triggered, this, &BrushBrowserWidget::actionRedo);

    menu.addSeparator();
    QAction *actImport = menu.addAction(QStringLiteral("Import Krita Tags as Folders"));
    connect(actImport, &QAction::triggered, this, &BrushBrowserWidget::actionImportKritaTags);

    QAction *actRefresh = menu.addAction(QStringLiteral("Reload Brushes from Disk\tF5"));
    connect(actRefresh, &QAction::triggered, this, &BrushBrowserWidget::actionRefreshPresets);

    menu.exec(m_btnMenu->mapToGlobal(m_btnMenu->rect().bottomLeft()));
}

void BrushBrowserWidget::showViewContextMenu(const QPoint &pos)
{
    const QModelIndex idx = m_listView->indexAt(pos);
    if (idx.isValid() && !m_listView->selectionModel()->isSelected(idx)) {
        m_listView->selectionModel()->select(idx, QItemSelectionModel::ClearAndSelect);
        m_listView->setCurrentIndex(idx);
    }

    const QVector<BrowserEntry> entries = selectedEntries();
    auto *store = m_controller->store();
    const bool inTrash = (m_currentLocation == BrushBrowserStore::kTrashId || store->isInTrash(m_currentLocation));
    const bool inVirtual = BrushBrowserStore::isVirtualPlace(m_currentLocation);

    QMenu menu(this);

    if (entries.isEmpty()) {
        if (inTrash) {
            QAction *actEmpty = menu.addAction(QStringLiteral("Empty Trash"));
            actEmpty->setEnabled(store->folderItemCount(BrushBrowserStore::kTrashId) > 0);
            connect(actEmpty, &QAction::triggered, this, &BrushBrowserWidget::actionEmptyTrash);
        } else if (!inVirtual) {
            QAction *actNew = menu.addAction(QStringLiteral("New Folder…\tCtrl+Shift+N"));
            connect(actNew, &QAction::triggered, this, [this]() { actionNewFolder(); });
            QAction *actPaste = menu.addAction(QStringLiteral("Paste\tCtrl+V"));
            actPaste->setEnabled(hasClipboard());
            connect(actPaste, &QAction::triggered, this, [this]() { actionPaste(); });
            menu.addSeparator();
            QAction *actSort = menu.addAction(QStringLiteral("Sort by Name"));
            connect(actSort, &QAction::triggered, this, &BrushBrowserWidget::actionSortCurrentFolder);
        }
        QAction *actSelAll = menu.addAction(QStringLiteral("Select All\tCtrl+A"));
        connect(actSelAll, &QAction::triggered, m_listView, &QAbstractItemView::selectAll);
        QAction *actSb = menu.addAction(m_sidebarVisible ? QStringLiteral("Hide Sidebar\tF9") : QStringLiteral("Show Sidebar\tF9"));
        connect(actSb, &QAction::triggered, this, [this]() { setSidebarVisible(!m_sidebarVisible); });
        QAction *actRef = menu.addAction(QStringLiteral("Refresh Presets\tF5"));
        connect(actRef, &QAction::triggered, this, &BrushBrowserWidget::actionRefreshPresets);
        menu.exec(m_listView->viewport()->mapToGlobal(pos));
        return;
    }

    const BrowserEntry *single = (entries.size() == 1) ? &entries[0] : nullptr;
    QVector<BrowserEntry> presetEntries;
    for (const BrowserEntry &e : entries) {
        if (!e.isFolder && !e.presetName.isEmpty()) presetEntries.append(e);
    }

    if (presetEntries.size() == 2 && entries.size() == 2) {
        QAction *actCmp = menu.addAction(QStringLiteral("Compare These 2 Presets…\tCtrl+Shift+D"));
        connect(actCmp, &QAction::triggered, this, &BrushBrowserWidget::actionCompareSelected);
        menu.addSeparator();
    }

    if (single && single->isFolder && !single->nodeId.isEmpty()) {
        const QString fid = single->nodeId;
        QAction *actOpen = menu.addAction(QStringLiteral("Open Folder"));
        connect(actOpen, &QAction::triggered, this, [this, fid]() { navigate(fid); });
        if (hasClipboard()) {
            QAction *actPasteIn = menu.addAction(QStringLiteral("Paste Into Folder"));
            connect(actPasteIn, &QAction::triggered, this, [this, fid]() { actionPaste(fid); });
        }
        menu.addSeparator();
    } else if (single && !single->isFolder && !single->presetName.isEmpty()) {
        const QString pname = single->presetName;
        const QString nid = single->nodeId;
        const QString lbl = single->label;

        QAction *actUse = menu.addAction(QStringLiteral("Use Brush"));
        connect(actUse, &QAction::triggered, this, [this, pname, nid]() { m_controller->activatePreset(m_viewManager, pname, false, nid); });
        QAction *actEdit = menu.addAction(QStringLiteral("Edit Brush Settings…"));
        connect(actEdit, &QAction::triggered, this, [this, pname]() { m_controller->openBrushEditor(m_viewManager, pname); });
        QAction *actRen = menu.addAction(QStringLiteral("Rename…\tF2"));
        connect(actRen, &QAction::triggered, this, [this, nid, pname]() { actionRename(nid, pname, false); });
        if (lbl != pname) {
            QAction *actReset = menu.addAction(QStringLiteral("Reset to Original Name"));
            connect(actReset, &QAction::triggered, this, [this, nid, pname]() { actionRename(nid, pname, true); });
        }

        // Unified Hotkey assignment directly from browser context menu!
        if (!inTrash) {
            menu.addSeparator();
            const int armed = m_hotkeyGrid->armedSlot();
            if (armed >= 0) {
                QAction *actAssignArmed = menu.addAction(
                    QStringLiteral("Assign to Armed Slot (%1 · #%2)")
                        .arg(BrushBrowserStore::slotCode(armed))
                        .arg(armed + 1));
                connect(actAssignArmed, &QAction::triggered, this, [this, armed, pname, nid]() {
                    if (m_controller->store()->setHotkeySlot(armed, pname, nid)) {
                        saveStoreWithFeedback();
                    }
                    m_hotkeyGrid->disarmSlot();
                });
            }
            addAssignHotkeySubmenu(&menu, pname, nid);
            const QVector<int> boundSlots = store->slotsForEntry(pname, nid);
            if (!boundSlots.isEmpty()) {
                QStringList codes;
                for (int s : boundSlots) codes.append(BrushBrowserStore::slotCode(s));
                QAction *actUnbind = menu.addAction(QStringLiteral("Unassign from Hotkey (%1)").arg(codes.join(QStringLiteral(", "))));
                connect(actUnbind, &QAction::triggered, this, [this, pname, nid]() {
                    if (m_controller->store()->unassignEntryHotkeys(pname, nid)) {
                        saveStoreWithFeedback();
                    }
                });
            }
        }

        menu.addSeparator();
        if (!m_compareMarkPreset.isEmpty()) {
            QAction *actCmpWith = menu.addAction(QStringLiteral("Compare with \"%1\"…").arg(m_compareMarkLabel));
            connect(actCmpWith, &QAction::triggered, this, [this, pname, lbl]() {
                actionComparePresets(m_compareMarkPreset, pname, m_compareMarkLabel, lbl);
            });
        }
        QAction *actMark = menu.addAction(QStringLiteral("Mark for Compare (A)"));
        connect(actMark, &QAction::triggered, this, [this, pname, lbl]() { actionMarkForCompare(pname, lbl); });
        if (!m_compareMarkPreset.isEmpty()) {
            QAction *actClr = menu.addAction(QStringLiteral("Clear Compare Mark"));
            connect(actClr, &QAction::triggered, this, &BrushBrowserWidget::actionClearCompareMark);
        }
        if (m_searchActive || inVirtual) {
            const QStringList locs = store->findPresetNodes(pname);
            if (!locs.isEmpty()) {
                const QString firstLoc = locs.first();
                QAction *actReveal = menu.addAction(QStringLiteral("Reveal in Folder"));
                connect(actReveal, &QAction::triggered, this, [this, firstLoc]() { revealNode(firstLoc); });
            }
        }
        menu.addSeparator();
    }

    if (!presetEntries.isEmpty() && !inTrash) {
        addPinIconSubmenu(&menu, presetEntries);
        menu.addSeparator();
    }

    if (inTrash) {
        QAction *actRestore = menu.addAction(QStringLiteral("Restore"));
        connect(actRestore, &QAction::triggered, this, &BrushBrowserWidget::actionRestore);
        QAction *actDel = menu.addAction(QStringLiteral("Delete Permanently\tDel"));
        connect(actDel, &QAction::triggered, this, [this]() { actionDelete({}, {}, true); });
        menu.addSeparator();
        QAction *actEmpty = menu.addAction(QStringLiteral("Empty Trash"));
        connect(actEmpty, &QAction::triggered, this, &BrushBrowserWidget::actionEmptyTrash);
        menu.exec(m_listView->viewport()->mapToGlobal(pos));
        return;
    }

    QAction *actCut = menu.addAction(QStringLiteral("Cut\tCtrl+X"));
    connect(actCut, &QAction::triggered, this, [this]() { actionCut(); });
    QAction *actCopy = menu.addAction(QStringLiteral("Copy\tCtrl+C"));
    connect(actCopy, &QAction::triggered, this, [this]() { actionCopy(); });

    if (!inVirtual) {
        QAction *actPaste = menu.addAction(QStringLiteral("Paste\tCtrl+V"));
        actPaste->setEnabled(hasClipboard());
        connect(actPaste, &QAction::triggered, this, [this]() { actionPaste(); });
        bool anyNode = false;
        for (const BrowserEntry &e : entries) {
            if (!e.nodeId.isEmpty()) { anyNode = true; break; }
        }
        if (anyNode) {
            QAction *actDup = menu.addAction(QStringLiteral("Duplicate\tCtrl+D"));
            connect(actDup, &QAction::triggered, this, &BrushBrowserWidget::actionDuplicate);
        }
    }

    if (single && single->isFolder && !single->nodeId.isEmpty()) {
        const QString fid = single->nodeId;
        menu.addSeparator();
        QAction *actRen = menu.addAction(QStringLiteral("Rename…\tF2"));
        connect(actRen, &QAction::triggered, this, [this, fid]() { actionRename(fid); });
    }

    menu.addSeparator();
    QAction *actTrash = menu.addAction(QStringLiteral("Move to Trash\tDel"));
    connect(actTrash, &QAction::triggered, this, [this]() { actionDelete({}, {}, false); });

    menu.exec(m_listView->viewport()->mapToGlobal(pos));
}

void BrushBrowserWidget::addAssignHotkeySubmenu(QMenu *menu, const QString &presetName, const QString &nodeId)
{
    QMenu *sub = menu->addMenu(QStringLiteral("Assign to Hotkey Slot"));
    auto *gridW = new QWidget(sub);
    auto *grid = new QGridLayout(gridW);
    grid->setContentsMargins(6, 6, 6, 6);
    grid->setHorizontalSpacing(2);
    grid->setVerticalSpacing(2);

    auto *store = m_controller->store();
    for (int row = 0; row < BrushBrowserStore::kHotkeyRows; ++row) {
        const QString rLbl = store->rowLabel(row);
        auto *hdr = new QLabel(rLbl.isEmpty() ? BrushBrowserStore::rowKeyLabel(row)
                                              : QStringLiteral("%1 %2").arg(BrushBrowserStore::rowKeyLabel(row), rLbl.left(5)),
                               gridW);
        hdr->setStyleSheet(QStringLiteral("font-size: 10px; font-weight: 600; color: #94a3b8; padding-right: 4px;"));
        grid->addWidget(hdr, row, 0);

        for (int col = 0; col < BrushBrowserStore::kHotkeyCols; ++col) {
            const int slot = row * BrushBrowserStore::kHotkeyCols + col;
            const int gCol = 1 + (col / 3) * 4 + (col % 3);
            const QString cur = store->hotkeySlot(slot);
            const QString curNid = store->hotkeySlotNodeId(slot);
            const bool isThisCopy = (cur == presetName) && (nodeId.isEmpty() || curNid.isEmpty() || curNid == nodeId);
            auto *btn = new QToolButton(gridW);
            btn->setText(BrushBrowserStore::slotCode(slot));
            btn->setFixedSize(36, 22);
            btn->setToolTip(cur.isEmpty()
                                ? QStringLiteral("%1 (%2) — empty").arg(BrushBrowserStore::slotCode(slot), BrushBrowserStore::slotHumanTrigger(slot))
                                : QStringLiteral("%1 (%2) — %3").arg(BrushBrowserStore::slotCode(slot), BrushBrowserStore::slotHumanTrigger(slot), store->presetDisplayLabel(cur, curNid)));
            if (isThisCopy) {
                btn->setStyleSheet(QStringLiteral(
                    "QToolButton { background: rgba(56, 189, 248, 85); border: 1px solid #38bdf8; border-radius: 3px; font-size: 9px; font-weight: bold; }"));
            } else if (!cur.isEmpty()) {
                btn->setStyleSheet(QStringLiteral(
                    "QToolButton { background: rgba(255, 255, 255, 16); border: 1px solid rgba(255,255,255,28); border-radius: 3px; font-size: 9px; }"));
            } else {
                btn->setStyleSheet(QStringLiteral(
                    "QToolButton { background: transparent; border: 1px dashed rgba(255,255,255,22); border-radius: 3px; color: #94a3b8; font-size: 9px; }"));
            }
            connect(btn, &QToolButton::clicked, this, [this, menu, slot, presetName, nodeId]() {
                menu->close();
                if (m_controller->store()->setHotkeySlot(slot, presetName, nodeId)) {
                    saveStoreWithFeedback();
                }
            });
            grid->addWidget(btn, row, gCol);
        }
    }
    grid->setColumnMinimumWidth(4, 6);
    grid->setColumnMinimumWidth(8, 6);

    auto *wa = new QWidgetAction(sub);
    wa->setDefaultWidget(gridW);
    sub->addAction(wa);
}

void BrushBrowserWidget::setEntriesIcon(const QVector<BrowserEntry> &entries, const QString &iconId)
{
    QVector<QPair<QString, QString>> targets;
    targets.reserve(entries.size());
    for (const BrowserEntry &e : entries) {
        if (!e.presetName.isEmpty()) {
            targets.append({e.nodeId, e.presetName});
        }
    }
    if (m_controller->store()->setEntriesIcon(targets, iconId)) {
        saveStoreWithFeedback();
    }
}

void BrushBrowserWidget::addPinIconSubmenu(QMenu *menu, const QVector<BrowserEntry> &presetEntries)
{
    auto *store = m_controller->store();
    QSet<QString> currentIcons;
    bool anyHasIcon = false;
    for (const BrowserEntry &e : presetEntries) {
        const QString ic = store->presetIcon(e.presetName, e.nodeId);
        currentIcons.insert(ic);
        if (!ic.isEmpty()) anyHasIcon = true;
    }
    const QString activeIcon = (currentIcons.size() == 1) ? *currentIcons.constBegin() : QString();

    QMenu *sub = menu->addMenu(QStringLiteral("Pin Icon"));
    if (!activeIcon.isEmpty()) {
        sub->setIcon(BrushEmblems::makePresetEmblemIcon(activeIcon, 18));
    }

    auto *gridW = new QWidget(sub);
    auto *grid = new QGridLayout(gridW);
    grid->setContentsMargins(6, 6, 6, 6);
    grid->setSpacing(4);

    const auto &emblems = BrushEmblems::allEmblems();
    for (int i = 0; i < emblems.size(); ++i) {
        const auto &spec = emblems[i];
        auto *btn = new QToolButton(gridW);
        btn->setIcon(BrushEmblems::makePresetEmblemIcon(spec.id, 34));
        btn->setIconSize(QSize(34, 34));
        btn->setFixedSize(42, 42);
        btn->setToolTip(spec.label);
        btn->setAutoRaise(true);
        if (spec.id == activeIcon) {
            btn->setStyleSheet(QStringLiteral(
                "QToolButton { background: rgba(56, 198, 255, 70); border: 1px solid #38c6ff; border-radius: 5px; }"));
        }
        const QString iid = spec.id;
        connect(btn, &QToolButton::clicked, this, [this, menu, presetEntries, iid]() {
            menu->close();
            setEntriesIcon(presetEntries, iid);
        });
        grid->addWidget(btn, i / 4, i % 4);
    }

    auto *wa = new QWidgetAction(sub);
    wa->setDefaultWidget(gridW);
    sub->addAction(wa);

    if (anyHasIcon) {
        sub->addSeparator();
        QAction *actClr = sub->addAction(QStringLiteral("Clear Icon"));
        connect(actClr, &QAction::triggered, this, [this, presetEntries]() {
            setEntriesIcon(presetEntries, QString());
        });
    }
}

void BrushBrowserWidget::showTreeContextMenu(const QPoint &pos)
{
    QTreeWidgetItem *item = m_tree->itemAt(pos);
    if (!item) return;
    const QString locId = item->data(0, TreeRoleId).toString();
    if (locId.isEmpty() || BrushBrowserStore::isVirtualPlace(locId)) return;

    QMenu menu(this);
    QAction *actOpen = menu.addAction(QStringLiteral("Open"));
    connect(actOpen, &QAction::triggered, this, [this, locId]() { navigate(locId); });

    if (locId == BrushBrowserStore::kTrashId) {
        menu.addSeparator();
        QAction *actEmpty = menu.addAction(QStringLiteral("Empty Trash"));
        actEmpty->setEnabled(m_controller->store()->folderItemCount(BrushBrowserStore::kTrashId) > 0);
        connect(actEmpty, &QAction::triggered, this, &BrushBrowserWidget::actionEmptyTrash);
        menu.exec(m_tree->viewport()->mapToGlobal(pos));
        return;
    }

    QAction *actSub = menu.addAction(QStringLiteral("New Subfolder…"));
    connect(actSub, &QAction::triggered, this, [this, locId]() { actionNewFolder(locId); });

    if (hasClipboard()) {
        QAction *actPaste = menu.addAction(QStringLiteral("Paste Into Folder"));
        connect(actPaste, &QAction::triggered, this, [this, locId]() { actionPaste(locId); });
    }

    if (locId != BrushBrowserStore::kRootId) {
        menu.addSeparator();
        QAction *actCut = menu.addAction(QStringLiteral("Cut"));
        connect(actCut, &QAction::triggered, this, [this, locId]() { actionCut({locId}); });
        QAction *actCopy = menu.addAction(QStringLiteral("Copy"));
        connect(actCopy, &QAction::triggered, this, [this, locId]() { actionCopy({locId}); });
        QAction *actRen = menu.addAction(QStringLiteral("Rename…"));
        connect(actRen, &QAction::triggered, this, [this, locId]() { actionRename(locId); });
        menu.addSeparator();
        QAction *actDel = menu.addAction(QStringLiteral("Move to Trash"));
        connect(actDel, &QAction::triggered, this, [this, locId]() { actionDelete({locId}); });
    }

    menu.exec(m_tree->viewport()->mapToGlobal(pos));
}

void BrushBrowserWidget::revealNode(const QString &nodeId)
{
    const QString parent = m_controller->store()->parentOf(nodeId);
    if (!parent.isEmpty()) {
        navigate(parent);
        refreshUi({nodeId});
    }
}
