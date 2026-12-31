/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "OtPaletteDocker.h"

#include <QCursor>
#include <QDialog>
#include <QDialogButtonBox>
#include <QComboBox>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPushButton>
#include <QSignalBlocker>
#include <QToolButton>
#include <QUuid>
#include <QVBoxLayout>

#include <KConfigGroup>
#include <KSharedConfig>
#include <KisColorSelectorInterface.h>
#include <KisVisualColorSelector.h>
#include <KoColor.h>
#include <KoColorDisplayRendererInterface.h>
#include <KoDockFactoryBase.h>
#include <KoDockRegistry.h>
#include <KoTriangleColorSelector.h>
#include <klocalizedstring.h>
#include <kpluginfactory.h>
#include <kundo2command.h>

#include <KisLevelCast.h>
#include <KisSpriteLayer.h>
#include <KisView.h>
#include <KisViewManager.h>
#include <kis_canvas_resource_provider.h>
#include <kis_command_utils.h>
#include <kis_display_color_converter.h>
#include <kis_group_layer.h>
#include <kis_image.h>
#include <kis_node_manager.h>
#include <kis_paint_layer.h>
#include <kis_processing_applicator.h>

namespace {
constexpr int ROLE_STYLE_ID = Qt::UserRole + 1;

QIcon makeSwatchIcon(const QColor &c, int styleId, bool active)
{
    QPixmap pm(44, 34);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setBrush(c.isValid() ? c : Qt::transparent);
    p.setPen(QPen(active ? QColor(255, 215, 80) : QColor(40, 44, 52), active ? 2.5 : 1.2));
    p.drawRoundedRect(2, 2, 40, 30, 5, 5);

    // Subtle style ID badge in top-left corner
    const bool lightBg = c.isValid() && (0.299 * c.red() + 0.587 * c.green() + 0.114 * c.blue() > 145.0);
    p.setPen(lightBg ? QColor(25, 25, 30, 200) : QColor(245, 245, 250, 215));
    QFont f = p.font();
    f.setPointSize(8);
    f.setBold(true);
    p.setFont(f);
    p.drawText(QRect(5, 3, 34, 14), Qt::AlignLeft | Qt::AlignTop, QStringLiteral("#%1").arg(styleId));
    p.end();
    return QIcon(pm);
}
} // namespace

OtPaletteDock::OtPaletteDock()
    : QDockWidget(i18n("OpenToonz: Palette"))
{
    QWidget *root = new QWidget(this);
    QVBoxLayout *lay = new QVBoxLayout(root);
    lay->setContentsMargins(4, 4, 4, 4);
    lay->setSpacing(4);

    // Target indicator (active Level / Sub-Xsheet / Layer)
    m_targetLabel = new QLabel(i18n("Target: (none)"), root);
    m_targetLabel->setStyleSheet(QStringLiteral("color: #9aa4b4; font-size: 11px;"));
    lay->addWidget(m_targetLabel);

    // Row 1: Palette selector + New + Bind + Studio
    QHBoxLayout *palRow = new QHBoxLayout();
    palRow->setSpacing(3);
    m_paletteCombo = new QComboBox(root);
    m_paletteCombo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    QToolButton *newPalBtn = new QToolButton(root);
    newPalBtn->setText(i18n("+ Pal"));
    newPalBtn->setToolTip(i18n("Create a new linked character palette and bind it to the active Level/Sub-Xsheet"));
    QToolButton *renPalBtn = new QToolButton(root);
    renPalBtn->setText(i18n("Ren"));
    renPalBtn->setToolTip(i18n("Rename the current palette"));
    m_bindBtn = new QToolButton(root);
    m_bindBtn->setText(i18n("Bind"));
    m_bindBtn->setToolTip(i18n("Bind this palette to the active Level / Sub-Xsheet / Layer"));
    m_studioBtn = new QToolButton(root);
    m_studioBtn->setText(i18n("Studio"));
    m_studioBtn->setToolTip(i18n("Save to or load from shared Studio Palettes"));
    palRow->addWidget(m_paletteCombo, 1);
    palRow->addWidget(newPalBtn);
    palRow->addWidget(renPalBtn);
    palRow->addWidget(m_bindBtn);
    palRow->addWidget(m_studioBtn);
    lay->addLayout(palRow);

    // Row 2: Palette Variant selector (Base / Night / Sunset / ...)
    QHBoxLayout *varRow = new QHBoxLayout();
    varRow->setSpacing(3);
    varRow->addWidget(new QLabel(i18n("Variant:"), root));
    m_variantCombo = new QComboBox(root);
    m_variantCombo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    QToolButton *newVarBtn = new QToolButton(root);
    newVarBtn->setText(i18n("+ Var"));
    newVarBtn->setToolTip(i18n("Create a new lighting variant (e.g. Night, Sunset)"));
    varRow->addWidget(m_variantCombo, 1);
    varRow->addWidget(newVarBtn);
    lay->addLayout(varRow);

    // Swatch Grid
    m_swatchList = new QListWidget(root);
    m_swatchList->setViewMode(QListView::IconMode);
    m_swatchList->setResizeMode(QListView::Adjust);
    m_swatchList->setMovement(QListView::Static);
    m_swatchList->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_swatchList->setIconSize(QSize(44, 34));
    m_swatchList->setGridSize(QSize(64, 56));
    m_swatchList->setSpacing(2);
    m_swatchList->setWordWrap(true);
    m_swatchList->setContextMenuPolicy(Qt::CustomContextMenu);
    lay->addWidget(m_swatchList, 1);

    // Bottom Action Bar
    QHBoxLayout *btnRow = new QHBoxLayout();
    btnRow->setSpacing(3);
    QToolButton *addStyleBtn = new QToolButton(root);
    addStyleBtn->setText(i18n("+ Style"));
    addStyleBtn->setToolTip(i18n("Add a new swatch from the current foreground color"));
    QToolButton *editBtn = new QToolButton(root);
    editBtn->setText(i18n("Edit Color"));
    editBtn->setToolTip(i18n("Live-edit the selected swatch color across all frames"));
    QToolButton *indexBtn = new QToolButton(root);
    indexBtn->setText(i18n("Index Art"));
    indexBtn->setToolTip(i18n("Index existing RGBA drawings in the active Level/Sub-Xsheet using this palette"));
    QToolButton *delBtn = new QToolButton(root);
    delBtn->setText(i18n("Del"));
    delBtn->setToolTip(i18n("Remove the selected swatch from this palette"));
    btnRow->addWidget(addStyleBtn);
    btnRow->addWidget(editBtn);
    btnRow->addWidget(indexBtn);
    btnRow->addStretch(1);
    btnRow->addWidget(delBtn);
    lay->addLayout(btnRow);

    setWidget(root);

    connect(newPalBtn, &QToolButton::clicked, this, &OtPaletteDock::onNewPalette);
    connect(renPalBtn, &QToolButton::clicked, this, &OtPaletteDock::onRenamePalette);
    connect(m_bindBtn, &QToolButton::clicked, this, &OtPaletteDock::onBindPalette);
    connect(m_studioBtn, &QToolButton::clicked, this, &OtPaletteDock::onStudioMenu);
    connect(m_paletteCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, &OtPaletteDock::onPaletteComboChanged);
    connect(m_variantCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, &OtPaletteDock::onVariantComboChanged);
    connect(newVarBtn, &QToolButton::clicked, this, &OtPaletteDock::onNewVariant);
    connect(m_swatchList, &QListWidget::itemClicked, this, &OtPaletteDock::onSwatchClicked);
    connect(m_swatchList, &QListWidget::itemDoubleClicked, this, &OtPaletteDock::onSwatchDoubleClicked);
    connect(m_swatchList, &QWidget::customContextMenuRequested, this, &OtPaletteDock::onSwatchContextMenu);
    connect(addStyleBtn, &QToolButton::clicked, this, &OtPaletteDock::onAddStyle);
    connect(editBtn, &QToolButton::clicked, this, &OtPaletteDock::onEditSelectedStyleColor);
    connect(indexBtn, &QToolButton::clicked, this, &OtPaletteDock::onIndexExistingArt);
    connect(delBtn, &QToolButton::clicked, this, &OtPaletteDock::onDeleteSelectedStyle);

    connect(KisLinkedPaletteManager::instance(), &KisLinkedPaletteManager::sigPalettesChanged,
            this, [this](KisImage *changedImg) {
                if (image() && image().data() == changedImg && isVisible()) {
                    refreshAll();
                }
            });
    connect(KisLevelViewController::instance(), &KisLevelViewController::sigLevelViewChanged,
            this, [this](bool, KisNodeSP, int) { syncPaletteForActiveNode(); });
}

void OtPaletteDock::setCanvas(KoCanvasBase *canvas)
{
    if (m_canvas) {
        if (KisViewManager *vm = m_canvas->viewManager()) {
            if (vm->nodeManager()) disconnect(vm->nodeManager(), nullptr, this, nullptr);
        }
    }
    m_canvas = dynamic_cast<KisCanvas2 *>(canvas);
    if (m_canvas && m_canvas->viewManager() && m_canvas->viewManager()->nodeManager()) {
        connect(m_canvas->viewManager()->nodeManager(), &KisNodeManager::sigNodeActivated,
                this, [this](KisNodeSP) { syncPaletteForActiveNode(); });
    }
    if (isVisible()) {
        syncPaletteForActiveNode();
    } else {
        m_dirtyWhileHidden = true;
    }
}

void OtPaletteDock::unsetCanvas()
{
    setCanvas(nullptr);
}

void OtPaletteDock::showEvent(QShowEvent *event)
{
    QDockWidget::showEvent(event);
    if (m_dirtyWhileHidden) {
        m_dirtyWhileHidden = false;
        syncPaletteForActiveNode();
    }
}

KisImageSP OtPaletteDock::image() const
{
    return m_canvas ? KisImageSP(m_canvas->image()) : KisImageSP();
}

KisViewManager *OtPaletteDock::viewManager() const
{
    return m_canvas ? m_canvas->viewManager() : nullptr;
}

KisNodeSP OtPaletteDock::activeTargetLevel() const
{
    KisImageSP img = image();
    if (!img) return KisNodeSP();
    if (KisLevelViewController::instance()->isInLevelView(img)) {
        if (KisNodeSP lvl = KisLevelViewController::instance()->activeLevel(img)) return lvl;
    }
    KisNodeSP active = viewManager() ? viewManager()->activeNode() : KisNodeSP();
    if (!active) return KisNodeSP();
    if (KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(active.data())) {
        if (KisNodeSP set = sp->drawingSet()) return set;
    }
    return active;
}

KisLinkedPalette OtPaletteDock::currentPalette(bool *found) const
{
    return KisLinkedPaletteManager::instance()->paletteById(image(), m_currentPaletteId, found);
}

int OtPaletteDock::selectedStyleId() const
{
    if (QListWidgetItem *it = m_swatchList->currentItem()) {
        return it->data(ROLE_STYLE_ID).toInt();
    }
    const QList<QListWidgetItem *> sel = m_swatchList->selectedItems();
    if (!sel.isEmpty()) {
        return sel.first()->data(ROLE_STYLE_ID).toInt();
    }
    return 0;
}

void OtPaletteDock::updateTargetStatus()
{
    KisImageSP img = image();
    KisNodeSP target = activeTargetLevel();
    if (!img || !target) {
        m_targetLabel->setText(i18n("Target: (none)"));
        m_targetLabel->setStyleSheet(QStringLiteral("color: #9aa4b4; font-size: 11px;"));
        m_bindBtn->setText(i18n("Bind"));
        m_bindBtn->setStyleSheet(QString());
        return;
    }

    auto *mgr = KisLinkedPaletteManager::instance();
    const QString directBound = mgr->boundPaletteId(img, target->uuid().toString());
    const QString resolvedBound = mgr->resolvePaletteIdForNode(img, target.data());

    if (!resolvedBound.isEmpty()) {
        bool palOk = false;
        const KisLinkedPalette boundPal = mgr->paletteById(img, resolvedBound, &palOk);
        const QString palName = palOk ? boundPal.name : resolvedBound;
        if (directBound == resolvedBound) {
            m_targetLabel->setText(i18n("Target: %1 · linked to \"%2\"", target->name(), palName));
        } else {
            m_targetLabel->setText(i18n("Target: %1 · inherited \"%2\"", target->name(), palName));
        }
        m_targetLabel->setStyleSheet(QStringLiteral("color: #7ee08a; font-size: 11px; font-weight: bold;"));
    } else {
        m_targetLabel->setText(i18n("Target: %1 (unbound)", target->name()));
        m_targetLabel->setStyleSheet(QStringLiteral("color: #d8a657; font-size: 11px;"));
    }

    const bool isDirectlyBoundToCurrent = (!m_currentPaletteId.isEmpty() && directBound == m_currentPaletteId);
    if (isDirectlyBoundToCurrent) {
        m_bindBtn->setText(i18n("Unbind"));
        m_bindBtn->setToolTip(i18n("Unbind this palette from '%1'", target->name()));
        m_bindBtn->setStyleSheet(QStringLiteral("color: #7ee08a; font-weight: bold;"));
    } else {
        m_bindBtn->setText(i18n("Bind"));
        m_bindBtn->setToolTip(m_currentPaletteId.isEmpty()
            ? i18n("Create a new linked palette and bind it to '%1'", target->name())
            : i18n("Bind the selected palette to '%1'", target->name()));
        m_bindBtn->setStyleSheet(QString());
    }
}

void OtPaletteDock::syncPaletteForActiveNode()
{
    KisImageSP img = image();
    KisNodeSP target = activeTargetLevel();
    if (img && target) {
        const QString bound = KisLinkedPaletteManager::instance()->resolvePaletteIdForNode(img, target.data());
        if (!bound.isEmpty()) {
            m_currentPaletteId = bound;
        }
    }
    refreshAll();
}

void OtPaletteDock::refreshAll()
{
    refreshPaletteCombo();
    refreshVariantCombo();
    refreshSwatches();
    updateTargetStatus();
}

void OtPaletteDock::refreshPaletteCombo()
{
    m_updating = true;
    const QSignalBlocker b(m_paletteCombo);
    m_paletteCombo->clear();

    KisImageSP img = image();
    const QVector<KisLinkedPalette> pals = KisLinkedPaletteManager::instance()->palettes(img);
    int selIdx = -1;
    for (int i = 0; i < pals.size(); ++i) {
        m_paletteCombo->addItem(pals[i].name, pals[i].id);
        if (pals[i].id == m_currentPaletteId) selIdx = i;
    }
    if (selIdx < 0 && !pals.isEmpty()) {
        selIdx = 0;
        m_currentPaletteId = pals[0].id;
    }
    if (selIdx >= 0) m_paletteCombo->setCurrentIndex(selIdx);
    m_updating = false;
}

void OtPaletteDock::refreshVariantCombo()
{
    m_updating = true;
    const QSignalBlocker b(m_variantCombo);
    m_variantCombo->clear();
    m_variantCombo->addItem(i18n("Base"), QString());

    bool ok = false;
    const KisLinkedPalette pal = currentPalette(&ok);
    int selIdx = 0;
    if (ok) {
        for (auto it = pal.variants.constBegin(); it != pal.variants.constEnd(); ++it) {
            m_variantCombo->addItem(it.key(), it.key());
            if (it.key() == pal.activeVariant) selIdx = m_variantCombo->count() - 1;
        }
    }
    m_variantCombo->setCurrentIndex(selIdx);
    m_updating = false;
}

void OtPaletteDock::refreshSwatches()
{
    const QSignalBlocker b(m_swatchList);
    m_swatchList->clear();

    bool ok = false;
    const KisLinkedPalette pal = currentPalette(&ok);
    if (!ok) return;

    auto *mgr = KisLinkedPaletteManager::instance();
    const int activeSid = (mgr->activePaletteId() == pal.id) ? mgr->activeStyleId() : 0;

    for (const KisLinkedStyle &s : pal.styles) {
        const QColor c = pal.effectiveColor(s.id);
        const bool isActive = (s.id == activeSid);
        auto *it = new QListWidgetItem(makeSwatchIcon(c, s.id, isActive), s.name, m_swatchList);
        it->setData(ROLE_STYLE_ID, s.id);
        it->setToolTip(i18n("#%1 %2 (%3)\nClick: paint with Style ID · Double-click: live-recolor all frames",
                            s.id, s.name, c.name()));
        if (isActive) m_swatchList->setCurrentItem(it);
    }
}

void OtPaletteDock::onNewPalette()
{
    KisImageSP img = image();
    if (!img) return;
    KisNodeSP target = activeTargetLevel();
    bool ok = false;
    const QString defName = target ? i18n("%1 Palette", target->name()) : i18n("Character Palette");
    const QString name = QInputDialog::getText(this, i18n("New Linked Palette"), i18n("Palette name:"),
                                               QLineEdit::Normal, defName, &ok);
    if (!ok || name.trimmed().isEmpty()) return;

    KisLinkedPalette pal = KisLinkedPaletteManager::instance()->createDefaultPalette(img, name.trimmed());
    m_currentPaletteId = pal.id;
    if (target) {
        KisLinkedPaletteManager::instance()->bindPaletteToLevel(img, target->uuid().toString(), pal.id);
    }
    if (!pal.styles.isEmpty()) {
        KisLinkedPaletteManager::instance()->setActiveSwatch(pal.id, pal.styles.first().id);
    }
    syncPaletteForActiveNode();
}

void OtPaletteDock::onRenamePalette()
{
    KisImageSP img = image();
    bool ok = false;
    KisLinkedPalette pal = currentPalette(&ok);
    if (!img || !ok) return;

    bool nameOk = false;
    const QString next = QInputDialog::getText(this, i18n("Rename Palette"), i18n("Palette name:"),
                                               QLineEdit::Normal, pal.name, &nameOk);
    if (!nameOk || next.trimmed().isEmpty() || next.trimmed() == pal.name) return;

    pal.name = next.trimmed();
    KisLinkedPaletteManager::instance()->savePalette(img, pal);
    refreshAll();
}

void OtPaletteDock::onBindPalette()
{
    KisImageSP img = image();
    KisNodeSP target = activeTargetLevel();
    if (!img || !target) {
        if (viewManager()) {
            viewManager()->showFloatingMessage(i18n("Select a layer, Level, or Sub-Xsheet first"), QIcon());
        }
        return;
    }

    // If no palette exists yet in this document, create one and bind it right away!
    if (m_currentPaletteId.isEmpty()) {
        onNewPalette();
        return;
    }

    auto *mgr = KisLinkedPaletteManager::instance();
    const QString targetUuid = target->uuid().toString();
    const QString existingDirect = mgr->boundPaletteId(img, targetUuid);

    if (existingDirect == m_currentPaletteId) {
        // Toggle off: unbind
        mgr->bindPaletteToLevel(img, targetUuid, QString());
        syncPaletteForActiveNode();
        if (viewManager()) {
            viewManager()->showFloatingMessage(i18n("Unbound palette from '%1'", target->name()), QIcon());
        }
        return;
    }

    mgr->bindPaletteToLevel(img, targetUuid, m_currentPaletteId);
    bool palOk = false;
    const KisLinkedPalette pal = currentPalette(&palOk);
    if (palOk && !pal.styles.isEmpty() && mgr->activePaletteId() != pal.id) {
        mgr->setActiveSwatch(pal.id, pal.styles.first().id);
    }
    syncPaletteForActiveNode();
    if (viewManager()) {
        viewManager()->showFloatingMessage(
            i18n("Bound palette '%1' to '%2'", palOk ? pal.name : m_currentPaletteId, target->name()),
            QIcon());
    }
}

void OtPaletteDock::onStudioMenu()
{
    KisImageSP img = image();
    if (!img) return;
    QMenu menu(this);
    bool hasPal = false;
    const KisLinkedPalette cur = currentPalette(&hasPal);
    if (hasPal) {
        menu.addAction(i18n("Rename '%1'...", cur.name), this, &OtPaletteDock::onRenamePalette);
        menu.addAction(i18n("Save '%1' to Studio Palettes", cur.name), [cur]() {
            KisLinkedPaletteManager::saveStudioPalette(cur);
        });
        menu.addSeparator();
    }
    const QVector<KisLinkedPalette> studio = KisLinkedPaletteManager::loadStudioPalettes();
    if (studio.isEmpty()) {
        QAction *none = menu.addAction(i18n("(No Studio Palettes saved yet)"));
        none->setEnabled(false);
    } else {
        for (const KisLinkedPalette &sp : studio) {
            menu.addAction(i18n("Import '%1'", sp.name), [this, img, sp]() {
                KisLinkedPaletteManager::instance()->savePalette(img, sp);
                m_currentPaletteId = sp.id;
                if (KisNodeSP target = activeTargetLevel()) {
                    KisLinkedPaletteManager::instance()->bindPaletteToLevel(img, target->uuid().toString(), sp.id);
                }
                syncPaletteForActiveNode();
            });
        }
    }
    menu.exec(m_studioBtn->mapToGlobal(QPoint(0, m_studioBtn->height())));
}

void OtPaletteDock::onPaletteComboChanged(int idx)
{
    if (m_updating || idx < 0) return;
    m_currentPaletteId = m_paletteCombo->itemData(idx).toString();
    refreshVariantCombo();
    refreshSwatches();
    updateTargetStatus();
}

void OtPaletteDock::onVariantComboChanged(int idx)
{
    if (m_updating || idx < 0) return;
    KisImageSP img = image();
    bool ok = false;
    KisLinkedPalette pal = currentPalette(&ok);
    if (!img || !ok) return;

    const QString nextVar = m_variantCombo->itemData(idx).toString();
    if (pal.activeVariant == nextVar) return;
    pal.activeVariant = nextVar;
    KisLinkedPaletteManager::instance()->savePalette(img, pal);

    KUndo2Command *cmd = new KisCommandUtils::LambdaCommand(
        kundo2_i18n("Switch Palette Variant"),
        [img, pal]() -> KUndo2Command * {
            KUndo2Command *parent = new KUndo2Command();
            KisLinkedPaletteManager::instance()->applyPaletteRecolor(img, pal, -1, KisNodeSP(), parent);
            return parent;
        });
    KisProcessingApplicator::runSingleCommandStroke(img, cmd,
                                                    KisStrokeJobData::BARRIER,
                                                    KisStrokeJobData::EXCLUSIVE);
    refreshSwatches();
}

void OtPaletteDock::onNewVariant()
{
    KisImageSP img = image();
    bool ok = false;
    KisLinkedPalette pal = currentPalette(&ok);
    if (!img || !ok) return;

    bool nameOk = false;
    const QString vName = QInputDialog::getText(this, i18n("New Palette Variant"),
                                                i18n("Variant name (e.g. Night, Sunset, Rim):"),
                                                QLineEdit::Normal, i18n("Night"), &nameOk);
    if (!nameOk || vName.trimmed().isEmpty()) return;

    QMap<int, QColor> overrides;
    for (const KisLinkedStyle &s : pal.styles) {
        overrides.insert(s.id, pal.effectiveColor(s.id));
    }
    pal.variants.insert(vName.trimmed(), overrides);
    pal.activeVariant = vName.trimmed();
    KisLinkedPaletteManager::instance()->savePalette(img, pal);
    refreshVariantCombo();
    refreshSwatches();
}

void OtPaletteDock::onSwatchClicked(QListWidgetItem *item)
{
    if (!item) return;
    KisImageSP img = image();
    bool ok = false;
    const KisLinkedPalette pal = currentPalette(&ok);
    if (!img || !ok) return;

    const int sid = item->data(ROLE_STYLE_ID).toInt();
    KisLinkedPaletteManager::instance()->setActiveSwatch(pal.id, sid);

    // Sync Krita's foreground color to this swatch!
    const QColor c = pal.effectiveColor(sid);
    if (c.isValid() && viewManager() && viewManager()->canvasResourceProvider()) {
        viewManager()->canvasResourceProvider()->setFGColor(KoColor(c, img->colorSpace()));
    }
    // Update icons in-place (DO NOT call refreshSwatches() here — clearing the QListWidget
    // destroys the clicked item before Qt's second click arrives, breaking itemDoubleClicked!)
    for (int i = 0; i < m_swatchList->count(); ++i) {
        if (QListWidgetItem *it = m_swatchList->item(i)) {
            const int id = it->data(ROLE_STYLE_ID).toInt();
            it->setIcon(makeSwatchIcon(pal.effectiveColor(id), id, id == sid));
        }
    }
}

void OtPaletteDock::onSwatchDoubleClicked(QListWidgetItem *item)
{
    if (!item) return;
    editStyleColorLive(item->data(ROLE_STYLE_ID).toInt());
}

void OtPaletteDock::editStyleColorLive(int styleId)
{
    KisImageSP img = image();
    bool ok = false;
    KisLinkedPalette origPal = currentPalette(&ok);
    if (!img || !ok || styleId <= 0) return;

    const QColor origColor = origPal.effectiveColor(styleId);
    if (!origColor.isValid()) return;

    // Prefer OkColorPickerPopup (same OkHSL/OkLCH wheel as Q, Q) if loaded!
    if (KisLinkedPaletteManager::instance()->requestEditStyle(img, origPal.id, styleId)) {
        return;
    }

    // Fallback: Krita's built-in Popup Palette color wheel/triangle
    QDialog dlg(this, Qt::Tool | Qt::FramelessWindowHint);
    dlg.setWindowTitle(i18n("Live Edit Style #%1", styleId));
    dlg.setStyleSheet(QStringLiteral(
        "QDialog { background: #262930; border: 1px solid #4e5666; border-radius: 8px; }"));

    QVBoxLayout *vlay = new QVBoxLayout(&dlg);
    vlay->setContentsMargins(10, 8, 10, 8);
    vlay->setSpacing(6);

    const int sIdx = origPal.indexOfStyle(styleId);
    const QString styleName = (sIdx >= 0) ? origPal.styles[sIdx].name : QString::number(styleId);
    QLabel *hdr = new QLabel(i18n("#%1 %2", styleId, styleName), &dlg);
    hdr->setStyleSheet(QStringLiteral("color: #e6eaf2; font-weight: bold; font-size: 12px;"));
    vlay->addWidget(hdr);

    const KoColorDisplayRendererInterface *dispRenderer =
        (m_canvas && m_canvas->displayColorConverter())
            ? m_canvas->displayColorConverter()->displayRendererInterface()
            : KoDumbColorDisplayRenderer::instance();

    KConfigGroup cfg(KSharedConfig::openConfig(), QStringLiteral("advancedColorSelector"));
    const bool useVisual = cfg.readEntry<bool>("popuppalette/usevisualcolorselector", false);
    KisColorSelectorInterface *selector = nullptr;
    if (useVisual) {
        auto *vis = new KisVisualColorSelector(&dlg);
        vis->setAcceptTabletEvents(true);
        selector = vis;
    } else {
        selector = new KoTriangleColorSelector(dispRenderer, &dlg);
    }
    selector->setDisplayRenderer(dispRenderer);
    selector->setConfig(true, false);
    selector->slotSetColorSpace(img->colorSpace());
    selector->slotSetColor(KoColor(origColor, img->colorSpace()));
    selector->setFixedSize(220, 220);
    vlay->addWidget(selector, 0, Qt::AlignCenter);

    // Before / After swatch strip
    QHBoxLayout *cmpRow = new QHBoxLayout();
    cmpRow->setSpacing(4);
    QLabel *beforeBox = new QLabel(&dlg);
    beforeBox->setFixedHeight(20);
    beforeBox->setStyleSheet(QStringLiteral("background: %1; border: 1px solid #181a20; border-radius: 3px;")
                                 .arg(origColor.name()));
    QLabel *afterBox = new QLabel(&dlg);
    afterBox->setFixedHeight(20);
    afterBox->setStyleSheet(QStringLiteral("background: %1; border: 1px solid #181a20; border-radius: 3px;")
                                .arg(origColor.name()));
    QLabel *hexLbl = new QLabel(origColor.name(), &dlg);
    hexLbl->setStyleSheet(QStringLiteral("color: #b4bccb; font-family: monospace; font-size: 11px;"));
    cmpRow->addWidget(beforeBox, 1);
    cmpRow->addWidget(afterBox, 1);
    cmpRow->addWidget(hexLbl);
    vlay->addLayout(cmpRow);

    QDialogButtonBox *bb = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    connect(bb, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(bb, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    vlay->addWidget(bb);

    // Position right beside the cursor / swatch
    dlg.adjustSize();
    QPoint pos = QCursor::pos() - QPoint(dlg.width() + 14, dlg.height() / 2);
    if (pos.x() < 10) pos.setX(QCursor::pos().x() + 14);
    if (pos.y() < 10) pos.setY(10);
    dlg.move(pos);

    KisLinkedPalette livePal = origPal;
    QTimer debounce;
    debounce.setSingleShot(true);
    debounce.setInterval(35);
    QColor pendingColor = origColor;

    connect(&debounce, &QTimer::timeout, &dlg, [&]() {
        livePal.setEffectiveColor(styleId, pendingColor);
        KisLinkedPaletteManager::instance()->applyPaletteRecolor(img, livePal, styleId, KisNodeSP(), nullptr, true);
    });
    connect(selector, &KisColorSelectorInterface::sigNewColor, &dlg, [&](const KoColor &kc) {
        const QColor c = kc.toQColor();
        if (!c.isValid()) return;
        pendingColor = c;
        afterBox->setStyleSheet(QStringLiteral("background: %1; border: 1px solid #181a20; border-radius: 3px;")
                                    .arg(c.name()));
        hexLbl->setText(c.name());
        if (!debounce.isActive()) debounce.start();
    });

    if (dlg.exec() == QDialog::Accepted) {
        debounce.stop();
        const QColor finalColor = pendingColor.isValid() ? pendingColor : origColor;
        // Restore original pixels briefly so the undo command captures clean before -> after!
        KisLinkedPaletteManager::instance()->applyPaletteRecolor(img, origPal, styleId);
        livePal.setEffectiveColor(styleId, finalColor);
        KisLinkedPaletteManager::instance()->savePalette(img, livePal);
        KUndo2Command *cmd = new KisCommandUtils::LambdaCommand(
            kundo2_i18n("Edit Linked Palette Style #%1", styleId),
            [img, livePal, styleId]() -> KUndo2Command * {
                KUndo2Command *parent = new KUndo2Command();
                KisLinkedPaletteManager::instance()->applyPaletteRecolor(img, livePal, styleId, KisNodeSP(), parent);
                return parent;
            });
        KisProcessingApplicator::runSingleCommandStroke(img, cmd,
                                                        KisStrokeJobData::BARRIER,
                                                        KisStrokeJobData::EXCLUSIVE);
        if (viewManager() && viewManager()->canvasResourceProvider()) {
            viewManager()->canvasResourceProvider()->setFGColor(KoColor(finalColor, img->colorSpace()));
        }
        refreshSwatches();
    } else {
        debounce.stop();
        // Revert live preview back to original palette color
        KisLinkedPaletteManager::instance()->applyPaletteRecolor(img, origPal, styleId);
    }
}

void OtPaletteDock::onAddStyle()
{
    KisImageSP img = image();
    bool ok = false;
    KisLinkedPalette pal = currentPalette(&ok);
    if (!img) return;
    if (!ok) {
        onNewPalette();
        return;
    }

    QColor fg = Qt::black;
    if (viewManager() && viewManager()->canvasResourceProvider()) {
        fg = viewManager()->canvasResourceProvider()->fgColor().toQColor();
    }
    const int sid = pal.nextStyleId();
    bool nameOk = false;
    const QString name = QInputDialog::getText(this, i18n("Add Style"), i18n("Style name:"),
                                               QLineEdit::Normal, i18n("Color %1", sid), &nameOk);
    if (!nameOk || name.trimmed().isEmpty()) return;

    pal.styles.append({sid, name.trimmed(), fg});
    KisLinkedPaletteManager::instance()->savePalette(img, pal);
    KisLinkedPaletteManager::instance()->setActiveSwatch(pal.id, sid);
    refreshSwatches();
}

void OtPaletteDock::onEditSelectedStyleColor()
{
    const int sid = selectedStyleId();
    if (sid > 0) editStyleColorLive(sid);
}

void OtPaletteDock::onDeleteSelectedStyle()
{
    KisImageSP img = image();
    bool ok = false;
    KisLinkedPalette pal = currentPalette(&ok);
    if (!img || !ok) return;

    QSet<int> toDelete;
    int firstRow = -1;
    const QList<QListWidgetItem *> sel = m_swatchList->selectedItems();
    for (QListWidgetItem *it : sel) {
        if (!it) continue;
        const int r = m_swatchList->row(it);
        if (firstRow < 0 || r < firstRow) firstRow = r;
        const int sid = it->data(ROLE_STYLE_ID).toInt();
        if (sid > 0) toDelete.insert(sid);
    }
    if (toDelete.isEmpty()) {
        const int sid = selectedStyleId();
        if (sid > 0) {
            toDelete.insert(sid);
            firstRow = m_swatchList->currentRow();
        }
    }
    if (toDelete.isEmpty()) {
        if (viewManager()) {
            viewManager()->showFloatingMessage(i18n("Click a swatch first to delete it"), QIcon());
        }
        return;
    }

    for (int i = pal.styles.size() - 1; i >= 0; --i) {
        if (toDelete.contains(pal.styles[i].id)) {
            pal.styles.removeAt(i);
        }
    }
    for (auto vit = pal.variants.begin(); vit != pal.variants.end(); ++vit) {
        for (int sid : toDelete) vit.value().remove(sid);
    }

    auto *mgr = KisLinkedPaletteManager::instance();
    if (mgr->activePaletteId() == pal.id && toDelete.contains(mgr->activeStyleId())) {
        const int nextRow = qBound(0, firstRow, pal.styles.size() - 1);
        const int nextSid = pal.styles.isEmpty() ? 0 : pal.styles[nextRow].id;
        mgr->setActiveSwatch(pal.id, nextSid);
    }
    mgr->savePalette(img, pal);
    refreshSwatches();
    if (m_swatchList->count() > 0 && firstRow >= 0) {
        const int nextRow = qBound(0, firstRow, m_swatchList->count() - 1);
        m_swatchList->setCurrentRow(nextRow);
    }
}

void OtPaletteDock::onIndexExistingArt()
{
    KisImageSP img = image();
    KisNodeSP target = activeTargetLevel();
    if (!img || !target) {
        if (viewManager()) {
            viewManager()->showFloatingMessage(i18n("Select a layer, Level, or Sub-Xsheet first"), QIcon());
        }
        return;
    }

    auto *mgr = KisLinkedPaletteManager::instance();
    const QString boundId = mgr->boundPaletteId(img, target->uuid().toString());
    bool ok = false;
    KisLinkedPalette pal;
    if (!boundId.isEmpty()) {
        pal = mgr->paletteById(img, boundId, &ok);
    }
    if (!ok) {
        // Never silently hijack an unrelated Sub-Xsheet's palette when indexing an unbound target!
        pal = KisLinkedPalette();
        pal.id = QUuid::createUuid().toString();
        pal.name = i18n("%1 Palette", target->name());
        mgr->savePalette(img, pal);
        m_currentPaletteId = pal.id;
    } else {
        m_currentPaletteId = pal.id;
    }

    mgr->bindPaletteToLevel(img, target->uuid().toString(), pal.id);
    int addedStyles = 0;
    const int count = mgr->indexExistingLevelFromPalette(img, target, pal, 64, true, &addedStyles);
    syncPaletteForActiveNode();
    if (viewManager()) {
        if (count > 0) {
            viewManager()->showFloatingMessage(
                addedStyles > 0
                    ? i18n("Indexed %1 frame(s) of '%2' (+%3 extracted color(s)) — double-click a swatch to live-recolor",
                           count, target->name(), addedStyles)
                    : i18n("Indexed %1 frame(s) of '%2' to '%3' — double-click a swatch to live-recolor",
                           count, target->name(), pal.name),
                QIcon());
        } else {
            viewManager()->showFloatingMessage(
                i18n("No painted pixels found in '%1' to index", target->name()),
                QIcon());
        }
    }
}

void OtPaletteDock::onSwatchContextMenu(const QPoint &pos)
{
    QListWidgetItem *it = m_swatchList->itemAt(pos);
    if (!it) return;
    const int sid = it->data(ROLE_STYLE_ID).toInt();
    KisImageSP img = image();
    bool ok = false;
    KisLinkedPalette pal = currentPalette(&ok);
    if (!img || !ok || sid <= 0) return;

    QMenu menu(this);
    menu.addAction(i18n("Live Edit Color..."), [this, sid]() { editStyleColorLive(sid); });
    menu.addAction(i18n("Rename Style..."), [this, img, pal, sid]() mutable {
        const int idx = pal.indexOfStyle(sid);
        if (idx < 0) return;
        bool nameOk = false;
        const QString next = QInputDialog::getText(this, i18n("Rename Style"), i18n("Style name:"),
                                                   QLineEdit::Normal, pal.styles[idx].name, &nameOk);
        if (nameOk && !next.trimmed().isEmpty()) {
            pal.styles[idx].name = next.trimmed();
            KisLinkedPaletteManager::instance()->savePalette(img, pal);
            refreshSwatches();
        }
    });
    menu.addAction(i18n("Set Color from Foreground"), [this, img, pal, sid]() mutable {
        if (!viewManager() || !viewManager()->canvasResourceProvider()) return;
        const QColor fg = viewManager()->canvasResourceProvider()->fgColor().toQColor();
        pal.setEffectiveColor(sid, fg);
        KisLinkedPaletteManager::instance()->savePalette(img, pal);
        KUndo2Command *cmd = new KisCommandUtils::LambdaCommand(
            kundo2_i18n("Recolor Style #%1", sid),
            [img, pal, sid]() -> KUndo2Command * {
                KUndo2Command *parent = new KUndo2Command();
                KisLinkedPaletteManager::instance()->applyPaletteRecolor(img, pal, sid, KisNodeSP(), parent);
                return parent;
            });
        KisProcessingApplicator::runSingleCommandStroke(img, cmd,
                                                        KisStrokeJobData::BARRIER,
                                                        KisStrokeJobData::EXCLUSIVE);
        refreshSwatches();
    });
    menu.addSeparator();
    menu.addAction(i18n("Delete Style"), this, &OtPaletteDock::onDeleteSelectedStyle);
    menu.exec(m_swatchList->mapToGlobal(pos));
}

// =========================================================================
// Plugin & Factory Registration
// =========================================================================

class OtPaletteDockFactory : public KoDockFactoryBase
{
public:
    QString id() const override { return QStringLiteral("OtPaletteDocker"); }
    DockPosition defaultDockPosition() const override { return DockRight; }
    QDockWidget *createDockWidget() override
    {
        auto *dock = new OtPaletteDock();
        dock->setObjectName(id());
        return dock;
    }
};

class OtPaletteDockerPlugin : public QObject
{
    Q_OBJECT
public:
    OtPaletteDockerPlugin(QObject *parent, const QVariantList &)
        : QObject(parent)
    {
        KoDockRegistry::instance()->add(new OtPaletteDockFactory());
    }
};

K_PLUGIN_FACTORY_WITH_JSON(OtPaletteDockerPluginFactory, "krita_otpalettedocker.json",
                           registerPlugin<OtPaletteDockerPlugin>();)

#include "OtPaletteDocker.moc"
