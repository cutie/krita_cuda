/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "GpuPreviewDock.h"

#include <QComboBox>
#include <QHBoxLayout>
#include <QPainter>
#include <QToolButton>
#include <QVBoxLayout>

#include <KConfigGroup>
#include <KSharedConfig>
#include <klocalizedstring.h>

#include <KisViewManager.h>
#include <kis_action.h>
#include <kis_action_manager.h>
#include <kis_canvas2.h>
#include <kis_icon_utils.h>

// ---------------------------------------------------------------------------
// GpuPreviewHistogramBar
// ---------------------------------------------------------------------------

GpuPreviewHistogramBar::GpuPreviewHistogramBar(QWidget *parent)
    : QWidget(parent)
{
    setFixedHeight(36);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
}

void GpuPreviewHistogramBar::setData(const GpuPreviewHistogramData &data)
{
    m_data = data;
    if (isVisible()) {
        update();
    }
}

void GpuPreviewHistogramBar::paintEvent(QPaintEvent * /*event*/)
{
    QPainter p(this);
    p.fillRect(rect(), QColor(28, 28, 28));
    if (!m_data.valid || width() < 6 || height() < 4) {
        return;
    }

    constexpr int B = GpuPreviewHistogramData::Bins;
    const int gap = 3;
    const int segW = (width() - gap * 2) / 3;
    if (segW < 4) return;
    const int h = height();

    auto drawChannel = [&](int x0, const float *vals, auto colorFn) {
        p.fillRect(x0, 0, segW, h, QColor(36, 36, 36));
        for (int i = 0; i < B; ++i) {
            const int bx0 = x0 + (i * segW) / B;
            const int bx1 = x0 + ((i + 1) * segW) / B;
            const int bw = qMax(1, bx1 - bx0);
            const int bh = int(vals[i] * (h - 2));
            if (bh > 0) {
                p.fillRect(bx0, h - bh, bw, bh, colorFn(i));
            }
        }
    };

    // Value (greyscale ramp)
    drawChannel(0, m_data.v, [](int i) {
        const int g = 60 + (i * 195) / (B - 1);
        return QColor(g, g, g);
    });
    // Saturation (muted -> bright teal)
    drawChannel(segW + gap, m_data.s, [](int i) {
        return QColor::fromHsv(195, (i * 255) / (B - 1), 220);
    });
    // Hue (full rainbow)
    drawChannel((segW + gap) * 2, m_data.h, [](int i) {
        return QColor::fromHsv((i * 360) / B, 220, 230);
    });
}

// ---------------------------------------------------------------------------
// GpuPreviewDock
// ---------------------------------------------------------------------------

namespace {
QVector<GpuPreviewDock *> &allPreviewDocks()
{
    static QVector<GpuPreviewDock *> s_docks;
    return s_docks;
}
} // namespace

GpuPreviewDock::GpuPreviewDock(int slot)
    : QDockWidget(slot == 1 ? i18n("Preview") : i18n("Preview %1", slot))
    , m_slot(slot)
{
    allPreviewDocks().append(this);
    setObjectName(slot == 1
                      ? QStringLiteral("GpuPreviewDocker")
                      : QStringLiteral("GpuPreviewDocker%1").arg(slot));

    QWidget *root = new QWidget(this);
    QVBoxLayout *vbox = new QVBoxLayout(root);
    vbox->setContentsMargins(2, 2, 2, 2);
    vbox->setSpacing(2);

    m_glWidget = new GpuPreviewGLWidget(root, slot);
    vbox->addWidget(m_glWidget, 1);

    m_histBar = new GpuPreviewHistogramBar(root);
    m_histBar->setVisible(false);
    vbox->addWidget(m_histBar, 0);

    QHBoxLayout *controls = new QHBoxLayout();
    controls->setContentsMargins(0, 0, 0, 0);
    controls->setSpacing(2);

    m_filterCombo = new QComboBox(root);
    m_filterCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_filterCombo->setMinimumContentsLength(6);
    for (int i = 0; i < int(GpuPreviewFilter::Count); ++i) {
        const auto f = static_cast<GpuPreviewFilter>(i);
        m_filterCombo->addItem(GpuPreviewGLWidget::filterName(f), i);
    }
    controls->addWidget(m_filterCombo, 1);

    m_rotBtn = new QToolButton(root);
    m_rotBtn->setText(QStringLiteral("0°"));
    m_rotBtn->setToolTip(i18n("Rotate preview 90° clockwise (or middle-click preview)"));
    controls->addWidget(m_rotBtn);

    m_flipBtn = new QToolButton(root);
    m_flipBtn->setText(i18n("Flip"));
    m_flipBtn->setCheckable(true);
    m_flipBtn->setToolTip(i18n("Mirror preview horizontally"));
    controls->addWidget(m_flipBtn);

    m_lockBtn = new QToolButton(root);
    m_lockBtn->setIcon(KisIconUtils::loadIcon(QStringLiteral("object-unlocked")));
    m_lockBtn->setIconSize(QSize(16, 16));
    m_lockBtn->setCheckable(true);
    m_lockBtn->setToolTip(i18n("Lock preview region per document (or right-click preview)"));
    m_lockBtn->setStyleSheet(QStringLiteral(
        "QToolButton { padding: 2px 4px; border: 1px solid transparent; border-radius: 3px; }"
        "QToolButton:checked { background-color: #d9822b; border: 1px solid #f5c06b; }"));
    controls->addWidget(m_lockBtn);

    m_playBtn = new QToolButton(root);
    m_playBtn->setIcon(KisIconUtils::loadIcon(QStringLiteral("animation_play")));
    m_playBtn->setIconSize(QSize(16, 16));
    m_playBtn->setCheckable(true);
    m_playBtn->setVisible(false);
    m_playBtn->setToolTip(i18n("Play/stop animation preview (or click preview)"));
    m_playBtn->setStyleSheet(QStringLiteral(
        "QToolButton { padding: 2px 4px; border: 1px solid transparent; border-radius: 3px; }"
        "QToolButton:checked { background-color: #3a8f4a; border: 1px solid #6bd67f; }"));
    controls->addWidget(m_playBtn);

    m_histBtn = new QToolButton(root);
    m_histBtn->setText(i18n("Hist"));
    m_histBtn->setCheckable(true);
    m_histBtn->setToolTip(i18n("Show V / S / H histogram bar"));
    controls->addWidget(m_histBtn);

    vbox->addLayout(controls, 0);
    setWidget(root);

    connect(m_filterCombo, SIGNAL(currentIndexChanged(int)),
            this, SLOT(slotFilterIndexChanged(int)));
    connect(m_rotBtn, &QToolButton::clicked,
            m_glWidget, &GpuPreviewGLWidget::rotateClockwise);
    connect(m_flipBtn, &QToolButton::toggled,
            m_glWidget, &GpuPreviewGLWidget::setFlipOverride);
    connect(m_lockBtn, &QToolButton::toggled,
            m_glWidget, &GpuPreviewGLWidget::setLocked);
    connect(m_playBtn, &QToolButton::toggled,
            m_glWidget, &GpuPreviewGLWidget::setAnimationPlaying);
    connect(m_histBtn, &QToolButton::toggled,
            this, &GpuPreviewDock::slotHistogramToggled);

    connect(m_glWidget, &GpuPreviewGLWidget::rotationChanged,
            this, &GpuPreviewDock::slotRotationChanged);
    connect(m_glWidget, &GpuPreviewGLWidget::lockChanged,
            this, &GpuPreviewDock::slotLockChanged);
    connect(m_glWidget, &GpuPreviewGLWidget::flipChanged,
            this, &GpuPreviewDock::slotFlipChanged);
    connect(m_glWidget, &GpuPreviewGLWidget::playingChanged,
            this, &GpuPreviewDock::slotPlayingChanged);
    connect(m_glWidget, &GpuPreviewGLWidget::playableChanged,
            this, &GpuPreviewDock::slotPlayableChanged);
    connect(m_glWidget, &GpuPreviewGLWidget::histogramUpdated,
            m_histBar, &GpuPreviewHistogramBar::setData);

    loadSettings();
    setEnabled(false);
}

GpuPreviewDock::~GpuPreviewDock()
{
    allPreviewDocks().removeAll(this);
    saveSettings();
}

void GpuPreviewDock::loadSettings()
{
    const QString group = m_slot == 1
                              ? QStringLiteral("gpupreview")
                              : QStringLiteral("gpupreview%1").arg(m_slot);
    KConfigGroup cfg = KSharedConfig::openConfig()->group(group);
    const QString lastFilter = cfg.readEntry(QStringLiteral("lastFilter"), QStringLiteral("Normal"));
    const auto f = GpuPreviewGLWidget::filterFromName(lastFilter);
    m_filterCombo->setCurrentIndex(int(f));
    m_glWidget->setFilter(f);

    const bool hist = cfg.readEntry(QStringLiteral("histogramVisible"), false);
    m_histBtn->setChecked(hist);
    m_histBar->setVisible(hist);
    m_glWidget->setHistogramEnabled(hist);
}

void GpuPreviewDock::saveSettings()
{
    const QString group = m_slot == 1
                              ? QStringLiteral("gpupreview")
                              : QStringLiteral("gpupreview%1").arg(m_slot);
    KConfigGroup cfg = KSharedConfig::openConfig()->group(group);
    cfg.writeEntry(QStringLiteral("lastFilter"), GpuPreviewGLWidget::filterName(m_glWidget->filter()));
    cfg.writeEntry(QStringLiteral("histogramVisible"), m_glWidget->histogramEnabled());
}

void GpuPreviewDock::setViewManager(KisViewManager *viewManager)
{
    m_actionConnections.clear();
    if (m_slot != 1 || !viewManager || !viewManager->actionManager()) {
        return;
    }

    KisActionManager *am = viewManager->actionManager();

    auto bind = [&](const QString &name, auto slot) {
        KisAction *a = am->actionByName(name);
        if (!a) {
            a = am->createAction(name);
        }
        if (a) {
            m_actionConnections.addConnection(a, &KisAction::triggered, this, slot);
        }
    };

    bind(QStringLiteral("preview_refresh"), &GpuPreviewDock::slotTogglePlayAll);
    bind(QStringLiteral("preview_flip"), &GpuPreviewDock::slotFlip);
    bind(QStringLiteral("preview_next_filter"), &GpuPreviewDock::slotNextFilter);
    bind(QStringLiteral("preview_prev_filter"), &GpuPreviewDock::slotPrevFilter);
    bind(QStringLiteral("preview_lock"), &GpuPreviewDock::slotLock);
}

void GpuPreviewDock::setCanvas(KoCanvasBase *canvas)
{
    KisCanvas2 *c = dynamic_cast<KisCanvas2 *>(canvas);
    if (m_canvas == c) {
        return;
    }
    m_canvas = c;
    setEnabled(m_canvas != nullptr);
    m_glWidget->setCanvas(m_canvas);
}

void GpuPreviewDock::unsetCanvas()
{
    m_canvas = nullptr;
    setEnabled(false);
    m_glWidget->setCanvas(nullptr);
}

void GpuPreviewDock::slotFilterIndexChanged(int index)
{
    if (index < 0 || index >= int(GpuPreviewFilter::Count)) return;
    m_glWidget->setFilter(static_cast<GpuPreviewFilter>(index));
    saveSettings();
}

void GpuPreviewDock::slotNextFilter()
{
    const int n = m_filterCombo->count();
    if (n <= 0) return;
    m_filterCombo->setCurrentIndex((m_filterCombo->currentIndex() + 1) % n);
}

void GpuPreviewDock::slotPrevFilter()
{
    const int n = m_filterCombo->count();
    if (n <= 0) return;
    m_filterCombo->setCurrentIndex((m_filterCombo->currentIndex() - 1 + n) % n);
}

void GpuPreviewDock::slotRefresh()
{
    m_glWidget->requestRefresh();
}

void GpuPreviewDock::slotFlip()
{
    m_glWidget->toggleFlipOverride();
}

void GpuPreviewDock::slotLock()
{
    m_glWidget->toggleLock();
}

void GpuPreviewDock::slotRotationChanged(int steps)
{
    m_rotBtn->setText(QStringLiteral("%1°").arg(steps * 90));
}

void GpuPreviewDock::slotLockChanged(bool locked)
{
    if (m_lockBtn->isChecked() != locked) {
        m_lockBtn->setChecked(locked);
    }
    m_lockBtn->setIcon(KisIconUtils::loadIcon(
        locked ? QStringLiteral("object-locked") : QStringLiteral("object-unlocked")));
}

void GpuPreviewDock::slotFlipChanged(bool flipped)
{
    if (m_flipBtn->isChecked() != flipped) {
        m_flipBtn->setChecked(flipped);
    }
}

void GpuPreviewDock::slotHistogramToggled(bool checked)
{
    m_histBar->setVisible(checked);
    m_glWidget->setHistogramEnabled(checked);
    saveSettings();
}

void GpuPreviewDock::slotPlayingChanged(bool playing)
{
    if (m_playBtn->isChecked() != playing) {
        m_playBtn->blockSignals(true);
        m_playBtn->setChecked(playing);
        m_playBtn->blockSignals(false);
    }
    m_playBtn->setIcon(KisIconUtils::loadIcon(
        playing ? QStringLiteral("animation_stop") : QStringLiteral("animation_play")));
    if (playing) {
        m_playBtn->setVisible(true);
    } else {
        m_playBtn->setVisible(m_glWidget->canPlayAnimation());
    }
}

void GpuPreviewDock::slotPlayableChanged(bool playable)
{
    m_playBtn->setVisible(playable || m_glWidget->isAnimationPlaying());
}

void GpuPreviewDock::slotTogglePlayAll()
{
    bool anyPlaying = false;
    for (GpuPreviewDock *d : allPreviewDocks()) {
        if (d && d->m_glWidget && d->m_glWidget->isAnimationPlaying()) {
            anyPlaying = true;
            break;
        }
    }
    const bool target = !anyPlaying;
    for (GpuPreviewDock *d : allPreviewDocks()) {
        if (!d || !d->m_glWidget) continue;
        if (target) {
            if (d->isVisible() && d->m_glWidget->canPlayAnimation()) {
                d->m_glWidget->setAnimationPlaying(true);
            }
        } else {
            d->m_glWidget->setAnimationPlaying(false);
        }
    }
}
