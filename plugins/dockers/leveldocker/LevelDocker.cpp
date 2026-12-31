/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "LevelDocker.h"

#include <QDrag>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPushButton>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSplitter>
#include <QToolButton>
#include <QUuid>
#include <QVBoxLayout>

#include <KoDockFactoryBase.h>
#include <KoDockRegistry.h>
#include <klocalizedstring.h>
#include <kpluginfactory.h>

#include <KisLevelCast.h>
#include <KisSpriteLayer.h>
#include <KisViewManager.h>
#include <KisXsheetTimingOps.h>
#include <commands/kis_image_layer_remove_command.h>
#include <kis_group_layer.h>
#include <kis_icon_utils.h>
#include <kis_image.h>
#include <kis_image_animation_interface.h>
#include <kis_layer_utils.h>
#include <kis_node_manager.h>
#include <kis_paint_layer.h>
#include <kis_processing_applicator.h>
#include <kis_command_utils.h>
#include <kis_raster_keyframe_channel.h>

namespace {
constexpr int ROLE_UUID = Qt::UserRole + 1;
constexpr int ROLE_DRAWING = Qt::UserRole + 2;
constexpr int ROLE_FOLDER = Qt::UserRole + 3;
constexpr int TRAILING_NEW_SLOT = -999;

QIcon makeCardIcon(const QImage &thumb, bool isSymbol, bool isAddSlot = false)
{
    const int sz = 64;
    QPixmap pm(sz, sz);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing, true);

    QColor bg = isAddSlot ? QColor(50, 56, 66, 150)
                          : (isSymbol ? QColor(74, 52, 86, 180) : QColor(44, 62, 52, 180));
    QColor border = isAddSlot ? QColor(120, 140, 165, 180)
                              : (isSymbol ? QColor(186, 130, 210, 200) : QColor(115, 198, 125, 200));
    p.setPen(QPen(border, 1.5, isAddSlot ? Qt::DashLine : Qt::SolidLine));
    p.setBrush(bg);
    p.drawRoundedRect(1, 1, sz - 2, sz - 2, 5, 5);

    if (isAddSlot) {
        p.setPen(QPen(QColor(210, 225, 240), 2.0));
        p.drawLine(sz / 2 - 10, sz / 2, sz / 2 + 10, sz / 2);
        p.drawLine(sz / 2, sz / 2 - 10, sz / 2, sz / 2 + 10);
    } else if (!thumb.isNull()) {
        const QImage scaled = thumb.scaled(sz - 8, sz - 8, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        p.drawImage((sz - scaled.width()) / 2, (sz - scaled.height()) / 2, scaled);
    }
    p.end();
    return QIcon(pm);
}
} // namespace

// =========================================================================
// Drag & Drop Widgets
// =========================================================================

CastFolderTree::CastFolderTree(QWidget *parent)
    : QTreeWidget(parent)
{
    setHeaderHidden(true);
    setAcceptDrops(true);
    setDropIndicatorShown(true);
    setIndentation(14);
}

void CastFolderTree::dragEnterEvent(QDragEnterEvent *event)
{
    if (event->mimeData() && event->mimeData()->hasFormat(QLatin1String(KisLevelCast::MIME_LEVEL))) {
        event->acceptProposedAction();
        return;
    }
    QTreeWidget::dragEnterEvent(event);
}

void CastFolderTree::dragMoveEvent(QDragMoveEvent *event)
{
    if (event->mimeData() && event->mimeData()->hasFormat(QLatin1String(KisLevelCast::MIME_LEVEL))) {
        event->acceptProposedAction();
        return;
    }
    QTreeWidget::dragMoveEvent(event);
}

void CastFolderTree::dropEvent(QDropEvent *event)
{
    if (event->mimeData() && event->mimeData()->hasFormat(QLatin1String(KisLevelCast::MIME_LEVEL))) {
        const auto payload = KisLevelCast::decodeMime(event->mimeData());
        QTreeWidgetItem *target = itemAt(event->position().toPoint());
        const QString folder = target ? target->data(0, ROLE_FOLDER).toString() : QString();
        if (payload.valid) {
            Q_EMIT levelDroppedOnFolder(payload.levelUuid, folder);
            event->acceptProposedAction();
            return;
        }
    }
    QTreeWidget::dropEvent(event);
}

CastLevelList::CastLevelList(QWidget *parent)
    : QListWidget(parent)
{
    setDragEnabled(true);
    setSelectionMode(QAbstractItemView::SingleSelection);
    setResizeMode(QListView::Adjust);
    setMovement(QListView::Static);
    setWrapping(true);
    setSpacing(4);
}

void CastLevelList::startDrag(Qt::DropActions)
{
    QListWidgetItem *it = currentItem();
    if (!it || !m_imgFn) return;
    KisImageSP img = m_imgFn();
    if (!img) return;
    const QString uuid = it->data(ROLE_UUID).toString();
    KisNodeSP levelNode = KisLayerUtils::findNodeByUuid(img->root(), QUuid(uuid));
    if (!levelNode) return;

    QMimeData *mime = KisLevelCast::createLevelMime(img, levelNode);
    if (!mime) return;
    auto *drag = new QDrag(this);
    drag->setMimeData(mime);
    drag->setPixmap(it->icon().pixmap(48, 48));
    // CopyAction only so Qt never removes the item from the Cast list!
    drag->exec(Qt::CopyAction);
}

LevelStripList::LevelStripList(QWidget *parent)
    : QListWidget(parent)
{
    setDragEnabled(true);
    setSelectionMode(QAbstractItemView::ExtendedSelection);
    setResizeMode(QListView::Adjust);
    setMovement(QListView::Static);
    setSpacing(4);
}

void LevelStripList::startDrag(Qt::DropActions)
{
    if (!m_imgFn || !m_levelFn) return;
    KisImageSP img = m_imgFn();
    KisNodeSP lvl = m_levelFn();
    if (!img || !lvl) return;

    QList<int> drawings;
    for (QListWidgetItem *it : selectedItems()) {
        const int d = it->data(ROLE_DRAWING).toInt();
        if (d >= 0) drawings.append(d);
    }
    if (drawings.isEmpty()) return;
    std::sort(drawings.begin(), drawings.end());

    QMimeData *mime = KisLevelCast::createDrawingsMime(img, lvl, drawings);
    if (!mime) return;
    auto *drag = new QDrag(this);
    drag->setMimeData(mime);
    if (!selectedItems().isEmpty()) {
        drag->setPixmap(selectedItems().first()->icon().pixmap(48, 48));
    }
    drag->exec(Qt::CopyAction);
}

// =========================================================================
// LevelDock (OpenToonz Scene Cast + Level Strip)
// =========================================================================

LevelDock::LevelDock()
    : QDockWidget(i18n("OpenToonz: Levels"))
{
    QWidget *root = new QWidget(this);
    QVBoxLayout *rootLay = new QVBoxLayout(root);
    rootLay->setContentsMargins(4, 4, 4, 4);
    rootLay->setSpacing(4);

    // Level View status banner (shown only while editing an isolated Level)
    m_bannerWidget = new QWidget(root);
    m_bannerWidget->setStyleSheet(QStringLiteral(
        "QWidget { background: rgba(220, 140, 35, 90); border-left: 4px solid rgb(235, 160, 45); border-radius: 3px; }"));
    QHBoxLayout *bannerLay = new QHBoxLayout(m_bannerWidget);
    bannerLay->setContentsMargins(6, 3, 6, 3);
    m_bannerLabel = new QLabel(m_bannerWidget);
    m_bannerLabel->setStyleSheet(QStringLiteral("background: transparent; border: none; font-weight: bold;"));
    m_backToSceneBtn = new QPushButton(i18n("Back to Scene"), m_bannerWidget);
    m_backToSceneBtn->setFixedHeight(22);
    bannerLay->addWidget(m_bannerLabel, 1);
    bannerLay->addWidget(m_backToSceneBtn);
    m_bannerWidget->hide();
    rootLay->addWidget(m_bannerWidget);

    m_mainSplitter = new QSplitter(Qt::Vertical, root);
    rootLay->addWidget(m_mainSplitter, 1);

    // --- TOP PANE: Scene Cast (Folders + Level Cards) ---
    QWidget *castPane = new QWidget(m_mainSplitter);
    QVBoxLayout *castLay = new QVBoxLayout(castPane);
    castLay->setContentsMargins(0, 0, 0, 0);
    castLay->setSpacing(3);

    QHBoxLayout *castBar = new QHBoxLayout();
    castBar->setSpacing(3);
    QToolButton *newLvlBtn = new QToolButton(castPane);
    newLvlBtn->setText(i18n("+ Level"));
    newLvlBtn->setToolTip(i18n("Create a new single-layer animation Level inside the document"));
    QToolButton *newSymBtn = new QToolButton(castPane);
    newSymBtn->setText(i18n("+ Sub-Xsheet"));
    newSymBtn->setToolTip(i18n("Create a new multi-layer Sub-Xsheet (Line + Color group)"));
    QToolButton *collapseBtn = new QToolButton(castPane);
    collapseBtn->setText(i18n("Collapse"));
    collapseBtn->setToolTip(i18n("Collapse currently selected scene layers into a reusable Sub-Xsheet"));
    QToolButton *newFldBtn = new QToolButton(castPane);
    newFldBtn->setText(i18n("+ Folder"));
    newFldBtn->setToolTip(i18n("Create a virtual folder in the Scene Cast"));
    m_castViewBtn = new QToolButton(castPane);
    m_castViewBtn->setText(i18n("Icons"));
    m_castViewBtn->setToolTip(i18n("Toggle Scene Cast between Icons and List view"));
    QToolButton *cleanBtn = new QToolButton(castPane);
    cleanBtn->setText(i18n("Prune"));
    cleanBtn->setToolTip(i18n("Remove unused Levels not referenced in the Xsheet/Timeline"));
    castBar->addWidget(newLvlBtn);
    castBar->addWidget(newSymBtn);
    castBar->addWidget(collapseBtn);
    castBar->addWidget(newFldBtn);
    castBar->addStretch(1);
    castBar->addWidget(m_castViewBtn);
    castBar->addWidget(cleanBtn);
    castLay->addLayout(castBar);

    m_castSplitter = new QSplitter(Qt::Horizontal, castPane);
    m_folderTree = new CastFolderTree(m_castSplitter);
    m_folderTree->setMinimumWidth(80);
    m_folderTree->setContextMenuPolicy(Qt::CustomContextMenu);

    m_castList = new CastLevelList(m_castSplitter);
    m_castList->setViewMode(QListView::IconMode);
    m_castList->setIconSize(QSize(56, 56));
    m_castList->setGridSize(QSize(78, 86));
    m_castList->setContextMenuPolicy(Qt::CustomContextMenu);
    m_castList->setImageProvider([this]() { return image(); });

    m_castSplitter->setStretchFactor(0, 1);
    m_castSplitter->setStretchFactor(1, 3);
    castLay->addWidget(m_castSplitter, 1);

    // --- BOTTOM PANE: Level Strip (Raw Drawings Stack) ---
    QWidget *stripPane = new QWidget(m_mainSplitter);
    QVBoxLayout *stripLay = new QVBoxLayout(stripPane);
    stripLay->setContentsMargins(0, 0, 0, 0);
    stripLay->setSpacing(3);

    QHBoxLayout *stripBar = new QHBoxLayout();
    stripBar->setSpacing(3);
    m_stripHeader = new QLabel(i18n("Level Strip"), stripPane);
    m_stripHeader->setStyleSheet(QStringLiteral("font-weight: bold;"));
    QToolButton *addDrawBtn = new QToolButton(stripPane);
    addDrawBtn->setText(i18n("+ Drw"));
    addDrawBtn->setToolTip(i18n("Add a new blank drawing to the selected Level"));
    QToolButton *dupDrawBtn = new QToolButton(stripPane);
    dupDrawBtn->setText(i18n("Dup"));
    dupDrawBtn->setToolTip(i18n("Duplicate the selected drawing in this Level"));
    QToolButton *exposeBtn = new QToolButton(stripPane);
    exposeBtn->setText(i18n("Expose"));
    exposeBtn->setToolTip(i18n("Expose the selected Level/drawings onto the Xsheet/Timeline"));
    m_stripOrientBtn = new QToolButton(stripPane);
    m_stripOrientBtn->setText(i18n("Horiz"));
    m_stripOrientBtn->setToolTip(i18n("Toggle Level Strip orientation (Horizontal / Vertical)"));
    stripBar->addWidget(m_stripHeader, 1);
    stripBar->addWidget(addDrawBtn);
    stripBar->addWidget(dupDrawBtn);
    stripBar->addWidget(exposeBtn);
    stripBar->addWidget(m_stripOrientBtn);
    stripLay->addLayout(stripBar);

    m_stripList = new LevelStripList(stripPane);
    m_stripList->setViewMode(QListView::IconMode);
    m_stripList->setFlow(QListView::LeftToRight);
    m_stripList->setWrapping(true);
    m_stripList->setIconSize(QSize(56, 56));
    m_stripList->setGridSize(QSize(74, 80));
    m_stripList->setContextMenuPolicy(Qt::CustomContextMenu);
    m_stripList->setContextProviders([this]() { return image(); }, [this]() { return selectedLevel(); });
    stripLay->addWidget(m_stripList, 1);

    m_mainSplitter->setStretchFactor(0, 1);
    m_mainSplitter->setStretchFactor(1, 1);
    setWidget(root);

    m_refreshTimer.setSingleShot(true);
    m_refreshTimer.setInterval(120);
    connect(&m_refreshTimer, &QTimer::timeout, this, &LevelDock::refreshAll);

    // Connections
    connect(newLvlBtn, &QToolButton::clicked, this, &LevelDock::onNewPaintLevel);
    connect(newSymBtn, &QToolButton::clicked, this, &LevelDock::onNewSymbolLevel);
    connect(collapseBtn, &QToolButton::clicked, this, &LevelDock::onCollapseSelectedToSubXsheet);
    connect(newFldBtn, &QToolButton::clicked, this, &LevelDock::onNewFolder);
    connect(cleanBtn, &QToolButton::clicked, this, &LevelDock::onRemoveUnused);
    connect(m_castViewBtn, &QToolButton::clicked, this, &LevelDock::onToggleCastViewMode);
    connect(m_stripOrientBtn, &QToolButton::clicked, this, &LevelDock::onToggleStripOrientation);
    connect(addDrawBtn, &QToolButton::clicked, this, [this]() { onAddDrawing(false); });
    connect(dupDrawBtn, &QToolButton::clicked, this, [this]() { onAddDrawing(true); });
    connect(exposeBtn, &QToolButton::clicked, this, &LevelDock::onExposeSelectedLevel);
    connect(m_backToSceneBtn, &QPushButton::clicked, this, &LevelDock::onBackToScene);

    connect(m_folderTree, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem *cur, QTreeWidgetItem *) {
        if (m_updating || !cur) return;
        m_selectedFolder = cur->data(0, ROLE_FOLDER).toString();
        refreshCast();
    });
    connect(m_folderTree, &CastFolderTree::levelDroppedOnFolder, this, [this](const QString &lvlUuid, const QString &folder) {
        if (KisImageSP img = image()) {
            KisLevelCast::moveLevelToFolder(img, lvlUuid, folder);
            refreshCast();
        }
    });
    connect(m_folderTree, &QWidget::customContextMenuRequested, this, &LevelDock::onFolderContextMenu);
    connect(m_castList, &QWidget::customContextMenuRequested, this, &LevelDock::onCastContextMenu);
    connect(m_stripList, &QWidget::customContextMenuRequested, this, &LevelDock::onStripContextMenu);
    connect(m_castList, &QListWidget::itemClicked, this, &LevelDock::onCastItemClicked);
    connect(m_castList, &QListWidget::itemDoubleClicked, this, &LevelDock::onCastItemDoubleClicked);
    connect(m_stripList, &QListWidget::itemClicked, this, &LevelDock::onStripItemClicked);
    connect(m_stripList, &QListWidget::itemDoubleClicked, this, &LevelDock::onStripItemDoubleClicked);

    // F2 renames the selected Level / Sub-Xsheet (in Cast) or Drawing (in Level Strip)
    auto *renameLevelSc = new QShortcut(QKeySequence(Qt::Key_F2), m_castList);
    renameLevelSc->setContext(Qt::WidgetWithChildrenShortcut);
    connect(renameLevelSc, &QShortcut::activated, this, [this]() {
        KisNodeSP lvl = selectedLevel();
        if (!lvl) return;
        bool ok = false;
        const QString next = QInputDialog::getText(this, i18n("Rename Level / Sub-Xsheet"),
                                                   i18n("Name:"), QLineEdit::Normal, lvl->name(), &ok);
        if (ok && !next.trimmed().isEmpty()) {
            lvl->setName(next.trimmed());
            refreshAll();
        }
    });
    auto *renameDrwSc = new QShortcut(QKeySequence(Qt::Key_F2), m_stripList);
    renameDrwSc->setContext(Qt::WidgetWithChildrenShortcut);
    connect(renameDrwSc, &QShortcut::activated, this, [this]() {
        if (QListWidgetItem *it = m_stripList->currentItem()) {
            onStripItemDoubleClicked(it);
        }
    });

    connect(KisLevelViewController::instance(), &KisLevelViewController::sigLevelViewChanged,
            this, [this](bool, KisNodeSP, int) { refreshBanner(); });
}

KisImageSP LevelDock::image() const
{
    return m_canvas ? KisImageSP(m_canvas->image()) : KisImageSP();
}

KisViewManager *LevelDock::viewManager() const
{
    return m_canvas ? m_canvas->imageView()->viewManager() : nullptr;
}

KisNodeSP LevelDock::selectedLevel() const
{
    KisImageSP img = image();
    if (!img || m_selectedLevelUuid.isEmpty()) return KisNodeSP();
    return KisLayerUtils::findNodeByUuid(img->root(), QUuid(m_selectedLevelUuid));
}

QString LevelDock::selectedFolder() const
{
    return m_selectedFolder;
}

void LevelDock::setCanvas(KoCanvasBase *canvas)
{
    if (m_canvas) {
        if (KisImageSP img = m_canvas->image()) {
            disconnect(img.data(), nullptr, this, nullptr);
        }
    }
    m_thumbCache.clear();
    m_canvas = dynamic_cast<KisCanvas2 *>(canvas);
    if (m_canvas) {
        if (KisImageSP img = m_canvas->image()) {
            connect(img.data(), &KisImage::sigImageModified, this, &LevelDock::scheduleRefresh);
            connect(img.data(), &KisImage::sigIsolatedModeChanged, this, &LevelDock::refreshBanner);
        }
    }
    if (isVisible()) {
        refreshAll();
    } else {
        m_dirtyWhileHidden = true;
    }
}

void LevelDock::showEvent(QShowEvent *event)
{
    QDockWidget::showEvent(event);
    if (m_dirtyWhileHidden) {
        m_dirtyWhileHidden = false;
        refreshAll();
    }
}

void LevelDock::unsetCanvas()
{
    setCanvas(nullptr);
}

void LevelDock::scheduleRefresh()
{
    if (!isVisible()) {
        m_dirtyWhileHidden = true;
        return;
    }
    if (!m_refreshTimer.isActive()) m_refreshTimer.start();
}

QIcon LevelDock::cachedCardIcon(KisNodeSP lvl, int drawing, bool isSymbol)
{
    if (!lvl) return makeCardIcon(QImage(), isSymbol);
    quint64 seq = 0;
    if (KisPaintLayer *pl = qobject_cast<KisPaintLayer *>(lvl.data())) {
        seq = pl->paintDevice() ? quint64(pl->paintDevice()->sequenceNumber()) : 0;
    } else if (KisGroupLayer *grp = qobject_cast<KisGroupLayer *>(lvl.data())) {
        for (KisNodeSP c = grp->firstChild(); c; c = c->nextSibling()) {
            if (c->paintDevice()) seq ^= quint64(c->paintDevice()->sequenceNumber()) * 2654435761ULL;
        }
    }
    const QString key = QStringLiteral("%1:%2:%3").arg(lvl->uuid().toString()).arg(drawing).arg(isSymbol ? 1 : 0);
    auto it = m_thumbCache.constFind(key);
    if (it != m_thumbCache.constEnd() && it->first == seq) {
        return it->second;
    }
    const QImage thumb = KisLevelCast::drawingThumbnail(lvl, drawing, 56);
    QIcon icon = makeCardIcon(thumb, isSymbol);
    m_thumbCache.insert(key, {seq, icon});
    return icon;
}

void LevelDock::refreshAll()
{
    refreshBanner();
    refreshFolders();
    refreshCast();
    refreshStrip();
}

void LevelDock::refreshBanner()
{
    // Level View / Sub-Xsheet banner now floats directly over the canvas (AnimToolsPlugin)
    m_bannerWidget->hide();
}

void LevelDock::refreshFolders()
{
    m_updating = true;
    const QSignalBlocker blocker(m_folderTree);
    m_folderTree->clear();

    KisImageSP img = image();
    if (!img) {
        m_updating = false;
        return;
    }

    auto *rootItem = new QTreeWidgetItem(m_folderTree, {i18n("Cast")});
    rootItem->setData(0, ROLE_FOLDER, QString());
    rootItem->setIcon(0, KisIconUtils::loadIcon(QStringLiteral("folder")));
    rootItem->setExpanded(true);

    QTreeWidgetItem *toSelect = rootItem;
    for (const QString &f : KisLevelCast::folders(img)) {
        if (f.isEmpty()) continue;
        auto *item = new QTreeWidgetItem(rootItem, {f});
        item->setData(0, ROLE_FOLDER, f);
        item->setIcon(0, KisIconUtils::loadIcon(QStringLiteral("folder")));
        if (f == m_selectedFolder) toSelect = item;
    }
    m_folderTree->setCurrentItem(toSelect);
    m_updating = false;
}

void LevelDock::refreshCast()
{
    const QSignalBlocker blocker(m_castList);
    m_castList->clear();

    KisImageSP img = image();
    if (!img) return;

    const QList<KisNodeSP> levels = KisLevelCast::levelsInFolder(img, m_selectedFolder, m_selectedFolder.isEmpty());
    bool foundSelected = false;
    for (const KisNodeSP &lvl : levels) {
        const QString uuid = lvl->uuid().toString();
        const bool isSym = KisLevelCast::isSymbolLevel(lvl.data());
        const QList<int> drws = KisLevelCast::levelDrawings(lvl);
        const int uses = KisLevelCast::levelUsageCount(img, uuid);
        const QIcon icon = drws.isEmpty() ? makeCardIcon(QImage(), isSym) : cachedCardIcon(lvl, drws.first(), isSym);

        const QString label = m_castIconMode
            ? QStringLiteral("%1\n[%2]").arg(lvl->name()).arg(drws.size())
            : QStringLiteral("%1  (%2 drw · %3)")
                  .arg(lvl->name())
                  .arg(drws.size())
                  .arg(uses > 0 ? i18np("used 1x", "used %1x", uses) : i18n("unused"));

        auto *it = new QListWidgetItem(icon, label, m_castList);
        it->setData(ROLE_UUID, uuid);
        it->setToolTip(i18n("%1 (%2)\n%3 drawings · %4\nClick: view in Level Strip · Double-click: edit in Level View · Drag onto Xsheet/Timeline to expose",
                            lvl->name(),
                            isSym ? i18n("Sub-Xsheet") : i18n("Cel Level"),
                            drws.size(),
                            uses > 0 ? i18np("used in 1 column", "used in %1 columns", uses) : i18n("unused")));
        if (uses == 0) {
            it->setForeground(QColor(150, 150, 160));
        }
        if (uuid == m_selectedLevelUuid) {
            m_castList->setCurrentItem(it);
            foundSelected = true;
        }
    }
    if (!foundSelected && m_castList->count() > 0 && m_selectedLevelUuid.isEmpty()) {
        m_castList->setCurrentRow(0);
        m_selectedLevelUuid = m_castList->item(0)->data(ROLE_UUID).toString();
    }
}

void LevelDock::refreshStrip()
{
    const QSignalBlocker blocker(m_stripList);
    m_stripList->clear();

    KisImageSP img = image();
    KisNodeSP lvl = selectedLevel();
    if (!img || !lvl) {
        m_stripHeader->setText(i18n("Level Strip (no level selected)"));
        return;
    }

    const bool isSym = KisLevelCast::isSymbolLevel(lvl.data());
    const QList<int> drws = KisLevelCast::levelDrawings(lvl);
    m_stripHeader->setText(i18n("Level Strip: %1 (%2)", lvl->name(), drws.size()));

    for (int i = 0; i < drws.size(); ++i) {
        const int d = drws[i];
        const QString lbl = KisLevelCast::drawingLabel(img, lvl, d, i);
        auto *it = new QListWidgetItem(cachedCardIcon(lvl, d, isSym), lbl, m_stripList);
        it->setData(ROLE_DRAWING, d);
        it->setToolTip(i18n("Drawing %1 (slot %2)\nClick: edit in Level View · Double-click: rename · Drag onto Xsheet/Timeline to expose", lbl, d));
    }

    // OpenToonz-style trailing blank slot: click to create & edit a new drawing immediately!
    auto *addSlot = new QListWidgetItem(makeCardIcon(QImage(), isSym, true), i18n("+ New"), m_stripList);
    addSlot->setData(ROLE_DRAWING, TRAILING_NEW_SLOT);
    addSlot->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
    addSlot->setToolTip(i18n("Click to add a new blank drawing and edit it in Level View"));
}

void LevelDock::onNewPaintLevel()
{
    KisImageSP img = image();
    if (!img) return;
    bool ok = false;
    const QString name = QInputDialog::getText(this, i18n("New Level"), i18n("Level name:"),
                                               QLineEdit::Normal, i18n("Level %1", KisLevelCast::allLevels(img).size() + 1), &ok);
    if (!ok || name.trimmed().isEmpty()) return;

    KisPaintLayerSP lvl = KisLevelCast::createPaintLevel(img, name.trimmed(), m_selectedFolder);
    if (!lvl) return;
    // OpenToonz-native behavior: auto-expose the new Level at the current frame on the Xsheet
    const int curFrame = img->animationInterface() ? img->animationInterface()->currentUITime() : 0;
    KisLevelCast::exposeLevel(img, lvl, curFrame);
    m_selectedLevelUuid = lvl->uuid().toString();
    refreshAll();
    if (KisViewManager *vm = viewManager()) {
        QTimer::singleShot(0, this, [vm, lvl]() {
            KisLevelViewController::instance()->enterLevelView(vm, lvl, 0);
        });
    }
}

void LevelDock::onNewSymbolLevel()
{
    KisImageSP img = image();
    if (!img) return;
    bool ok = false;
    const QString name = QInputDialog::getText(this, i18n("New Sub-Xsheet"), i18n("Sub-Xsheet name:"),
                                               QLineEdit::Normal, i18n("Sub-Xsheet %1", KisLevelCast::allLevels(img).size() + 1), &ok);
    if (!ok || name.trimmed().isEmpty()) return;

    KisGroupLayerSP sym = KisLevelCast::createSymbolLevel(img, name.trimmed(), m_selectedFolder);
    if (!sym) return;
    // OpenToonz-native behavior: auto-expose the new Sub-Xsheet at the current frame on the Xsheet
    const int curFrame = img->animationInterface() ? img->animationInterface()->currentUITime() : 0;
    KisLevelCast::exposeLevel(img, sym, curFrame);
    m_selectedLevelUuid = sym->uuid().toString();
    refreshAll();
    if (KisViewManager *vm = viewManager()) {
        QTimer::singleShot(0, this, [vm, sym]() {
            KisLevelViewController::instance()->enterLevelView(vm, sym, 0);
        });
    }
}

void LevelDock::onCollapseSelectedToSubXsheet()
{
    KisImageSP img = image();
    KisViewManager *vm = viewManager();
    if (!img || !vm || !vm->nodeManager()) return;

    KisNodeList nodes = vm->nodeManager()->selectedNodes();
    if (nodes.isEmpty() && vm->activeNode()) {
        nodes.append(vm->activeNode());
    }
    KisNodeList sceneNodes;
    for (const KisNodeSP &n : nodes) {
        if (n && n != img->root() && !KisLevelCast::isLevelsRoot(n.data()) && !KisLevelCast::isInsideLevelsRoot(n.data())) {
            sceneNodes.append(n);
        }
    }
    if (sceneNodes.isEmpty()) return;

    bool ok = false;
    const QString defName = (sceneNodes.size() == 1)
        ? sceneNodes.first()->name()
        : i18n("Sub-Xsheet %1", KisLevelCast::allLevels(img).size() + 1);
    const QString name = QInputDialog::getText(this, i18n("Collapse to Sub-Xsheet"), i18n("Sub-Xsheet name:"),
                                               QLineEdit::Normal, defName, &ok);
    if (!ok || name.trimmed().isEmpty()) return;

    if (KisNodeSP exposed = KisLevelCast::collapseToSubXsheet(img, sceneNodes, name.trimmed(), m_selectedFolder)) {
        if (KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(exposed.data())) {
            m_selectedLevelUuid = sp->drawingSetUuid();
        }
        vm->nodeManager()->slotNonUiActivatedNode(exposed);
        refreshAll();
    }
}

void LevelDock::onNewFolder()
{
    KisImageSP img = image();
    if (!img) return;
    bool ok = false;
    const QString name = QInputDialog::getText(this, i18n("New Cast Folder"), i18n("Folder name:"),
                                               QLineEdit::Normal, i18n("Characters"), &ok);
    if (!ok || name.trimmed().isEmpty()) return;
    KisLevelCast::createFolder(img, name.trimmed());
    m_selectedFolder = name.trimmed();
    refreshFolders();
    refreshCast();
}

void LevelDock::onRemoveUnused()
{
    KisImageSP img = image();
    if (!img) return;
    const int removed = KisLevelCast::removeUnusedLevels(img);
    if (removed > 0) {
        m_selectedLevelUuid.clear();
        refreshAll();
    }
}

void LevelDock::onToggleCastViewMode()
{
    m_castIconMode = !m_castIconMode;
    m_castList->setViewMode(m_castIconMode ? QListView::IconMode : QListView::ListMode);
    m_castList->setGridSize(m_castIconMode ? QSize(78, 86) : QSize());
    m_castList->setIconSize(m_castIconMode ? QSize(56, 56) : QSize(28, 28));
    m_castViewBtn->setText(m_castIconMode ? i18n("Icons") : i18n("List"));
    refreshCast();
}

void LevelDock::onToggleStripOrientation()
{
    m_stripVertical = !m_stripVertical;
    m_stripList->setFlow(m_stripVertical ? QListView::TopToBottom : QListView::LeftToRight);
    m_stripList->setWrapping(!m_stripVertical);
    m_stripOrientBtn->setText(m_stripVertical ? i18n("Vert") : i18n("Horiz"));
}

void LevelDock::onCastItemClicked(QListWidgetItem *item)
{
    if (!item) return;
    m_selectedLevelUuid = item->data(ROLE_UUID).toString();
    refreshStrip();
}

void LevelDock::onCastItemDoubleClicked(QListWidgetItem *item)
{
    if (!item) return;
    m_selectedLevelUuid = item->data(ROLE_UUID).toString();
    refreshStrip();
    KisNodeSP lvl = selectedLevel();
    if (lvl && viewManager()) {
        const QList<int> drws = KisLevelCast::levelDrawings(lvl);
        KisLevelViewController::instance()->enterLevelView(viewManager(), lvl, drws.isEmpty() ? 0 : drws.first());
    }
}

void LevelDock::onStripItemClicked(QListWidgetItem *item)
{
    if (!item) return;
    KisNodeSP lvl = selectedLevel();
    if (!lvl) return;
    const int d = item->data(ROLE_DRAWING).toInt();
    if (d == TRAILING_NEW_SLOT) {
        onAddDrawing(false);
        return;
    }
    if (KisViewManager *vm = viewManager()) {
        KisLevelViewController::instance()->enterLevelView(vm, lvl, d);
    }
}

void LevelDock::onStripItemDoubleClicked(QListWidgetItem *item)
{
    if (!item) return;
    KisImageSP img = image();
    KisNodeSP lvl = selectedLevel();
    const int d = item->data(ROLE_DRAWING).toInt();
    if (!img || !lvl || d < 0) return;
    bool ok = false;
    const QString cur = KisSpriteLayer::drawingName(img, lvl->uuid().toString(), d);
    const QString next = QInputDialog::getText(this, i18n("Rename Drawing (TFrameId)"),
                                               i18n("Drawing label (e.g. 1, 2a, smile):"),
                                               QLineEdit::Normal, cur, &ok);
    if (!ok) return;
    KisSpriteLayer::setDrawingName(img, lvl->uuid().toString(), d, next.trimmed());
    refreshStrip();
}

void LevelDock::onAddDrawing(bool duplicate)
{
    KisImageSP img = image();
    KisNodeSP lvl = selectedLevel();
    if (!img || !lvl) return;
    int srcTime = -1;
    if (QListWidgetItem *cur = m_stripList->currentItem()) {
        srcTime = cur->data(ROLE_DRAWING).toInt();
    }
    const int fresh = KisLevelCast::addDrawingToLevel(img, lvl, duplicate, srcTime);
    if (fresh >= 0) {
        refreshAll();
        if (KisViewManager *vm = viewManager()) {
            KisLevelViewController::instance()->enterLevelView(vm, lvl, fresh);
        }
    }
}

void LevelDock::onExposeSelectedLevel()
{
    KisImageSP img = image();
    KisNodeSP lvl = selectedLevel();
    if (!img || !lvl) return;

    QList<int> drawings;
    for (QListWidgetItem *it : m_stripList->selectedItems()) {
        const int d = it->data(ROLE_DRAWING).toInt();
        if (d >= 0) drawings.append(d);
    }
    std::sort(drawings.begin(), drawings.end());

    // If currently stepped inside a Sub-Xsheet (and exposing a different Level/Sub-Xsheet),
    // expose it directly inside that open Sub-Xsheet (true OpenToonz nested Sub-Xsheet workflow!).
    auto *ctrl = KisLevelViewController::instance();
    KisGroupLayer *openSub = ctrl->isInLevelView(img)
        ? qobject_cast<KisGroupLayer *>(ctrl->activeLevel(img).data())
        : nullptr;
    if (openSub && lvl.data() != openSub) {
        const int curFrame = img->animationInterface()->currentUITime();
        KisSpriteLayer *activeSprite = viewManager()
            ? qobject_cast<KisSpriteLayer *>(viewManager()->activeNode().data())
            : nullptr;
        KisLevelCast::exposeLevel(img, lvl, curFrame, activeSprite, drawings, KisNodeSP(), KisNodeSP(openSub));
        refreshCast();
        return;
    }

    // Otherwise exit Level View and expose cleanly at the Scene playhead
    const int startFrame = ctrl->isInLevelView(img)
        ? ctrl->savedSceneTime(img)
        : img->animationInterface()->currentUITime();
    if (ctrl->isInLevelView(img) && viewManager()) {
        ctrl->exitLevelView(viewManager(), true);
    }

    KisSpriteLayer *activeSprite = viewManager()
        ? qobject_cast<KisSpriteLayer *>(viewManager()->activeNode().data())
        : nullptr;
    KisLevelCast::exposeLevel(img, lvl, startFrame, activeSprite, drawings);
    refreshCast();
}

void LevelDock::onBackToScene()
{
    if (KisViewManager *vm = viewManager()) {
        KisLevelViewController::instance()->exitLevelView(vm, true);
    }
}

void LevelDock::onFolderContextMenu(const QPoint &pos)
{
    QTreeWidgetItem *it = m_folderTree->itemAt(pos);
    KisImageSP img = image();
    if (!it || !img) return;
    const QString folder = it->data(0, ROLE_FOLDER).toString();
    QMenu menu(this);
    menu.addAction(i18n("New Folder..."), this, &LevelDock::onNewFolder);
    if (!folder.isEmpty()) {
        menu.addAction(i18n("Rename Folder..."), [this, img, folder]() {
            bool ok = false;
            const QString next = QInputDialog::getText(this, i18n("Rename Folder"), i18n("New name:"),
                                                       QLineEdit::Normal, folder, &ok);
            if (ok && !next.trimmed().isEmpty()) {
                KisLevelCast::renameFolder(img, folder, next.trimmed());
                m_selectedFolder = next.trimmed();
                refreshFolders();
                refreshCast();
            }
        });
        menu.addAction(i18n("Delete Folder"), [this, img, folder]() {
            KisLevelCast::removeFolder(img, folder);
            m_selectedFolder.clear();
            refreshFolders();
            refreshCast();
        });
    }
    menu.exec(m_folderTree->mapToGlobal(pos));
}

void LevelDock::onCastContextMenu(const QPoint &pos)
{
    KisImageSP img = image();
    if (!img) return;
    QListWidgetItem *it = m_castList->itemAt(pos);
    QMenu menu(this);
    if (it) {
        m_selectedLevelUuid = it->data(ROLE_UUID).toString();
        KisNodeSP lvl = selectedLevel();
        if (lvl) {
            menu.addAction(i18n("Edit in Level View"), [this, it]() { onCastItemDoubleClicked(it); });
            menu.addAction(i18n("Expose in Xsheet / Timeline"), this, &LevelDock::onExposeSelectedLevel);
            menu.addSeparator();
            menu.addAction(i18n("Rename Level..."), [this, lvl]() mutable {
                bool ok = false;
                const QString next = QInputDialog::getText(this, i18n("Rename Level"), i18n("Level name:"),
                                                           QLineEdit::Normal, lvl->name(), &ok);
                if (ok && !next.trimmed().isEmpty()) {
                    lvl->setName(next.trimmed());
                    refreshAll();
                }
            });
            QMenu *moveMenu = menu.addMenu(i18n("Move to Folder"));
            for (const QString &f : KisLevelCast::folders(img)) {
                moveMenu->addAction(f.isEmpty() ? i18n("Cast (Root)") : f, [this, img, lvl, f]() {
                    KisLevelCast::moveLevelToFolder(img, lvl->uuid().toString(), f);
                    refreshCast();
                });
            }
            const int uses = KisLevelCast::levelUsageCount(img, lvl->uuid().toString());
            QAction *delAct = menu.addAction(i18n("Delete Level"), [this, img, lvl]() {
                KUndo2Command *cmd = new KisImageLayerRemoveCommand(img, lvl);
                KisProcessingApplicator::runSingleCommandStroke(img, cmd,
                                                                KisStrokeJobData::BARRIER,
                                                                KisStrokeJobData::EXCLUSIVE);
                m_selectedLevelUuid.clear();
                refreshAll();
            });
            delAct->setEnabled(uses == 0 && KisLevelCast::isInsideLevelsRoot(lvl.data()));
        }
        menu.addSeparator();
    }
    menu.addAction(i18n("New Level..."), this, &LevelDock::onNewPaintLevel);
    menu.addAction(i18n("New Sub-Xsheet..."), this, &LevelDock::onNewSymbolLevel);
    menu.addAction(i18n("Collapse Selected Layers to Sub-Xsheet..."), this, &LevelDock::onCollapseSelectedToSubXsheet);
    menu.addAction(i18n("Remove Unused Levels"), this, &LevelDock::onRemoveUnused);
    menu.exec(m_castList->mapToGlobal(pos));
}

void LevelDock::onStripContextMenu(const QPoint &pos)
{
    KisImageSP img = image();
    KisNodeSP lvl = selectedLevel();
    if (!img || !lvl) return;
    QListWidgetItem *it = m_stripList->itemAt(pos);
    QMenu menu(this);
    menu.addAction(i18n("Add Blank Drawing"), [this]() { onAddDrawing(false); });
    menu.addAction(i18n("Duplicate Drawing"), [this]() { onAddDrawing(true); });
    if (it && it->data(ROLE_DRAWING).toInt() >= 0) {
        menu.addAction(i18n("Rename Drawing (TFrameId)..."), [this, it]() { onStripItemDoubleClicked(it); });
        const QList<int> allDrws = KisLevelCast::levelDrawings(lvl);
        QList<int> toDelete;
        for (QListWidgetItem *sel : m_stripList->selectedItems()) {
            const int d = sel->data(ROLE_DRAWING).toInt();
            if (d >= 0) toDelete << d;
        }
        if (toDelete.isEmpty()) toDelete << it->data(ROLE_DRAWING).toInt();
        QAction *delDrwAct = menu.addAction(
            toDelete.size() > 1 ? i18n("Delete %1 Drawings", toDelete.size()) : i18n("Delete Drawing"),
            [this, img, lvl, toDelete]() {
                KUndo2Command *cmd = new KisCommandUtils::LambdaCommand(
                    kundo2_i18n("Delete Level Drawing"),
                    [lvl, toDelete]() -> KUndo2Command * {
                        KUndo2Command *parent = new KUndo2Command();
                        auto removeOnNode = [&](KisNodeSP n) {
                            if (auto *ch = dynamic_cast<KisRasterKeyframeChannel *>(
                                    n->getKeyframeChannel(KisKeyframeChannel::Raster.id()))) {
                                for (int d : toDelete) {
                                    if (ch->keyframeAt(d) && ch->keyframeCount() > 1) {
                                        ch->removeKeyframe(d, parent);
                                    }
                                }
                            }
                        };
                        if (qobject_cast<const KisGroupLayer *>(lvl.data())) {
                            KisLayerUtils::recursiveApplyNodes(lvl, removeOnNode);
                        } else {
                            removeOnNode(lvl);
                        }
                        return parent;
                    });
                KisProcessingApplicator::runSingleCommandStroke(img, cmd,
                                                                KisStrokeJobData::BARRIER,
                                                                KisStrokeJobData::EXCLUSIVE);
                const QString uuid = lvl->uuid().toString();
                KisLayerUtils::recursiveApplyNodes(img->root(), [uuid](KisNodeSP n) {
                    if (KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(n.data())) {
                        if (sp->drawingSetUuid() == uuid) sp->resyncAll();
                    }
                });
                refreshAll();
            });
        delDrwAct->setEnabled(allDrws.size() > 1);
    }
    menu.addSeparator();
    menu.addAction(i18n("Expose Selected in Xsheet / Timeline"), this, &LevelDock::onExposeSelectedLevel);
    if (auto *pl = qobject_cast<KisPaintLayer *>(lvl.data())) {
        const QList<int> drws = KisLevelCast::levelDrawings(lvl);
        if (drws.size() >= 2) {
            menu.addAction(i18n("Reverse Level Order"), [this, img, pl, drws]() {
                KisXsheetTimingOps::runReverseFrames(img, KisNodeSP(pl), drws.first(), drws.last());
                refreshStrip();
            });
        }
    }
    menu.exec(m_stripList->mapToGlobal(pos));
}

// =========================================================================
// Plugin & Factory Registration
// =========================================================================

class LevelDockFactory : public KoDockFactoryBase
{
public:
    QString id() const override { return QStringLiteral("LevelDocker"); }
    DockPosition defaultDockPosition() const override { return DockRight; }
    QDockWidget *createDockWidget() override
    {
        auto *dock = new LevelDock();
        dock->setObjectName(id());
        return dock;
    }
};

class LevelDockerPlugin : public QObject
{
    Q_OBJECT
public:
    LevelDockerPlugin(QObject *parent, const QVariantList &)
        : QObject(parent)
    {
        KoDockRegistry::instance()->add(new LevelDockFactory());
    }
};

K_PLUGIN_FACTORY_WITH_JSON(LevelDockerPluginFactory, "krita_leveldocker.json",
                           registerPlugin<LevelDockerPlugin>();)

#include "LevelDocker.moc"
