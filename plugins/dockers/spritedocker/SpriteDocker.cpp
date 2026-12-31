/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "SpriteDocker.h"

#include <QButtonGroup>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QStackedWidget>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QPainter>
#include <QRegularExpression>
#include <QPen>
#include <QPushButton>
#include <QToolButton>
#include <QVBoxLayout>
#include <memory>

#include <KoDockFactoryBase.h>
#include <KoDockRegistry.h>
#include <kpluginfactory.h>
#include <klocalizedstring.h>

#include <KisViewManager.h>
#include <KisSpriteDrawingMenu.h>
#include <kis_command_utils.h>
#include <kis_image.h>
#include <kis_image_animation_interface.h>
#include <kis_keyframe_channel.h>
#include <kis_layer_utils.h>
#include <kis_node_manager.h>
#include <kis_paint_layer.h>
#include <kis_processing_applicator.h>
#include <kis_raster_keyframe_channel.h>
#include <kis_scalar_keyframe_channel.h>
#include <kis_group_layer.h>
#include <commands/kis_image_layer_add_command.h>
#include <commands/kis_image_layer_move_command.h>
#include <commands/kis_image_layer_remove_command.h>

namespace
{
const int NO_DRAWING_ROLE = Qt::UserRole + 1;   // item data: the drawing (set frame)

/// Dashed square (empty drawing), crossed for "No drawing".
QIcon placeholderIcon(bool crossed)
{
    QImage img(96, 96, QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::transparent);
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing);
    QPen pen(QColor(150, 150, 150), 4, Qt::DashLine);
    p.setPen(pen);
    p.drawRect(12, 12, 72, 72);
    if (crossed) p.drawLine(12, 84, 84, 12);
    p.end();
    return QIcon(QPixmap::fromImage(img));
}

QListWidgetItem *stripItem(QListWidget *strip, const QIcon &icon, const QString &text, int drawing)
{
    QListWidgetItem *it = new QListWidgetItem(icon, text, strip);
    it->setSizeHint(QSize(80, 92));
    it->setTextAlignment(Qt::AlignHCenter | Qt::AlignTop);
    it->setData(NO_DRAWING_ROLE, drawing);
    return it;
}
}

SpriteDock::SpriteDock()
    : QDockWidget(i18n("OpenToonz: Sprites"))
{
    QWidget *page = new QWidget(this);
    QVBoxLayout *v = new QVBoxLayout(page);
    v->setSpacing(6);

    // ---- header: which sprite, which set ------------------------------------
    m_title = new QLabel(i18n("Select a sprite layer"), page);
    m_title->setWordWrap(true);
    QFont titleFont = m_title->font();
    titleFont.setBold(true);
    m_title->setFont(titleFont);
    v->addWidget(m_title);
    m_body = new QWidget(page);
    v->addWidget(m_body, 1);
    QVBoxLayout *b = new QVBoxLayout(m_body);
    b->setContentsMargins(0, 0, 0, 0);
    b->setSpacing(6);

    QHBoxLayout *setRow = new QHBoxLayout();
    setRow->addWidget(new QLabel(i18n("Set / skin:"), m_body));
    m_set = new QComboBox(m_body);
    m_set->setToolTip(i18n("The drawing set this sprite shows. Switching sets keeps each keyframe's drawing "
                           "by name (else by position): skins, e.g. day / night versions."));
    setRow->addWidget(m_set, 1);
    b->addLayout(setRow);

    // ---- mode: two big tabs, and a banner saying what edits touch -----------
    QHBoxLayout *modeRow = new QHBoxLayout();
    modeRow->setSpacing(0);
    m_mode = new QButtonGroup(m_body);
    for (int id : {int(KisSpriteLayer::Animate), int(KisSpriteLayer::EditDrawing)}) {
        QToolButton *bt = new QToolButton(m_body);
        bt->setCheckable(true);
        bt->setAutoRaise(false);
        bt->setToolButtonStyle(Qt::ToolButtonTextOnly);
        bt->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        bt->setMinimumHeight(30);
        bt->setText(id == KisSpriteLayer::Animate ? i18n("Animate") : i18n("Edit Drawing"));
        bt->setToolTip(id == KisSpriteLayer::Animate
                           ? i18n("Pose this instance: move, rotate, scale, flip. The drawing is never changed.")
                           : i18n("Change the drawing itself: shown unposed; painting and transforms change the "
                                  "drawing in every instance that uses it."));
        m_mode->addButton(bt, id);
        modeRow->addWidget(bt);
    }
    b->addLayout(modeRow);
    m_banner = new QLabel(m_body);
    m_banner->setWordWrap(true);
    m_banner->setContentsMargins(8, 5, 8, 5);
    b->addWidget(m_banner);

    // ---- drawings (both modes: which drawing shows / which one you edit) ----
    m_stripTitle = new QLabel(m_body);
    b->addWidget(m_stripTitle);
    m_strip = new QListWidget(m_body);
    m_strip->setViewMode(QListView::IconMode);
    m_strip->setFlow(QListView::LeftToRight);
    m_strip->setWrapping(true);
    m_strip->setResizeMode(QListView::Adjust);
    m_strip->setMovement(QListView::Static);
    m_strip->setIconSize(QSize(64, 64));
    // no uniform item sizes: Qt would size every cell from the first item
    // (text-only "No drawing") and squash the previews out of view
    m_strip->setGridSize(QSize(80, 92));
    m_strip->setSpacing(2);
    m_strip->setTextElideMode(Qt::ElideRight);
    m_strip->setMinimumHeight(100);
    b->addWidget(m_strip, 1);

    m_pages = new QStackedWidget(m_body);
    b->addWidget(m_pages);

    // ---- Animate page: pose, sampling, instances ----------------------------
    QWidget *animate = new QWidget(m_pages);
    QVBoxLayout *a = new QVBoxLayout(animate);
    a->setContentsMargins(0, 0, 0, 0);
    m_poseBox = new QGroupBox(animate);
    QFormLayout *pose = new QFormLayout(m_poseBox);
    auto spin = [&](qreal lo, qreal hi, int decimals, const QString &suffix) {
        QDoubleSpinBox *s = new QDoubleSpinBox(m_poseBox);
        s->setRange(lo, hi);
        s->setDecimals(decimals);
        s->setSuffix(suffix);
        s->setKeyboardTracking(false);
        return s;
    };
    m_x = spin(-100000, 100000, 1, i18n(" px"));
    m_y = spin(-100000, 100000, 1, i18n(" px"));
    m_x->setPrefix(QStringLiteral("X "));
    m_y->setPrefix(QStringLiteral("Y "));
    m_rotation = spin(-3600, 3600, 1, QStringLiteral("°"));
    m_scale = spin(1, 10000, 1, QStringLiteral(" %"));
    QHBoxLayout *xy = new QHBoxLayout();
    xy->addWidget(m_x);
    xy->addWidget(m_y);
    pose->addRow(i18n("Position:"), xy);
    pose->addRow(i18n("Rotation:"), m_rotation);
    QHBoxLayout *scaleRow = new QHBoxLayout();
    scaleRow->addWidget(m_scale, 1);
    m_flipH = new QToolButton(m_poseBox);
    m_flipH->setText(QStringLiteral("⇆"));
    m_flipH->setCheckable(true);
    m_flipH->setToolTip(i18n("Flip horizontally (keys the pose)"));
    m_flipV = new QToolButton(m_poseBox);
    m_flipV->setText(QStringLiteral("⇅"));
    m_flipV->setCheckable(true);
    m_flipV->setToolTip(i18n("Flip vertically (keys the pose)"));
    scaleRow->addWidget(m_flipH);
    scaleRow->addWidget(m_flipV);
    pose->addRow(i18n("Scale:"), scaleRow);
    // the pivot is the sprite's, not per frame: moving it changes every pose key
    m_pivotX = spin(-100000, 100000, 0, i18n(" px"));
    m_pivotY = spin(-100000, 100000, 0, i18n(" px"));
    m_pivotX->setPrefix(QStringLiteral("X "));
    m_pivotY->setPrefix(QStringLiteral("Y "));
    for (QDoubleSpinBox *p : {m_pivotX, m_pivotY}) {
        p->setToolTip(i18n("What this sprite turns, flips and scales around, in drawing pixels. "
                           "Shared by every frame: moving it changes every pose."));
    }
    m_pivotCentre = new QToolButton(m_poseBox);
    m_pivotCentre->setText(i18n("Centre"));
    m_pivotCentre->setToolTip(i18n("Put the pivot at the centre of the drawing shown now"));
    QHBoxLayout *pivotRow = new QHBoxLayout();
    pivotRow->addWidget(m_pivotX);
    pivotRow->addWidget(m_pivotY);
    pivotRow->addWidget(m_pivotCentre);
    pose->addRow(i18n("Pivot:"), pivotRow);
    m_interp = new QComboBox(m_poseBox);
    m_interp->addItems({i18n("Hold"), i18n("Linear"), i18n("Smooth")});
    m_interp->setToolTip(i18n("How the pose keys on this frame lead to the next key. Curves: Animation Curves docker."));
    m_step = new QComboBox(m_poseBox);
    m_step->addItems({i18n("1s"), i18n("2s"), i18n("3s"), i18n("4s")});
    m_step->setToolTip(i18n("OpenToonz curve step: hold tweened pose values on 1s, 2s, 3s, or 4s."));
    QHBoxLayout *interpRow = new QHBoxLayout();
    interpRow->addWidget(m_interp, 1);
    interpRow->addWidget(m_step);
    pose->addRow(i18n("To next key:"), interpRow);
    m_sampling = new QComboBox(m_poseBox);
    m_sampling->addItems({i18n("Crisp (no new colours)"), i18n("Smooth")});
    m_sampling->setToolTip(i18n("How rotated / scaled poses are resampled. Moves, flips and quarter turns are "
                                "exact either way."));
    pose->addRow(i18n("Sampling:"), m_sampling);
    m_parentPeg = new QComboBox(m_poseBox);
    m_parentPeg->setToolTip(i18n("OpenToonz Pegbar parent: inherit world transform from another sprite or attach to a layer's hook."));
    m_parentHook = new QComboBox(m_poseBox);
    m_parentHook->addItem(i18n("Pegbar"), 0);
    for (int h = 1; h <= KisSpriteLayer::MaxHookIndex; ++h) {
        m_parentHook->addItem(QStringLiteral("H%1").arg(h), h);
    }
    m_parentHook->setToolTip(i18n("Attachment hook on parent layer (Pegbar = inherit transform only; H1..H8 = pin pivot to parent drawing hook)."));
    QHBoxLayout *pegRow = new QHBoxLayout();
    pegRow->addWidget(m_parentPeg, 1);
    pegRow->addWidget(m_parentHook);
    pose->addRow(i18n("Parent:"), pegRow);
    QHBoxLayout *keyRow = new QHBoxLayout();
    m_key = new QPushButton(i18n("Key Pose"), m_poseBox);
    m_key->setToolTip(i18n("Key the whole pose on this frame"));
    m_reset = new QPushButton(i18n("Clear Keys"), m_poseBox);
    m_reset->setToolTip(i18n("Remove the pose keys on this frame"));
    keyRow->addWidget(m_key);
    keyRow->addWidget(m_reset);
    keyRow->addStretch(1);
    pose->addRow(keyRow);
    a->addWidget(m_poseBox);

    // instances: every sprite layer of this set (one copy each, own drawing + pose)
    QGroupBox *instBox = new QGroupBox(i18n("Instances"), animate);
    QVBoxLayout *ib = new QVBoxLayout(instBox);
    m_instances = new QListWidget(instBox);
    m_instances->setIconSize(QSize(32, 32));
    m_instances->setMaximumHeight(110);
    m_instances->setToolTip(i18n("Every sprite showing this drawing set. Click one to pose it here; "
                                 "⇆ / ⇅ mark a flipped instance."));
    ib->addWidget(m_instances);
    QHBoxLayout *instanceButtons = new QHBoxLayout();
    m_addInstance = new QPushButton(i18n("Add Instance"), instBox);
    m_addInstance->setToolTip(i18n("Another copy of this sprite on the same frames, with its own drawing and pose "
                                   "(kept in a collapsed group named after the set)"));
    m_removeInstance = new QPushButton(i18n("Remove"), instBox);
    m_removeInstance->setToolTip(i18n("Delete this instance (the drawings stay in the set)"));
    instanceButtons->addWidget(m_addInstance);
    instanceButtons->addWidget(m_removeInstance);
    instanceButtons->addStretch(1);
    ib->addLayout(instanceButtons);
    a->addWidget(instBox);
    m_pages->addWidget(animate);              // index = KisSpriteLayer::Animate

    // ---- Edit Drawing page: the drawing library -----------------------------
    QWidget *edit = new QWidget(m_pages);
    QVBoxLayout *e = new QVBoxLayout(edit);
    e->setContentsMargins(0, 0, 0, 0);
    QGroupBox *libBox = new QGroupBox(i18n("Drawings in the set"), edit);
    QVBoxLayout *lb = new QVBoxLayout(libBox);
    QHBoxLayout *stripButtons = new QHBoxLayout();
    m_new = new QPushButton(i18n("New"), libBox);
    m_new->setToolTip(i18n("Add a blank drawing to the set and show it on this frame"));
    m_dup = new QPushButton(i18n("Duplicate"), libBox);
    m_dup->setToolTip(i18n("Copy the shown drawing as a new one and show it on this frame"));
    m_rename = new QPushButton(i18n("Rename"), libBox);
    for (QPushButton *bt : {m_new, m_dup, m_rename}) stripButtons->addWidget(bt);
    stripButtons->addStretch(1);
    lb->addLayout(stripButtons);
    m_editInfo = new QLabel(libBox);
    m_editInfo->setWordWrap(true);
    lb->addWidget(m_editInfo);
    e->addWidget(libBox);
    e->addStretch(1);
    m_pages->addWidget(edit);                 // index = KisSpriteLayer::EditDrawing

    setWidget(page);
    m_body->setEnabled(false);

    m_refreshTimer.setSingleShot(true);
    m_refreshTimer.setInterval(120);
    connect(&m_refreshTimer, &QTimer::timeout, this, &SpriteDock::refresh);

    connect(m_set, qOverload<int>(&QComboBox::activated), this, &SpriteDock::onSetChosen);
    connect(m_mode, &QButtonGroup::idClicked, this, &SpriteDock::onModeChosen);
    connect(m_sampling, qOverload<int>(&QComboBox::activated), this, [this](int i) {
        if (KisSpriteLayerSP s = sprite()) s->setSampling(KisSpriteLayer::Sampling(i));
    });
    connect(m_instances, &QListWidget::itemClicked, this, [this](QListWidgetItem *it) {
        KisImageSP img = image();
        if (!img || m_updating) return;
        activate(KisLayerUtils::findNodeByUuid(img->root(), QUuid(it->data(Qt::UserRole).toString())));
    });
    connect(m_addInstance, &QPushButton::clicked, this, &SpriteDock::addInstance);
    connect(m_removeInstance, &QPushButton::clicked, this, &SpriteDock::removeInstance);
    connect(m_strip, &QListWidget::itemClicked, this, &SpriteDock::onDrawingClicked);
    connect(m_strip, &QListWidget::itemDoubleClicked, this, &SpriteDock::onDrawingDoubleClicked);
    connect(m_new, &QPushButton::clicked, this, [this]() { newDrawing(false); });
    connect(m_dup, &QPushButton::clicked, this, [this]() { newDrawing(true); });
    connect(m_rename, &QPushButton::clicked, this, [this]() {
        if (QListWidgetItem *it = m_strip->currentItem()) onDrawingDoubleClicked(it);
    });
    connect(m_x, &QDoubleSpinBox::valueChanged, this,
            [this](double v) { poseEdited(KisKeyframeChannel::PositionX.id(), v); });
    connect(m_y, &QDoubleSpinBox::valueChanged, this,
            [this](double v) { poseEdited(KisKeyframeChannel::PositionY.id(), v); });
    connect(m_rotation, &QDoubleSpinBox::valueChanged, this,
            [this](double v) { poseEdited(KisKeyframeChannel::RotationZ.id(), v); });
    connect(m_scale, &QDoubleSpinBox::valueChanged, this, [this](double v) {
        // one scale field; the sign of each axis is its flip
        KisSpriteLayerSP s = sprite();
        if (!s || m_updating) return;
        const KisSpriteLayer::Pose p = s->poseAt(currentTime());
        const qreal sx = p.scaleX < 0 ? -v : v, sy = p.scaleY < 0 ? -v : v;
        const int t = currentTime();
        undoable(kundo2_i18n("Sprite Scale"), [s, t, sx, sy](KUndo2Command *parent) mutable {
            s->setPoseValue(KisKeyframeChannel::ScaleX.id(), t, sx, parent);
            s->setPoseValue(KisKeyframeChannel::ScaleY.id(), t, sy, parent);
        });
    });
    connect(m_flipH, &QToolButton::clicked, this, [this]() { flip(true); });
    connect(m_flipV, &QToolButton::clicked, this, [this]() { flip(false); });
    connect(m_pivotX, &QDoubleSpinBox::valueChanged, this,
            [this](double v) { setPivot(QPointF(v, m_pivotY->value())); });
    connect(m_pivotY, &QDoubleSpinBox::valueChanged, this,
            [this](double v) { setPivot(QPointF(m_pivotX->value(), v)); });
    connect(m_pivotCentre, &QToolButton::clicked, this, [this]() {
        if (KisSpriteLayerSP s = sprite()) {
            const QRect b = s->original() ? s->original()->exactBounds() : s->paintDevice()->exactBounds();
            if (!b.isEmpty()) setPivot(KisSpriteLayer::boundsPivot(b));
        }
    });
    connect(m_interp, qOverload<int>(&QComboBox::activated), this, &SpriteDock::setInterpolation);
    connect(m_step, qOverload<int>(&QComboBox::activated), this, &SpriteDock::setCurveStep);
    connect(m_parentPeg, qOverload<int>(&QComboBox::activated), this, [this](int) { onParentChanged(); });
    connect(m_parentHook, qOverload<int>(&QComboBox::activated), this, [this](int) { onParentChanged(); });
    connect(m_key, &QPushButton::clicked, this, [this]() {
        KisSpriteLayerSP s = sprite();
        if (!s) return;
        const int t = currentTime();
        const KisSpriteLayer::Pose p = s->poseAt(t);
        undoable(kundo2_i18n("Key Sprite Pose"), [s, t, p](KUndo2Command *parent) mutable { s->setPose(t, p, parent); });
    });
    connect(m_reset, &QPushButton::clicked, this, [this]() {
        KisSpriteLayerSP s = sprite();
        if (!s) return;
        const int t = currentTime();
        undoable(kundo2_i18n("Clear Sprite Pose Keys"), [s, t](KUndo2Command *parent) mutable { s->clearPoseKeys(t, parent); });
    });
}

// ---- canvas / state ------------------------------------------------------

void SpriteDock::setCanvas(KoCanvasBase *canvas)
{
    if (m_canvas == canvas) return;
    unsetCanvas();
    m_canvas = dynamic_cast<KisCanvas2 *>(canvas);
    if (!m_canvas) return;
    KisImageSP img = m_canvas->image();
    connect(m_canvas->viewManager()->nodeManager(), &KisNodeManager::sigNodeActivated, this,
            [this](KisNodeSP) { onNodeActivated(); });
    connect(img->animationInterface(), &KisImageAnimationInterface::sigUiTimeChanged, this,
            [this](int) { scheduleRefresh(false); });
    connect(img.data(), &KisImage::sigImageModified, this, [this]() { scheduleRefresh(true); });
    onNodeActivated();
}

void SpriteDock::unsetCanvas()
{
    if (m_canvas) {
        m_canvas->viewManager()->nodeManager()->disconnect(this);
        if (KisImageSP img = m_canvas->image()) {
            img->disconnect(this);
            img->animationInterface()->disconnect(this);
        }
    }
    m_canvas = nullptr;
    m_sprite = nullptr;
    refresh();
}

KisSpriteLayerSP SpriteDock::sprite() const
{
    return m_sprite;
}

KisImageSP SpriteDock::image() const
{
    return m_canvas ? KisImageSP(m_canvas->image()) : KisImageSP();
}

int SpriteDock::currentTime() const
{
    KisImageSP img = image();
    return img ? img->animationInterface()->currentUITime() : 0;
}

void SpriteDock::undoable(const KUndo2MagicString &text, std::function<void(KUndo2Command *)> edit)
{
    KisImageSP img = image();
    if (!img) return;
    KUndo2Command *cmd = new KisCommandUtils::LambdaCommand(text, [edit]() -> KUndo2Command * {
        std::unique_ptr<KUndo2Command> c(new KUndo2Command());
        edit(c.get());
        return c.release();
    });
    KisProcessingApplicator::runSingleCommandStroke(img, cmd, KisStrokeJobData::BARRIER, KisStrokeJobData::EXCLUSIVE);
    scheduleRefresh(true);
}

void SpriteDock::onNodeActivated()
{
    KisNodeSP node = m_canvas ? m_canvas->viewManager()->nodeManager()->activeNode() : KisNodeSP();
    m_sprite = qobject_cast<KisSpriteLayer *>(node.data());
    scheduleRefresh(true);
}

void SpriteDock::scheduleRefresh(bool strip)
{
    m_stripDirty = m_stripDirty || strip;
    m_refreshTimer.start();
}

void SpriteDock::refresh()
{
    KisSpriteLayerSP s = sprite();
    m_body->setEnabled(bool(s));
    if (!s) {
        m_title->setText(i18n("Select a sprite layer (Layer > New > Add Sprite Layer)"));
        m_strip->clear();
        m_set->clear();
        m_instances->clear();
        return;
    }
    m_title->setText(i18n("Sprite: %1", s->name()));
    m_updating = true;
    m_sampling->setCurrentIndex(int(s->sampling()));
    if (m_stripDirty) refreshStrip();
    refreshPose();
    refreshInstances();
    refreshMode();
    m_updating = false;
}

void SpriteDock::refreshMode()
{
    KisSpriteLayerSP s = sprite();
    if (!s) return;
    const bool animate = s->mode() == KisSpriteLayer::Animate;
    m_mode->button(int(s->mode()))->setChecked(true);
    m_pages->setCurrentIndex(int(s->mode()));
    const int users = instances().size();
    const int t = currentTime();
    // blue: only this instance moves; amber: the shared drawing changes
    m_banner->setStyleSheet(animate
        ? QStringLiteral("QLabel { background: rgba(60, 130, 220, 70); border-left: 4px solid rgb(60, 130, 220); }")
        : QStringLiteral("QLabel { background: rgba(230, 150, 40, 80); border-left: 4px solid rgb(230, 150, 40); }"));
    m_banner->setText(animate
        ? i18n("<b>Animating</b> %1: tools and the pose below move this instance only. "
               "The drawing is untouched.", s->name())
        : i18np("<b>Editing the drawing</b>: painting and transforms change the drawing itself. "
                "No other sprite uses it.",
                "<b>Editing the drawing</b>: painting and transforms change the drawing itself, "
                "in all %1 instances.", users));
    m_stripTitle->setText(animate ? i18n("Drawing on frame %1:", t) : i18n("Drawing being edited (frame %1):", t));
    m_strip->setToolTip(animate ? i18n("Click: show this drawing from the current frame on. Double-click: rename.")
                                : i18n("Click: edit this drawing (it is shown from the current frame on). "
                                       "Double-click: rename."));
    m_editInfo->setText(s->isSymbolGroup()
        ? i18n("<b>Sub-Xsheet (%1):</b> enter it (V, E) to edit its inner layers, or paint directly on its master layer — all instances update live.",
               s->drawingSet() ? s->drawingSet()->name() : QString())
        : i18n("Switch back to <b>Animate</b> to pose the sprite again."));
}

void SpriteDock::refreshStrip()
{
    m_stripDirty = false;
    KisSpriteLayerSP s = sprite();
    KisImageSP img = image();
    if (!s || !img) return;

    // Drawing sets: animated paint layers (TXshSimpleLevel) AND non-root group layers (TXshChildLevel multi-layer symbols)
    const QSignalBlocker bSet(m_set);
    m_set->clear();
    KisLayerUtils::recursiveApplyNodes(img->root(), [&](KisNodeSP node) {
        if (node == img->root() || node.data() == s.data() || qobject_cast<KisSpriteLayer *>(node.data())) return;
        if (qobject_cast<KisPaintLayer *>(node.data())) {
            if (!node->getKeyframeChannel(KisKeyframeChannel::Raster.id())) return;
            m_set->addItem(node->name(), node->uuid().toString());
        } else if (qobject_cast<KisGroupLayer *>(node.data())) {
            // Skip ancestor groups of this sprite to avoid trivial self-containment
            for (KisNodeSP p = s->parent(); p; p = p->parent()) {
                if (p == node) return;
            }
            m_set->addItem(i18n("[Symbol] %1", node->name()), node->uuid().toString());
        } else {
            return;
        }
        if (node->uuid().toString() == s->drawingSetUuid()) m_set->setCurrentIndex(m_set->count() - 1);
    });

    m_strip->clear();
    const int shown = s->drawingAt(currentTime());
    QListWidgetItem *none = stripItem(m_strip, placeholderIcon(true), i18n("No drawing"),
                                      int(KisSpriteLayer::NoDrawing));
    none->setToolTip(i18n("Show nothing from this frame until the next keyframe"));
    if (shown == KisSpriteLayer::NoDrawing) m_strip->setCurrentItem(none);
    const QList<int> drawings = s->drawings();
    for (int i = 0; i < drawings.size(); ++i) {
        const int d = drawings[i];
        const QImage thumb = s->drawingThumbnail(d, 96);
        // short labels fit the cell: the name, else the drawing's number
        const QString name = KisSpriteLayer::drawingName(img, s->drawingSetUuid(), d);
        QListWidgetItem *it = stripItem(m_strip, thumb.isNull() ? placeholderIcon(false) : QIcon(QPixmap::fromImage(thumb)),
                                        name.isEmpty() ? QString::number(i + 1) : name, d);
        it->setToolTip(i18n("%1 (set frame %2)%3", KisSpriteDrawingMenu::displayName(img, s, d), d,
                            thumb.isNull() ? i18n(", empty") : QString()));
        if (d == shown) m_strip->setCurrentItem(it);
    }
}

void SpriteDock::refreshPose()
{
    KisSpriteLayerSP s = sprite();
    if (!s) return;
    const int t = currentTime();
    const KisSpriteLayer::Pose p = s->poseAt(t);
    const bool keyed = s->hasPoseKeyAt(t);
    m_poseBox->setTitle(keyed ? i18n("Pose at frame %1 ◆ keyed", t) : i18n("Pose at frame %1", t));
    const QSignalBlocker b1(m_x), b2(m_y), b3(m_rotation), b4(m_scale), b5(m_flipH), b6(m_flipV), b7(m_pivotX),
        b8(m_pivotY);
    const QPointF pivot = s->pivot();
    m_pivotX->setValue(pivot.x());
    m_pivotY->setValue(pivot.y());
    m_x->setValue(p.x);
    m_y->setValue(p.y);
    m_rotation->setValue(p.rotation);
    m_scale->setValue(qAbs(p.scaleX));
    m_flipH->setChecked(p.scaleX < 0);
    m_flipV->setChecked(p.scaleY < 0);
    // interpolation & curve step of this frame's key (first pose channel that has one)
    int mode = 0;
    int step = 1;
    for (const QString &id : KisSpriteLayer::poseChannelIds()) {
        auto *ch = dynamic_cast<KisScalarKeyframeChannel *>(s->getKeyframeChannel(id));
        if (KisScalarKeyframeSP kf = ch ? ch->keyframeAt<KisScalarKeyframe>(t) : KisScalarKeyframeSP()) {
            mode = int(kf->interpolationMode());
            step = qBound(1, kf->step(), 4);
            break;
        }
    }
    m_interp->setCurrentIndex(mode);
    m_interp->setEnabled(keyed);
    m_step->setCurrentIndex(step - 1);
    m_step->setEnabled(keyed && mode != int(KisScalarKeyframe::Constant));
    m_reset->setEnabled(keyed);

    // Refresh Pegbar parent & hook selectors
    if (KisImageSP img = image()) {
        const QSignalBlocker bp(m_parentPeg), bh(m_parentHook);
        m_parentPeg->clear();
        m_parentPeg->addItem(i18n("None"), QString());
        int selIdx = 0;
        KisLayerUtils::recursiveApplyNodes(img->root(), [&](KisNodeSP node) {
            if (node == img->root() || node.data() == s.data()) return;
            const bool isSp = qobject_cast<KisSpriteLayer *>(node.data()) != nullptr;
            const bool isPl = !isSp && qobject_cast<KisPaintLayer *>(node.data()) != nullptr;
            if (!isSp && !isPl) return;
            const QString label = isSp ? i18n("[Sprite] %1", node->name()) : node->name();
            m_parentPeg->addItem(label, node->uuid().toString());
            if (node->uuid().toString() == s->parentPegUuid()) {
                selIdx = m_parentPeg->count() - 1;
            }
        });
        m_parentPeg->setCurrentIndex(selIdx);
        m_parentHook->setCurrentIndex(qBound(0, s->parentHookIndex(), KisSpriteLayer::MaxHookIndex));
        m_parentHook->setEnabled(selIdx > 0);
    }
    // and keep the strip's selection on the drawing shown now
    const int shown = s->drawingAt(t);
    for (int i = 0; i < m_strip->count(); ++i) {
        if (m_strip->item(i)->data(NO_DRAWING_ROLE).toInt() == shown) m_strip->setCurrentRow(i);
    }
}

// ---- edits ---------------------------------------------------------------

void SpriteDock::onSetChosen(int index)
{
    KisSpriteLayerSP s = sprite();
    KisImageSP img = image();
    if (!s || !img || index < 0) return;
    KisNodeSP set = KisLayerUtils::findNodeByUuid(img->root(), QUuid(m_set->itemData(index).toString()));
    if (!set || set->uuid().toString() == s->drawingSetUuid()) return;
    // ponytail: a skin switch is not on the undo stack; switch back to undo it
    if (img->tryBarrierLock()) {
        s->switchDrawingSet(set);
        img->unlock();
    }
    scheduleRefresh(true);
}

void SpriteDock::onModeChosen(int id)
{
    if (KisSpriteLayerSP s = sprite()) s->setMode(KisSpriteLayer::Mode(id));
    refreshMode();
}

void SpriteDock::onDrawingClicked(QListWidgetItem *item)
{
    KisSpriteLayerSP s = sprite();
    KisImageSP img = image();
    if (!s || !img || m_updating) return;
    const int d = item->data(NO_DRAWING_ROLE).toInt();
    if (d == s->drawingAt(currentTime())) return;
    KisSpriteDrawingMenu::showDrawing(img, s, currentTime(), d);
    scheduleRefresh(false);
}

void SpriteDock::onDrawingDoubleClicked(QListWidgetItem *item)
{
    KisSpriteLayerSP s = sprite();
    const int d = item->data(NO_DRAWING_ROLE).toInt();
    if (!s || d < 0) return;
    KisSpriteDrawingMenu::renameDrawing(this, image(), s, d);
    scheduleRefresh(true);
}

void SpriteDock::newDrawing(bool duplicate)
{
    KisSpriteLayerSP s = sprite();
    KisImageSP img = image();
    KisNodeSP set = s ? s->drawingSet() : KisNodeSP();
    auto *ch = set ? dynamic_cast<KisRasterKeyframeChannel *>(set->getKeyframeChannel(KisKeyframeChannel::Raster.id()))
                   : nullptr;
    if (!ch) return;
    const int fresh = ch->lastKeyframeTime() + 1;          // after the set's last drawing
    const int source = s->drawingAt(currentTime());
    const int t = currentTime();
    undoable(duplicate ? kundo2_i18n("Duplicate Drawing") : kundo2_i18n("New Drawing"),
             [s, ch, fresh, source, duplicate, t](KUndo2Command *parent) mutable {
                 if (duplicate && source >= 0) ch->copyKeyframe(source, fresh, parent);
                 else ch->addKeyframe(fresh, parent);
                 s->showDrawing(t, fresh, parent);
             });
    s->setMode(KisSpriteLayer::EditDrawing);                // draw it in place
    refreshMode();
}

void SpriteDock::poseEdited(const QString &channelId, qreal value)
{
    KisSpriteLayerSP s = sprite();
    if (!s || m_updating) return;
    const int t = currentTime();
    undoable(kundo2_i18n("Sprite Pose"), [s, channelId, t, value](KUndo2Command *parent) mutable {
        s->setPoseValue(channelId, t, value, parent);
    });
}

void SpriteDock::flip(bool horizontal)
{
    KisSpriteLayerSP s = sprite();
    if (!s) return;
    const int t = currentTime();
    const KisSpriteLayer::Pose p = s->poseAt(t);
    const QString id = horizontal ? KisKeyframeChannel::ScaleX.id() : KisKeyframeChannel::ScaleY.id();
    const qreal v = -(horizontal ? p.scaleX : p.scaleY);
    undoable(kundo2_i18n("Flip Sprite"), [s, id, t, v](KUndo2Command *parent) mutable { s->setPoseValue(id, t, v, parent); });
}

void SpriteDock::setPivot(const QPointF &pivot)
{
    KisSpriteLayerSP s = sprite();
    if (!s || m_updating || s->pivot() == pivot) return;
    undoable(kundo2_i18n("Sprite Pivot"), [s, pivot](KUndo2Command *parent) mutable { s->setPivot(pivot, parent); });
}

void SpriteDock::setInterpolation(int mode)
{
    KisSpriteLayerSP s = sprite();
    if (!s) return;
    const int t = currentTime();
    undoable(kundo2_i18n("Sprite Pose Interpolation"), [s, t, mode](KUndo2Command *parent) mutable {
        for (const QString &id : KisSpriteLayer::poseChannelIds()) {
            auto *ch = dynamic_cast<KisScalarKeyframeChannel *>(s->getKeyframeChannel(id));
            if (KisScalarKeyframeSP kf = ch ? ch->keyframeAt<KisScalarKeyframe>(t) : KisScalarKeyframeSP()) {
                kf->setInterpolationMode(KisScalarKeyframe::InterpolationMode(mode), parent);
            }
        }
    });
}

void SpriteDock::setCurveStep(int index)
{
    KisSpriteLayerSP s = sprite();
    if (!s) return;
    const int t = currentTime();
    const int step = qBound(1, index + 1, 4);
    undoable(kundo2_i18n("Sprite Pose Step"), [s, t, step](KUndo2Command *parent) mutable {
        for (const QString &id : KisSpriteLayer::poseChannelIds()) {
            auto *ch = dynamic_cast<KisScalarKeyframeChannel *>(s->getKeyframeChannel(id));
            if (KisScalarKeyframeSP kf = ch ? ch->keyframeAt<KisScalarKeyframe>(t) : KisScalarKeyframeSP()) {
                kf->setStep(step, parent);
            }
        }
    });
}

void SpriteDock::onParentChanged()
{
    KisSpriteLayerSP s = sprite();
    KisImageSP img = image();
    if (!s || !img || m_updating) return;
    const QString uuid = m_parentPeg->currentData().toString();
    KisNodeSP parentNode = uuid.isEmpty() ? KisNodeSP() : KisLayerUtils::findNodeByUuid(img->root(), QUuid(uuid));
    const int hookIdx = parentNode ? m_parentHook->currentData().toInt() : 0;
    s->setParentPeg(parentNode, hookIdx);
    refreshPose();
}

// ---- instances -----------------------------------------------------------

QList<KisSpriteLayerSP> SpriteDock::instances() const
{
    QList<KisSpriteLayerSP> list;
    KisSpriteLayerSP s = sprite();
    KisImageSP img = image();
    if (!s || !img) return list;
    KisLayerUtils::recursiveApplyNodes(img->root(), [&](KisNodeSP node) {
        KisSpriteLayer *other = qobject_cast<KisSpriteLayer *>(node.data());
        if (other && other->drawingSetUuid() == s->drawingSetUuid()) list << KisSpriteLayerSP(other);
    });
    return list;
}

void SpriteDock::refreshInstances()
{
    KisSpriteLayerSP s = sprite();
    const int t = currentTime();
    m_instances->clear();
    const QList<KisSpriteLayerSP> all = instances();
    for (const KisSpriteLayerSP &inst : all) {
        const int d = inst->drawingAt(t);
        const QImage thumb = d >= 0 ? inst->drawingThumbnail(d, 64) : QImage();
        const KisSpriteLayer::Pose p = inst->poseAt(t);
        QString text = inst->name();
        if (p.scaleX < 0) text += QStringLiteral("  ⇆");
        if (p.scaleY < 0) text += QStringLiteral("  ⇅");
        QListWidgetItem *it = new QListWidgetItem(thumb.isNull() ? placeholderIcon(d == KisSpriteLayer::NoDrawing)
                                                                  : QIcon(QPixmap::fromImage(thumb)),
                                                  text, m_instances);
        it->setData(Qt::UserRole, inst->uuid().toString());
        if (inst == s) m_instances->setCurrentItem(it);
    }
    m_removeInstance->setEnabled(all.size() > 1);
}

void SpriteDock::activate(KisNodeSP node)
{
    if (!node || !m_canvas) return;
    m_canvas->viewManager()->nodeManager()->slotNonUiActivatedNode(node);
}

void SpriteDock::addInstance()
{
    KisSpriteLayerSP s = sprite();
    KisImageSP img = image();
    KisNodeSP set = s ? s->drawingSet() : KisNodeSP();
    if (!s || !img) return;

    // already in an instance group? (a group holding only sprites of this set)
    KisNodeSP parent = s->parent();
    bool inGroup = parent && parent != img->root() && qobject_cast<KisGroupLayer *>(parent.data());
    for (KisNodeSP child = parent ? parent->firstChild() : KisNodeSP(); inGroup && child; child = child->nextSibling()) {
        KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(child.data());
        inGroup = sp && sp->drawingSetUuid() == s->drawingSetUuid();
    }

    KisSpriteLayerSP copy = qobject_cast<KisSpriteLayer *>(s->clone().data());
    // "Mouth sprite" -> "Mouth sprite 2", "... 3": the first free number
    QString base = s->name();
    base.remove(QRegularExpression(QStringLiteral("\\s+\\d+$")));
    int n = 2;
    while (KisLayerUtils::findNodeByName(img->root(), QStringLiteral("%1 %2").arg(base).arg(n))) ++n;
    copy->setName(QStringLiteral("%1 %2").arg(base).arg(n));

    KisProcessingApplicator ap(img, nullptr, KisProcessingApplicator::NONE, KisImageSignalVector(),
                               kundo2_i18n("Add Sprite Instance"));
    if (inGroup) {
        ap.applyCommand(new KisImageLayerAddCommand(img, copy, parent, KisNodeSP(s)), KisStrokeJobData::SEQUENTIAL);
    } else {
        KisGroupLayerSP group = new KisGroupLayer(img, i18n("%1 instances", set ? set->name() : s->name()),
                                                  OPACITY_OPAQUE_U8);
        group->setCollapsed(true);          // the docker manages the instances
        ap.applyCommand(new KisImageLayerAddCommand(img, group, parent, KisNodeSP(s)), KisStrokeJobData::SEQUENTIAL);
        ap.applyCommand(new KisImageLayerMoveCommand(img, s, group, KisNodeSP()), KisStrokeJobData::SEQUENTIAL);
        ap.applyCommand(new KisImageLayerAddCommand(img, copy, group, KisNodeSP(s)), KisStrokeJobData::SEQUENTIAL);
    }
    ap.end();
    img->waitForDone();
    activate(copy);
    scheduleRefresh(true);
}

void SpriteDock::removeInstance()
{
    KisSpriteLayerSP s = sprite();
    KisImageSP img = image();
    const QList<KisSpriteLayerSP> all = instances();
    if (!s || !img || all.size() < 2) return;
    KisSpriteLayerSP next = all.first() == s ? all.at(1) : all.first();
    KisProcessingApplicator ap(img, nullptr, KisProcessingApplicator::NONE, KisImageSignalVector(),
                               kundo2_i18n("Remove Sprite Instance"));
    ap.applyCommand(new KisImageLayerRemoveCommand(img, s), KisStrokeJobData::SEQUENTIAL);
    ap.end();
    img->waitForDone();
    activate(next);
    scheduleRefresh(true);
}

// ---- plugin --------------------------------------------------------------

class SpriteDockFactory : public KoDockFactoryBase
{
public:
    QString id() const override { return QStringLiteral("SpriteDocker"); }
    QDockWidget *createDockWidget() override
    {
        SpriteDock *dock = new SpriteDock();
        dock->setObjectName(id());
        return dock;
    }
    DockPosition defaultDockPosition() const override { return DockRight; }
};

class SpriteDockerPlugin : public QObject
{
    Q_OBJECT
public:
    SpriteDockerPlugin(QObject *parent, const QVariantList &)
        : QObject(parent)
    {
        KoDockRegistry::instance()->add(new SpriteDockFactory());
    }
};

K_PLUGIN_FACTORY_WITH_JSON(SpriteDockerPluginFactory, "krita_spritedocker.json", registerPlugin<SpriteDockerPlugin>();)

#include "SpriteDocker.moc"
