/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "GpuPreviewDock.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QPainter>
#include <QPushButton>
#include <QScreen>
#include <QSlider>
#include <QToolButton>
#include <QVBoxLayout>
#include <cmath>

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
// GpuPreviewSettingsPopup (gear popover: multi-view grid, wavelet blur, options)
// ---------------------------------------------------------------------------

class GpuPreviewSettingsPopup : public QFrame
{
public:
    GpuPreviewSettingsPopup(GpuPreviewGLWidget *glWidget,
                            std::function<void()> onSettingsChanged,
                            QWidget *parent = nullptr)
        : QFrame(parent, Qt::Popup | Qt::FramelessWindowHint)
        , m_gl(glWidget)
        , m_onChanged(std::move(onSettingsChanged))
    {
        setObjectName(QStringLiteral("gpuPreviewSettingsPopup"));
        setFixedWidth(440);
        setStyleSheet(QStringLiteral(
            "#gpuPreviewSettingsPopup { background: #1c1c1f; border: 1px solid #3f3f46; border-radius: 10px; color: #e4e4e7; }"
            "QLabel { color: #e4e4e7; font-size: 13px; }"
            "QLabel#secLbl { color: #a1a1aa; font-size: 11px; font-weight: 700; text-transform: uppercase; }"
            "QPushButton { background: #27272a; border: 1px solid #3f3f46; border-radius: 5px; padding: 5px 8px; color: #e4e4e7; font-size: 13px; }"
            "QPushButton:hover { background: #3f3f46; }"
            "QPushButton:checked { background: #0891b2; border-color: #22d3ee; color: #ffffff; font-weight: 600; }"
            "QComboBox { background: #27272a; border: 1px solid #3f3f46; border-radius: 5px; padding: 4px 7px; color: #e4e4e7; font-size: 13px; }"
            "QCheckBox { color: #e4e4e7; font-size: 13px; spacing: 8px; }"
        ));

        auto *root = new QVBoxLayout(this);
        root->setContentsMargins(14, 12, 14, 14);
        root->setSpacing(10);

        // --- Multi-View Layout ---
        auto *layoutLbl = new QLabel(i18n("Multi-View Layout"), this);
        layoutLbl->setObjectName(QStringLiteral("secLbl"));
        root->addWidget(layoutLbl);

        struct LayoutDef { GpuPreviewGridLayout id; const char *label; };
        static constexpr LayoutDef kLayouts[] = {
            { GpuPreviewGridLayout::Single,  "1×1" },
            { GpuPreviewGridLayout::Cols2x1, "2×1" },
            { GpuPreviewGridLayout::Cols1x2, "1×2" },
            { GpuPreviewGridLayout::Cols2x2, "2×2" },
            { GpuPreviewGridLayout::Cols3x2, "3×2" },
            { GpuPreviewGridLayout::Cols3x3, "3×3" },
        };
        auto *layoutRow = new QHBoxLayout();
        layoutRow->setSpacing(4);
        for (const auto &ld : kLayouts) {
            auto *btn = new QPushButton(QString::fromUtf8(ld.label), this);
            btn->setCheckable(true);
            connect(btn, &QPushButton::clicked, this, [this, id = ld.id]() {
                m_gl->setGridLayout(id);
                syncFromWidget();
                if (m_onChanged) m_onChanged();
            });
            m_layoutBtns.append({ld.id, btn});
            layoutRow->addWidget(btn, 1);
        }
        root->addLayout(layoutRow);

        // --- Pane Slot Dropdowns ---
        m_panesContainer = new QWidget(this);
        auto *panesGrid = new QGridLayout(m_panesContainer);
        panesGrid->setContentsMargins(0, 0, 0, 0);
        panesGrid->setHorizontalSpacing(6);
        panesGrid->setVerticalSpacing(4);
        for (int i = 0; i < GpuPreviewGLWidget::MaxPanes; ++i) {
            auto *cell = new QWidget(m_panesContainer);
            auto *cellLay = new QHBoxLayout(cell);
            cellLay->setContentsMargins(0, 0, 0, 0);
            cellLay->setSpacing(4);

            auto *lbl = new QLabel(QString::number(i + 1) + QLatin1Char(':'), cell);
            lbl->setFixedWidth(20);
            auto *combo = new QComboBox(cell);
            combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
            combo->setMinimumContentsLength(8);
            for (int f = 0; f < int(GpuPreviewFilter::Count); ++f) {
                combo->addItem(GpuPreviewGLWidget::filterName(static_cast<GpuPreviewFilter>(f)), f);
            }
            connect(combo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this, i](int idx) {
                if (m_syncing || idx < 0 || idx >= int(GpuPreviewFilter::Count)) return;
                m_gl->setPaneFilter(i, static_cast<GpuPreviewFilter>(idx));
                if (m_onChanged) m_onChanged();
            });

            cellLay->addWidget(lbl);
            cellLay->addWidget(combo, 1);
            panesGrid->addWidget(cell, i / 2, i % 2);
            m_paneCells.append(cell);
            m_paneCombos.append(combo);
        }
        root->addWidget(m_panesContainer);

        // --- Wavelet Blur Scale ---
        auto *blurHead = new QHBoxLayout();
        auto *blurLbl = new QLabel(i18n("Wavelet Blur"), this);
        blurLbl->setObjectName(QStringLiteral("secLbl"));
        m_blurValLbl = new QLabel(QStringLiteral("1.00×"), this);
        m_blurValLbl->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        blurHead->addWidget(blurLbl);
        blurHead->addStretch();
        blurHead->addWidget(m_blurValLbl);
        root->addLayout(blurHead);

        // Logarithmic mapping: slider 0..200 -> 0.25 * (12.0)^(t) = 0.25 .. 3.00
        m_blurSlider = new QSlider(Qt::Horizontal, this);
        m_blurSlider->setRange(0, 200);
        connect(m_blurSlider, &QSlider::valueChanged, this, [this](int val) {
            if (m_syncing) return;
            const float scale = sliderToScale(val);
            m_blurValLbl->setText(QStringLiteral("%1×").arg(scale, 0, 'f', 2));
            m_gl->setWaveletBlurScale(scale);
            if (m_onChanged) m_onChanged();
        });
        root->addWidget(m_blurSlider);

        auto *presetRow = new QHBoxLayout();
        presetRow->setSpacing(4);
        for (float p : {0.5f, 1.0f, 1.5f, 2.0f, 2.5f}) {
            auto *pbtn = new QPushButton(QStringLiteral("%1×").arg(p, 0, 'f', 1), this);
            connect(pbtn, &QPushButton::clicked, this, [this, p]() {
                m_gl->setWaveletBlurScale(p);
                syncFromWidget();
                if (m_onChanged) m_onChanged();
            });
            presetRow->addWidget(pbtn, 1);
        }
        root->addLayout(presetRow);

        // --- View Toggles ---
        auto *optLbl = new QLabel(i18n("Options"), this);
        optLbl->setObjectName(QStringLiteral("secLbl"));
        root->addWidget(optLbl);

        auto *optRow = new QHBoxLayout();
        m_cropCb = new QCheckBox(i18n("Respect [crop] layer"), this);
        connect(m_cropCb, &QCheckBox::toggled, this, [this](bool on) {
            if (m_syncing) return;
            m_gl->setRespectCrop(on);
            if (m_onChanged) m_onChanged();
        });
        m_greyCb = new QCheckBox(i18n("Greyscale"), this);
        connect(m_greyCb, &QCheckBox::toggled, this, [this](bool on) {
            if (m_syncing) return;
            m_gl->setGreyscale(on);
            if (m_onChanged) m_onChanged();
        });
        optRow->addWidget(m_cropCb);
        optRow->addStretch();
        optRow->addWidget(m_greyCb);
        root->addLayout(optRow);
    }

    void showAbove(QWidget *anchor)
    {
        m_anchor = anchor;
        syncFromWidget();
        positionOnAnchorScreen();
        show();
        raise();
    }

protected:
    void keyPressEvent(QKeyEvent *event) override
    {
        if (event->key() == Qt::Key_Escape) {
            hide();
            event->accept();
            return;
        }
        QFrame::keyPressEvent(event);
    }

private:
    QScreen *anchorScreen() const
    {
        if (m_anchor) {
            if (QWidget *win = m_anchor->window()) {
                if (QScreen *s = win->screen()) return s;
            }
            if (QScreen *s = QApplication::screenAt(m_anchor->mapToGlobal(m_anchor->rect().center()))) {
                return s;
            }
        }
        return QApplication::primaryScreen();
    }

    void positionOnAnchorScreen()
    {
        if (!m_anchor) return;
        ensurePolished();
        if (layout()) layout()->activate();
        adjustSize();
        const QSize sz(qMax(width(), sizeHint().width()), qMax(height(), sizeHint().height()));
        resize(sz);

        const QPoint anchorTopLeft = m_anchor->mapToGlobal(QPoint(0, 0));
        const QPoint anchorBottomLeft = m_anchor->mapToGlobal(QPoint(0, m_anchor->height()));
        QPoint pt(anchorTopLeft.x() + m_anchor->width() - sz.width(),
                  anchorTopLeft.y() - sz.height() - 6);

        if (QScreen *scr = anchorScreen()) {
            const QRect g = scr->availableGeometry();
            const int margin = 8;
            // If placing above overflows the top of this monitor, place below instead
            if (pt.y() < g.top() + margin) {
                pt.setY(anchorBottomLeft.y() + 6);
            }
            const int maxX = qMax(g.left() + margin, g.right() - sz.width() - margin);
            const int maxY = qMax(g.top() + margin, g.bottom() - sz.height() - margin);
            pt.setX(qBound(g.left() + margin, pt.x(), maxX));
            pt.setY(qBound(g.top() + margin, pt.y(), maxY));
        }
        move(pt);
    }

    static float sliderToScale(int val)
    {
        const double t = double(qBound(0, val, 200)) / 200.0;
        return float(0.25 * std::pow(12.0, t));
    }

    static int scaleToSlider(float scale)
    {
        const double clamped = qBound(0.25, double(scale), 3.0);
        const double t = std::log(clamped / 0.25) / std::log(12.0);
        return qBound(0, int(std::round(t * 200.0)), 200);
    }

    void syncFromWidget()
    {
        m_syncing = true;
        const GpuPreviewGridLayout layout = m_gl->gridLayout();
        for (const auto &pair : m_layoutBtns) {
            pair.second->setChecked(pair.first == layout);
        }

        int cols = 1, rows = 1;
        GpuPreviewGLWidget::gridDimensions(layout, cols, rows);
        const int paneCount = cols * rows;
        const bool showPanes = (layout != GpuPreviewGridLayout::Single);
        m_panesContainer->setVisible(showPanes);
        for (int i = 0; i < m_paneCells.size(); ++i) {
            m_paneCells[i]->setVisible(showPanes && i < paneCount);
            m_paneCombos[i]->setCurrentIndex(int(m_gl->paneFilter(i)));
        }

        const float blur = m_gl->waveletBlurScale();
        m_blurSlider->setValue(scaleToSlider(blur));
        m_blurValLbl->setText(QStringLiteral("%1×").arg(blur, 0, 'f', 2));
        m_cropCb->setChecked(m_gl->respectCrop());
        m_greyCb->setChecked(m_gl->greyscale());
        m_syncing = false;
        if (isVisible()) {
            positionOnAnchorScreen();
        } else {
            adjustSize();
        }
    }

    GpuPreviewGLWidget *m_gl = nullptr;
    QPointer<QWidget> m_anchor;
    std::function<void()> m_onChanged;
    bool m_syncing = false;

    QVector<QPair<GpuPreviewGridLayout, QPushButton *>> m_layoutBtns;
    QWidget *m_panesContainer = nullptr;
    QVector<QWidget *> m_paneCells;
    QVector<QComboBox *> m_paneCombos;
    QSlider *m_blurSlider = nullptr;
    QLabel *m_blurValLbl = nullptr;
    QCheckBox *m_cropCb = nullptr;
    QCheckBox *m_greyCb = nullptr;
};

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

    m_gearBtn = new QToolButton(root);
    m_gearBtn->setText(QStringLiteral("⚙"));
    m_gearBtn->setToolTip(i18n("Preview settings: multi-view grid, wavelet blur, crop & greyscale"));
    controls->addWidget(m_gearBtn);

    m_settingsPopup = new GpuPreviewSettingsPopup(m_glWidget, [this]() {
        updateGearButtonStyle();
        saveSettings();
    });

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
    connect(m_gearBtn, &QToolButton::clicked,
            this, &GpuPreviewDock::slotShowSettings);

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
    delete m_settingsPopup;
    m_settingsPopup = nullptr;
}

void GpuPreviewDock::loadSettings()
{
    const QString group = m_slot == 1
                              ? QStringLiteral("gpupreview")
                              : QStringLiteral("gpupreview%1").arg(m_slot);
    KConfigGroup cfg = KSharedConfig::openConfig()->group(group);
    const QString lastFilter = cfg.readEntry(QStringLiteral("lastFilter"), QStringLiteral("Normal"));
    const auto f = GpuPreviewGLWidget::filterFromName(lastFilter);
    m_filterCombo->blockSignals(true);
    m_filterCombo->setCurrentIndex(int(f));
    m_filterCombo->blockSignals(false);
    m_glWidget->setFilter(f);

    const int layoutIdx = qBound(0, cfg.readEntry(QStringLiteral("gridLayout"), 0), int(GpuPreviewGridLayout::Cols3x3));
    m_glWidget->setGridLayout(static_cast<GpuPreviewGridLayout>(layoutIdx));
    for (int i = 0; i < GpuPreviewGLWidget::MaxPanes; ++i) {
        const QString key = QStringLiteral("paneMode%1").arg(i);
        if (cfg.hasKey(key)) {
            m_glWidget->setPaneFilter(i, GpuPreviewGLWidget::filterFromName(cfg.readEntry(key, QString())));
        }
    }
    m_glWidget->setWaveletBlurScale(float(cfg.readEntry(QStringLiteral("waveletBlurScale"), 1.0)));
    m_glWidget->setRespectCrop(cfg.readEntry(QStringLiteral("respectCrop"), true));
    m_glWidget->setGreyscale(cfg.readEntry(QStringLiteral("greyscale"), false));

    const bool hist = cfg.readEntry(QStringLiteral("histogramVisible"), false);
    m_histBtn->setChecked(hist);
    m_histBar->setVisible(hist);
    m_glWidget->setHistogramEnabled(hist);
    updateGearButtonStyle();
}

void GpuPreviewDock::saveSettings()
{
    const QString group = m_slot == 1
                              ? QStringLiteral("gpupreview")
                              : QStringLiteral("gpupreview%1").arg(m_slot);
    KConfigGroup cfg = KSharedConfig::openConfig()->group(group);
    cfg.writeEntry(QStringLiteral("lastFilter"), GpuPreviewGLWidget::filterName(m_glWidget->filter()));
    cfg.writeEntry(QStringLiteral("gridLayout"), int(m_glWidget->gridLayout()));
    for (int i = 0; i < GpuPreviewGLWidget::MaxPanes; ++i) {
        cfg.writeEntry(QStringLiteral("paneMode%1").arg(i),
                       GpuPreviewGLWidget::filterName(m_glWidget->paneFilter(i)));
    }
    cfg.writeEntry(QStringLiteral("waveletBlurScale"), double(m_glWidget->waveletBlurScale()));
    cfg.writeEntry(QStringLiteral("respectCrop"), m_glWidget->respectCrop());
    cfg.writeEntry(QStringLiteral("greyscale"), m_glWidget->greyscale());
    cfg.writeEntry(QStringLiteral("histogramVisible"), m_glWidget->histogramEnabled());
}

void GpuPreviewDock::updateGearButtonStyle()
{
    if (!m_gearBtn || !m_glWidget) return;
    const bool multi = m_glWidget->gridLayout() != GpuPreviewGridLayout::Single;
    m_gearBtn->setStyleSheet(multi
        ? QStringLiteral("QToolButton { padding: 2px 5px; background-color: #0891b2; border: 1px solid #22d3ee; border-radius: 3px; color: #ffffff; }")
        : QStringLiteral("QToolButton { padding: 2px 5px; border: 1px solid transparent; border-radius: 3px; }"));
}

void GpuPreviewDock::slotShowSettings()
{
    if (!m_settingsPopup || !m_gearBtn) return;
    if (m_settingsPopup->isVisible()) {
        m_settingsPopup->hide();
    } else {
        m_settingsPopup->showAbove(m_gearBtn);
    }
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
    updateGearButtonStyle();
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
