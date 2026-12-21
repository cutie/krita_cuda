/*
 *  SPDX-FileCopyrightText: 2026
 *  SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "HotkeyGridWidget.h"

#include "BrushBrowserController.h"
#include "BrushEmblems.h"

#include <QApplication>
#include <QContextMenuEvent>
#include <QDrag>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFont>
#include <QFontMetrics>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QKeyEvent>
#include <QLabel>
#include <QMenu>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QPixmap>
#include <QPushButton>
#include <QSizePolicy>
#include <QSlider>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWidgetAction>
#include <cmath>

// ------------------------------------------------------------------
// HotkeySlotButton
// ------------------------------------------------------------------

HotkeySlotButton::HotkeySlotButton(int slot, BrushBrowserController *controller, QWidget *parent)
    : QWidget(parent)
    , m_slot(slot)
    , m_controller(controller)
{
    setAcceptDrops(true);
    setFocusPolicy(Qt::ClickFocus);
    setCursor(Qt::PointingHandCursor);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    setMinimumSize(40, 48);
    refreshVisuals();
}

QSize HotkeySlotButton::sizeHint() const
{
    return QSize(56, 66);
}

QSize HotkeySlotButton::minimumSizeHint() const
{
    return QSize(38, 46);
}

void HotkeySlotButton::setActiveBrush(bool active)
{
    if (m_isActiveBrush != active) {
        m_isActiveBrush = active;
        update();
    }
}

void HotkeySlotButton::setArmed(bool armed)
{
    if (m_isArmed != armed) {
        m_isArmed = armed;
        update();
    }
}

void HotkeySlotButton::setDropHover(bool hover)
{
    if (m_isDropHover != hover) {
        m_isDropHover = hover;
        update();
    }
}

void HotkeySlotButton::refreshVisuals()
{
    const QString preset = m_controller->store()->hotkeySlot(m_slot);
    const QString nid = m_controller->store()->hotkeySlotNodeId(m_slot);
    const QString code = BrushBrowserStore::slotCode(m_slot);
    const QString trigger = BrushBrowserStore::slotHumanTrigger(m_slot);

    QString tip;
    if (preset.isEmpty()) {
        tip = QStringLiteral("#%1 · %2 (%3)\nEmpty — click to arm, or drag a brush here")
                  .arg(m_slot + 1)
                  .arg(code, trigger);
    } else {
        const QString disp = m_controller->store()->presetDisplayLabel(preset, nid);
        tip = QStringLiteral("#%1 · %2 (%3)\n%4")
                  .arg(m_slot + 1)
                  .arg(code, trigger, disp);
        if (disp != preset) {
            tip += QStringLiteral("\nKrita preset: %1").arg(preset);
        }
        if (!m_controller->registry()->presetExists(preset)) {
            tip += QStringLiteral("\n(Preset not currently loaded in Krita)");
        }
    }
    setToolTip(tip);
    update();
}

void HotkeySlotButton::paintEvent(QPaintEvent * /*event*/)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const QRect r = rect().adjusted(1, 1, -1, -1);
    const int labelH = 14;
    const QRect thumbOuter(r.left() + 2, r.top() + 2, r.width() - 4, qMax(16, r.height() - labelH - 3));
    const int sq = qMin(thumbOuter.width(), thumbOuter.height());
    const QRect thumbRect(thumbOuter.x() + (thumbOuter.width() - sq) / 2,
                          thumbOuter.y() + (thumbOuter.height() - sq) / 2,
                          sq,
                          sq);
    const QRect labelRect(r.left() + 1, r.bottom() - labelH, r.width() - 2, labelH);

    const QString preset = m_controller->store()->hotkeySlot(m_slot);
    const bool hasPreset = !preset.isEmpty();
    const bool missing = hasPreset && !m_controller->registry()->presetExists(preset);

    // Card background
    QColor bg(34, 36, 42);
    QColor border(255, 255, 255, 26);
    qreal penW = 1.0;

    if (m_isActiveBrush) {
        bg = QColor(42, 92, 48, 170);
        border = QColor("#4caf50");
        penW = 2.0;
    }
    if (m_isDropHover) {
        bg = QColor(56, 148, 232, 110);
        border = QColor("#60a5fa");
        penW = 2.2;
    } else if (m_isArmed) {
        bg = m_isActiveBrush ? QColor(42, 96, 72, 185) : QColor(36, 86, 138, 155);
        border = QColor("#38bdf8");
        penW = 2.2;
    } else if (m_isHovered) {
        bg = m_isActiveBrush ? QColor(52, 108, 58, 190) : QColor(48, 52, 62);
        border = m_isActiveBrush ? QColor("#66bb6a") : QColor(255, 255, 255, 65);
    }

    p.setBrush(bg);
    p.setPen(QPen(border, penW));
    p.drawRoundedRect(r, 5, 5);

    // Thumbnail area
    if (hasPreset) {
        QPainterPath clip;
        clip.addRoundedRect(thumbRect, 3.5, 3.5);
        p.save();
        p.setClipPath(clip);
        p.fillRect(thumbRect, QColor(44, 44, 48));
        const QPixmap pm = m_controller->registry()->thumbnailPixmap(preset, sq);
        if (!pm.isNull()) {
            p.drawPixmap(thumbRect.x() + (sq - pm.width()) / 2,
                         thumbRect.y() + (sq - pm.height()) / 2,
                         pm);
        }
        p.restore();

        if (missing) {
            p.setPen(QPen(QColor("#d97706"), 1.2));
            p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(thumbRect, 3.5, 3.5);
        }

        // Pin emblem overlay if preset/copy has one
        const QString nid = m_controller->store()->hotkeySlotNodeId(m_slot);
        const QString emblemId = m_controller->store()->presetIcon(preset, nid);
        if (!emblemId.isEmpty() && sq >= 22) {
            const int esz = qBound(12, int(std::lround(sq * 0.42)), 24);
            const QRect eRect(thumbRect.right() - esz + 1, thumbRect.bottom() - esz + 1, esz, esz);
            BrushEmblems::drawPresetEmblem(&p, eRect, emblemId);
        }
    } else {
        // Subtle empty slot dashed placeholder
        p.setPen(QPen(QColor(255, 255, 255, 22), 1.0, Qt::DashLine));
        p.setBrush(QColor(255, 255, 255, 6));
        p.drawRoundedRect(thumbRect.adjusted(2, 2, -2, -2), 3, 3);
    }

    // Bottom code label (e.g. "0N1")
    QFont f = font();
    f.setPixelSize(10);
    f.setBold(m_isArmed || m_isActiveBrush);
    p.setFont(f);
    QColor labelColor = hasPreset ? QColor(220, 226, 236) : QColor(125, 132, 146);
    if (missing) {
        labelColor = QColor("#f59e0b");
    } else if (m_isArmed) {
        labelColor = QColor("#7dd3fc");
    } else if (m_isActiveBrush) {
        labelColor = QColor("#86efac");
    }
    p.setPen(labelColor);
    p.drawText(labelRect, Qt::AlignCenter, BrushBrowserStore::slotCode(m_slot));
}

void HotkeySlotButton::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton) {
        m_pressPos = event->position().toPoint();
        m_pressed = true;
        m_dragStarted = false;
        setFocus(Qt::MouseFocusReason);
    }
    QWidget::mousePressEvent(event);
}

void HotkeySlotButton::mouseMoveEvent(QMouseEvent *event)
{
    if (m_pressed && !m_dragStarted
        && (event->position().toPoint() - m_pressPos).manhattanLength() >= QApplication::startDragDistance()) {
        const QString preset = m_controller->store()->hotkeySlot(m_slot);
        if (!preset.isEmpty()) {
            m_dragStarted = true;
            m_pressed = false;
            BrushDragPayload payload;
            payload.sourceSlot = m_slot;
            payload.virtualPresetNames = {preset};
            payload.allPresetNames = {preset};

            auto *mime = new QMimeData();
            mime->setData(QString::fromLatin1(BrushDragMime::kMimeType), BrushDragMime::encode(payload));

            auto *drag = new QDrag(this);
            drag->setMimeData(mime);
            const QPixmap pm = m_controller->registry()->thumbnailPixmap(preset, 44);
            if (!pm.isNull()) {
                drag->setPixmap(pm);
                drag->setHotSpot(QPoint(pm.width() / 2, pm.height() / 2));
            }
            drag->exec(Qt::MoveAction | Qt::CopyAction, Qt::MoveAction);
            return;
        }
    }
    QWidget::mouseMoveEvent(event);
}

void HotkeySlotButton::mouseReleaseEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton && m_pressed && !m_dragStarted) {
        m_pressed = false;
        if (rect().contains(event->position().toPoint())) {
            Q_EMIT slotClicked(m_slot);
        }
    } else {
        m_pressed = false;
    }
    QWidget::mouseReleaseEvent(event);
}

void HotkeySlotButton::mouseDoubleClickEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton) {
        m_pressed = false;
        Q_EMIT slotDoubleClicked(m_slot);
        event->accept();
        return;
    }
    QWidget::mouseDoubleClickEvent(event);
}

void HotkeySlotButton::keyPressEvent(QKeyEvent *event)
{
    if (event->key() == Qt::Key_Delete || event->key() == Qt::Key_Backspace) {
        Q_EMIT slotClearRequested(m_slot);
        event->accept();
        return;
    }
    QWidget::keyPressEvent(event);
}

void HotkeySlotButton::enterEvent(QEnterEvent *event)
{
    m_isHovered = true;
    update();
    QWidget::enterEvent(event);
}

void HotkeySlotButton::leaveEvent(QEvent *event)
{
    m_isHovered = false;
    update();
    QWidget::leaveEvent(event);
}

void HotkeySlotButton::dragEnterEvent(QDragEnterEvent *event)
{
    BrushDragPayload payload;
    if (BrushDragMime::decode(event->mimeData(), &payload)) {
        if (payload.sourceSlot >= 0 || !payload.allPresetNames.isEmpty()) {
            setDropHover(true);
            event->acceptProposedAction();
            return;
        }
    }
    event->ignore();
}

void HotkeySlotButton::dragLeaveEvent(QDragLeaveEvent * /*event*/)
{
    setDropHover(false);
}

void HotkeySlotButton::dropEvent(QDropEvent *event)
{
    setDropHover(false);
    BrushDragPayload payload;
    if (!BrushDragMime::decode(event->mimeData(), &payload)) {
        event->ignore();
        return;
    }
    if (payload.sourceSlot >= 0) {
        if (payload.sourceSlot != m_slot) {
            Q_EMIT slotSwapRequested(payload.sourceSlot, m_slot);
        }
        event->acceptProposedAction();
        return;
    }
    if (!payload.allPresetNames.isEmpty()) {
        Q_EMIT presetsDroppedOnSlot(m_slot, payload.allPresetNames, payload.allPresetNodeIds);
        event->acceptProposedAction();
        return;
    }
    event->ignore();
}

void HotkeySlotButton::contextMenuEvent(QContextMenuEvent *event)
{
    Q_EMIT slotContextMenuRequested(m_slot, event->globalPos());
    event->accept();
}

// ------------------------------------------------------------------
// HotkeyGridWidget
// ------------------------------------------------------------------

HotkeyGridWidget::HotkeyGridWidget(BrushBrowserController *controller, bool showPopoutButton, QWidget *parent)
    : QWidget(parent)
    , m_controller(controller)
{
    buildUi(showPopoutButton);
    connect(m_controller->store(), &BrushBrowserStore::hotkeysChanged, this, &HotkeyGridWidget::refreshAll);
    connect(m_controller->store(), &BrushBrowserStore::storeChanged, this, &HotkeyGridWidget::refreshAll);
    connect(m_controller->registry(), &BrushPresetRegistry::presetsChanged, this, &HotkeyGridWidget::refreshAll);
    refreshAll();
}

void HotkeyGridWidget::buildUi(bool showPopoutButton)
{
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(2, 2, 2, 4);
    root->setSpacing(4);

    // --- Top bar: status banner + slot actions + settings + popout ---
    auto *topBar = new QHBoxLayout();
    topBar->setContentsMargins(0, 0, 0, 0);
    topBar->setSpacing(3);

    m_statusBanner = new QLabel(this);
    m_statusBanner->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    m_statusBanner->setMinimumWidth(60);
    topBar->addWidget(m_statusBanner, 1);

    auto makeBtn = [this](const QString &text, const QString &tip) {
        auto *b = new QToolButton(this);
        b->setText(text);
        b->setToolTip(tip);
        b->setAutoRaise(true);
        b->setFixedHeight(22);
        return b;
    };

    m_btnAssignCurrent = makeBtn(QStringLiteral("+Current"), QStringLiteral("Put the active canvas brush into the armed slot"));
    m_btnClear = makeBtn(QStringLiteral("Clear"), QStringLiteral("Clear the armed slot (Del)"));
    m_btnUndo = makeBtn(QStringLiteral("↶"), QStringLiteral("Undo (Ctrl+Z)"));
    m_btnRedo = makeBtn(QStringLiteral("↷"), QStringLiteral("Redo (Ctrl+Shift+Z)"));
    m_btnSettings = makeBtn(QStringLiteral("⚙"), QStringLiteral("Hotkey & multi-tap settings"));

    connect(m_btnAssignCurrent, &QToolButton::clicked, this, [this]() {
        if (m_armedSlot >= 0) {
            Q_EMIT assignCurrentBrushRequested(m_armedSlot);
        }
    });
    connect(m_btnClear, &QToolButton::clicked, this, [this]() {
        if (m_armedSlot >= 0) {
            onSlotClear(m_armedSlot);
        }
    });
    connect(m_btnUndo, &QToolButton::clicked, this, [this]() {
        if (m_controller->store()->undo()) {
            m_controller->saveStore();
        }
    });
    connect(m_btnRedo, &QToolButton::clicked, this, [this]() {
        if (m_controller->store()->redo()) {
            m_controller->saveStore();
        }
    });
    connect(m_btnSettings, &QToolButton::clicked, this, &HotkeyGridWidget::showSettingsMenu);

    topBar->addWidget(m_btnAssignCurrent);
    topBar->addWidget(m_btnClear);
    topBar->addWidget(m_btnUndo);
    topBar->addWidget(m_btnRedo);
    topBar->addWidget(m_btnSettings);

    if (showPopoutButton) {
        m_btnPopout = makeBtn(QStringLiteral("↗"), QStringLiteral("Open wide floating Brush Browser & Hotkeys window"));
        connect(m_btnPopout, &QToolButton::clicked, this, &HotkeyGridWidget::popoutRequested);
        topBar->addWidget(m_btnPopout);
    }

    root->addLayout(topBar);

    // --- 7x9 Grid with 3 modifier triplet groups (N | C | S) ---
    // Grid columns:
    //   0: row header
    //   1..3: Normal (N1, N2, N3)
    //   4: 6px spacer
    //   5..7: Ctrl (C1, C2, C3)
    //   8: 6px spacer
    //   9..11: Shift (S1, S2, S3)
    auto *gridFrame = new QFrame(this);
    auto *grid = new QGridLayout(gridFrame);
    grid->setContentsMargins(0, 0, 0, 0);
    grid->setHorizontalSpacing(2);
    grid->setVerticalSpacing(2);

    auto gridColForSlotCol = [](int col) -> int {
        const int bank = col / 3; // 0, 1, 2
        const int tap = col % 3;  // 0, 1, 2
        return 1 + bank * 4 + tap;
    };

    // Modifier group headers
    struct BankHeader { int startCol; const char *title; const char *color; };
    static constexpr BankHeader kHeaders[3] = {
        {1, "Normal (×1 · ×2 · ×3)", "#cbd5e1"},
        {5, "Ctrl (×1 · ×2 · ×3)",   "#93c5fd"},
        {9, "Shift (×1 · ×2 · ×3)",  "#f9a8d4"},
    };
    for (const auto &bh : kHeaders) {
        auto *lbl = new QLabel(QString::fromUtf8(bh.title), gridFrame);
        lbl->setAlignment(Qt::AlignCenter);
        lbl->setStyleSheet(QStringLiteral("font-size: 10px; font-weight: 600; color: %1; padding: 1px 0;")
                               .arg(QString::fromLatin1(bh.color)));
        grid->addWidget(lbl, 0, bh.startCol, 1, 3);
    }

    grid->setColumnMinimumWidth(4, 7);
    grid->setColumnMinimumWidth(8, 7);
    grid->setColumnStretch(0, 0);
    grid->setColumnStretch(4, 0);
    grid->setColumnStretch(8, 0);
    for (int col = 0; col < BrushBrowserStore::kHotkeyCols; ++col) {
        grid->setColumnStretch(gridColForSlotCol(col), 1);
    }

    for (int row = 0; row < BrushBrowserStore::kHotkeyRows; ++row) {
        auto *rowBtn = new QPushButton(gridFrame);
        rowBtn->setFlat(true);
        rowBtn->setCursor(Qt::PointingHandCursor);
        rowBtn->setFixedWidth(40);
        rowBtn->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);
        rowBtn->setStyleSheet(QStringLiteral(
            "QPushButton { background: rgba(255,255,255,10); border: 1px solid rgba(255,255,255,22); "
            "border-radius: 4px; font-size: 10px; font-weight: 600; color: #cbd5e1; padding: 2px; }"
            "QPushButton:hover { background: rgba(255,255,255,22); }"));
        connect(rowBtn, &QPushButton::clicked, this, [this, row]() { renameRow(row); });
        m_rowHeaders[row] = rowBtn;
        grid->addWidget(rowBtn, row + 1, 0);
        grid->setRowStretch(row + 1, 1);

        for (int col = 0; col < BrushBrowserStore::kHotkeyCols; ++col) {
            const int slot = row * BrushBrowserStore::kHotkeyCols + col;
            auto *cell = new HotkeySlotButton(slot, m_controller, gridFrame);
            connect(cell, &HotkeySlotButton::slotClicked, this, &HotkeyGridWidget::onSlotClicked);
            connect(cell, &HotkeySlotButton::slotDoubleClicked, this, &HotkeyGridWidget::onSlotDoubleClicked);
            connect(cell, &HotkeySlotButton::slotClearRequested, this, &HotkeyGridWidget::onSlotClear);
            connect(cell, &HotkeySlotButton::slotSwapRequested, this, &HotkeyGridWidget::onSlotSwap);
            connect(cell, &HotkeySlotButton::presetsDroppedOnSlot, this, &HotkeyGridWidget::onPresetsDropped);
            connect(cell, &HotkeySlotButton::slotContextMenuRequested, this, &HotkeyGridWidget::onSlotContextMenu);
            m_cells[slot] = cell;
            grid->addWidget(cell, row + 1, gridColForSlotCol(col));
        }
    }

    root->addWidget(gridFrame, 1);
}

void HotkeyGridWidget::updateRowHeaders()
{
    for (int row = 0; row < BrushBrowserStore::kHotkeyRows; ++row) {
        const QString key = BrushBrowserStore::rowKeyLabel(row);
        const QString custom = m_controller->store()->rowLabel(row);
        if (custom.isEmpty()) {
            m_rowHeaders[row]->setText(key);
            m_rowHeaders[row]->setToolTip(QStringLiteral("Top-row key '%1' (click to set row label)").arg(key));
        } else {
            m_rowHeaders[row]->setText(QStringLiteral("%1\n%2").arg(key, custom.left(6)));
            m_rowHeaders[row]->setToolTip(QStringLiteral("Top-row key '%1' — %2 (click to rename)").arg(key, custom));
        }
    }
}

void HotkeyGridWidget::renameRow(int row)
{
    const QString key = BrushBrowserStore::rowKeyLabel(row);
    const QString cur = m_controller->store()->rowLabel(row);
    bool ok = false;
    const QString txt = QInputDialog::getText(
        this,
        QStringLiteral("Label Row %1").arg(key),
        QStringLiteral("Short label for key '%1' row (leave blank to clear):").arg(key),
        QLineEdit::Normal,
        cur,
        &ok);
    if (ok && m_controller->store()->setRowLabel(row, txt)) {
        m_controller->saveStore();
    }
}

void HotkeyGridWidget::armSlot(int slot)
{
    if (slot < 0 || slot >= BrushBrowserStore::kHotkeySlots) {
        disarmSlot();
        return;
    }
    if (m_armedSlot == slot) {
        // Clicking the already-armed slot disarms it
        disarmSlot();
        return;
    }
    if (m_armedSlot >= 0) {
        m_cells[m_armedSlot]->setArmed(false);
    }
    m_armedSlot = slot;
    m_cells[m_armedSlot]->setArmed(true);
    updateToolbar();
    Q_EMIT armedSlotChanged(m_armedSlot);
}

void HotkeyGridWidget::disarmSlot()
{
    if (m_armedSlot < 0) {
        return;
    }
    m_cells[m_armedSlot]->setArmed(false);
    m_armedSlot = -1;
    updateToolbar();
    Q_EMIT armedSlotChanged(-1);
}

void HotkeyGridWidget::setActivePresetName(const QString &presetName)
{
    if (m_activePresetName == presetName) {
        return;
    }
    m_activePresetName = presetName;
    for (int i = 0; i < BrushBrowserStore::kHotkeySlots; ++i) {
        const QString p = m_controller->store()->hotkeySlot(i);
        const bool isAct = !m_activePresetName.isEmpty() && !p.isEmpty()
                           && (p == m_activePresetName
                               || m_controller->registry()->canonicalPresetName(p) == m_activePresetName);
        m_cells[i]->setActiveBrush(isAct);
    }
    updateToolbar();
}

void HotkeyGridWidget::setCompareMarkLabel(const QString &presetName, const QString &displayLabel)
{
    m_compareMarkPreset = presetName;
    m_compareMarkLabel = displayLabel;
}

void HotkeyGridWidget::refreshAll()
{
    updateRowHeaders();
    for (int i = 0; i < BrushBrowserStore::kHotkeySlots; ++i) {
        const QString p = m_controller->store()->hotkeySlot(i);
        const bool isAct = !m_activePresetName.isEmpty() && !p.isEmpty()
                           && (p == m_activePresetName
                               || m_controller->registry()->canonicalPresetName(p) == m_activePresetName);
        m_cells[i]->setActiveBrush(isAct);
        m_cells[i]->setArmed(i == m_armedSlot);
        m_cells[i]->refreshVisuals();
    }
    updateToolbar();
}

void HotkeyGridWidget::updateToolbar()
{
    auto *store = m_controller->store();
    m_btnUndo->setEnabled(store->canUndo());
    m_btnRedo->setEnabled(store->canRedo());

    const bool hasArmed = (m_armedSlot >= 0);
    m_btnAssignCurrent->setEnabled(hasArmed && !m_activePresetName.isEmpty());
    m_btnClear->setEnabled(hasArmed && !store->hotkeySlot(m_armedSlot).isEmpty());

    if (hasArmed) {
        const QString code = BrushBrowserStore::slotCode(m_armedSlot);
        const QString trig = BrushBrowserStore::slotHumanTrigger(m_armedSlot);
        const QString cur = store->hotkeySlot(m_armedSlot);
        const QString curNid = store->hotkeySlotNodeId(m_armedSlot);
        const QString curDisp = cur.isEmpty() ? QStringLiteral("empty") : store->presetDisplayLabel(cur, curNid);
        m_statusBanner->setText(
            QStringLiteral("Assigning %1 (%2 · %3) — click any brush below, or Esc")
                .arg(code, trig, curDisp));
        m_statusBanner->setStyleSheet(QStringLiteral(
            "QLabel { background: rgba(56, 189, 248, 42); border: 1px solid #38bdf8; "
            "border-radius: 4px; padding: 2px 6px; color: #bae6fd; font-size: 11px; font-weight: 600; }"));
    } else {
        const int assigned = store->assignedHotkeyCount();
        m_statusBanner->setText(
            QStringLiteral("Hotkeys: %1/%2 · Click a slot to assign · Drag to swap or drop brushes")
                .arg(assigned)
                .arg(BrushBrowserStore::kHotkeySlots));
        m_statusBanner->setStyleSheet(QStringLiteral(
            "QLabel { color: rgba(190, 198, 212, 210); font-size: 11px; padding: 2px 2px; }"));
    }
}

void HotkeyGridWidget::onSlotClicked(int slot)
{
    armSlot(slot);
}

void HotkeyGridWidget::onSlotDoubleClicked(int slot)
{
    const QString preset = m_controller->store()->hotkeySlot(slot);
    if (!preset.isEmpty()) {
        const QString nid = m_controller->store()->hotkeySlotNodeId(slot);
        disarmSlot();
        Q_EMIT activatePresetRequested(preset, nid);
    }
}

void HotkeyGridWidget::onSlotClear(int slot)
{
    if (m_controller->store()->clearHotkeySlot(slot)) {
        m_controller->saveStore();
    }
}

void HotkeyGridWidget::onSlotSwap(int srcSlot, int dstSlot)
{
    if (m_controller->store()->swapHotkeySlots(srcSlot, dstSlot)) {
        m_controller->saveStore();
    }
}

void HotkeyGridWidget::onPresetsDropped(int startSlot, const QStringList &presetNames, const QStringList &nodeIds)
{
    QVector<BrushBrowserStore::HotkeyAssignment> changes;
    for (int i = 0; i < presetNames.size(); ++i) {
        const int target = startSlot + i;
        if (target >= BrushBrowserStore::kHotkeySlots) {
            break;
        }
        const QString nid = (i < nodeIds.size()) ? nodeIds[i] : QString();
        changes.append({target, presetNames[i], nid});
    }
    if (m_controller->store()->setHotkeySlotsBatch(changes)) {
        m_controller->saveStore();
        disarmSlot();
    }
}

void HotkeyGridWidget::onSlotContextMenu(int slot, const QPoint &globalPos)
{
    const QString preset = m_controller->store()->hotkeySlot(slot);
    const QString nid = m_controller->store()->hotkeySlotNodeId(slot);
    const QString disp = preset.isEmpty() ? QString() : m_controller->store()->presetDisplayLabel(preset, nid);
    const int row = BrushBrowserStore::slotRow(slot);

    QMenu menu(this);

    QAction *actUse = menu.addAction(QStringLiteral("Paint With This Brush"));
    actUse->setEnabled(!preset.isEmpty());
    connect(actUse, &QAction::triggered, this, [this, preset, nid]() { Q_EMIT activatePresetRequested(preset, nid); });

    QAction *actReveal = menu.addAction(QStringLiteral("Reveal in Brush Browser"));
    actReveal->setEnabled(!preset.isEmpty());
    connect(actReveal, &QAction::triggered, this, [this, preset, nid]() { Q_EMIT revealPresetRequested(preset, nid); });

    QAction *actEdit = menu.addAction(QStringLiteral("Edit Brush Settings…"));
    actEdit->setEnabled(!preset.isEmpty());
    connect(actEdit, &QAction::triggered, this, [this, preset]() { Q_EMIT editPresetRequested(preset); });

    if (!preset.isEmpty()) {
        menu.addSeparator();
        if (!m_compareMarkPreset.isEmpty()) {
            QAction *actCmp = menu.addAction(QStringLiteral("Compare with \"%1\"…").arg(m_compareMarkLabel));
            connect(actCmp, &QAction::triggered, this, [this, preset, disp]() {
                Q_EMIT compareWithMarkRequested(preset, disp);
            });
        }
        QAction *actMark = menu.addAction(QStringLiteral("Mark for Compare (A)"));
        connect(actMark, &QAction::triggered, this, [this, preset, disp]() {
            Q_EMIT markForCompareRequested(preset, disp);
        });
    }

    menu.addSeparator();
    const QString curLabel = m_activePresetName.isEmpty()
                                 ? QStringLiteral("Assign Current Brush")
                                 : QStringLiteral("Assign Current Brush (%1)")
                                       .arg(m_controller->store()->presetDisplayLabel(m_activePresetName));
    QAction *actAssignCur = menu.addAction(curLabel);
    actAssignCur->setEnabled(!m_activePresetName.isEmpty() && m_activePresetName != preset);
    connect(actAssignCur, &QAction::triggered, this, [this, slot]() {
        Q_EMIT assignCurrentBrushRequested(slot);
    });

    QAction *actClear = menu.addAction(QStringLiteral("Clear Slot"));
    actClear->setEnabled(!preset.isEmpty());
    connect(actClear, &QAction::triggered, this, [this, slot]() { onSlotClear(slot); });

    menu.addSeparator();
    QAction *actRowLabel = menu.addAction(QStringLiteral("Label Row '%1'…").arg(BrushBrowserStore::rowKeyLabel(row)));
    connect(actRowLabel, &QAction::triggered, this, [this, row]() { renameRow(row); });

    menu.exec(globalPos);
}

void HotkeyGridWidget::showSettingsMenu()
{
    QMenu menu(this);

    // Tap window slider inside a QWidgetAction
    auto *tapWidget = new QWidget(&menu);
    auto *tapLay = new QHBoxLayout(tapWidget);
    tapLay->setContentsMargins(10, 6, 10, 6);
    tapLay->setSpacing(6);
    auto *tapTitle = new QLabel(QStringLiteral("Multi-tap window:"), tapWidget);
    auto *tapSlider = new QSlider(Qt::Horizontal, tapWidget);
    tapSlider->setRange(150, 800);
    tapSlider->setSingleStep(25);
    tapSlider->setValue(m_controller->tapWindowMs());
    tapSlider->setFixedWidth(110);
    auto *tapVal = new QLabel(QStringLiteral("%1 ms").arg(m_controller->tapWindowMs()), tapWidget);
    tapVal->setFixedWidth(44);
    tapVal->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    connect(tapSlider, &QSlider::valueChanged, this, [this, tapVal](int v) {
        tapVal->setText(QStringLiteral("%1 ms").arg(v));
        m_controller->setTapWindowMs(v);
    });
    tapLay->addWidget(tapTitle);
    tapLay->addWidget(tapSlider);
    tapLay->addWidget(tapVal);
    auto *tapAction = new QWidgetAction(&menu);
    tapAction->setDefaultWidget(tapWidget);
    menu.addAction(tapAction);

    menu.addSeparator();

    QAction *actWrap = menu.addAction(QStringLiteral("Wrap to ×1 on 4th tap"));
    actWrap->setCheckable(true);
    actWrap->setChecked(m_controller->wrapOnFourthTap());
    connect(actWrap, &QAction::toggled, m_controller, &BrushBrowserController::setWrapOnFourthTap);

    QAction *actSkip = menu.addAction(QStringLiteral("Skip empty slots on multi-tap"));
    actSkip->setCheckable(true);
    actSkip->setChecked(m_controller->skipEmptySlots());
    connect(actSkip, &QAction::toggled, m_controller, &BrushBrowserController::setSkipEmptySlots);

    QAction *actPrev = menu.addAction(QStringLiteral("Activate previous brush on 2nd press (single-tap)"));
    actPrev->setCheckable(true);
    actPrev->setChecked(m_controller->activatePrevOnSecondPress());
    connect(actPrev, &QAction::toggled, m_controller, &BrushBrowserController::setActivatePrevOnSecondPress);

    QAction *actMsg = menu.addAction(QStringLiteral("Show on-canvas popup when switching preset"));
    actMsg->setCheckable(true);
    actMsg->setChecked(m_controller->showFloatingMessage());
    connect(actMsg, &QAction::toggled, m_controller, &BrushBrowserController::setShowFloatingMessage);

    QAction *actBadges = menu.addAction(QStringLiteral("Show hotkey badges on browser tiles"));
    actBadges->setCheckable(true);
    actBadges->setChecked(m_controller->showHotkeyBadges());
    connect(actBadges, &QAction::toggled, m_controller, &BrushBrowserController::setShowHotkeyBadges);

    menu.exec(m_btnSettings->mapToGlobal(m_btnSettings->rect().bottomLeft()));
}
