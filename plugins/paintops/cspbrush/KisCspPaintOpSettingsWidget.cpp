/*
 * SPDX-FileCopyrightText: 2026 Krita Contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "KisCspPaintOpSettingsWidget.h"
#include "KisCspBrushOptionData.h"
#include "KisCspDynamicsButton.h"
#include "KisCspPaintOpSettings.h"

#include <KisGlobalResourcesInterface.h>
#include <KisResourceItemChooser.h>
#include <KisResourceTypes.h>
#include <KoCompositeOpRegistry.h>
#include <KoPattern.h>
#include <kis_brush.h>
#include <kis_imagepipe_brush.h>
#include <kis_paintop_option.h>
#include <kis_slider_spin_box.h>

#include <QButtonGroup>
#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPushButton>
#include <QToolButton>
#include <QVBoxLayout>
#include <QtMath>

#include <klocalizedstring.h>

namespace {

QWidget *makeSliderWithDynamics(KisDoubleSliderSpinBox *slider, KisCspDynamicsButton *dynBtn, QWidget *parent)
{
    QWidget *row = new QWidget(parent);
    QHBoxLayout *hl = new QHBoxLayout(row);
    hl->setContentsMargins(0, 0, 0, 0);
    hl->setSpacing(4);
    hl->addWidget(slider, 1);
    hl->addWidget(dynBtn);
    return row;
}

KisDoubleSliderSpinBox *makeDoubleSlider(double minV, double maxV, int decimals, const QString &suffix, QWidget *parent)
{
    KisDoubleSliderSpinBox *s = new KisDoubleSliderSpinBox(parent);
    s->setRange(minV, maxV, decimals);
    if (!suffix.isEmpty()) {
        s->setSuffix(suffix);
    }
    return s;
}

QFrame *makeSectionDivider(QWidget *parent)
{
    QFrame *f = new QFrame(parent);
    f->setFrameShape(QFrame::HLine);
    f->setFrameShadow(QFrame::Sunken);
    return f;
}

QLabel *makeSectionHeader(const QString &text, QWidget *parent)
{
    QLabel *lbl = new QLabel(QStringLiteral("<b>%1</b>").arg(text), parent);
    return lbl;
}

// Custom CSP-style icon button (used for Anti-aliasing, Hardness 5-dots, Gap 4-icons)
class CspVisualIconButton : public QToolButton
{
public:
    enum Kind {
        AntiAlias,
        HardnessDot,
        GapSpacing
    };

    CspVisualIconButton(Kind kind, int level, const QString &tip, QWidget *parent = nullptr)
        : QToolButton(parent)
        , m_kind(kind)
        , m_level(level)
    {
        setCheckable(true);
        setFixedSize(34, 26);
        setToolTip(tip);
        setCursor(Qt::PointingHandCursor);
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);

        const QRectF r = QRectF(rect()).adjusted(1.0, 1.0, -1.0, -1.0);
        const bool chk = isChecked();
        const bool hov = underMouse() && isEnabled();

        if (chk) {
            p.setBrush(QColor(45, 122, 212));
            p.setPen(QPen(QColor(28, 92, 168), 1.2));
        } else {
            p.setBrush(hov ? palette().button().color().lighter(115) : palette().button().color());
            p.setPen(QPen(palette().mid().color(), 1.0));
        }
        p.drawRoundedRect(r, 3.0, 3.0);

        const QColor fg = chk ? QColor(255, 255, 255) : palette().buttonText().color();

        if (m_kind == AntiAlias) {
            // Draw CSP-style diagonal edge with 0..3 levels of smoothing
            const QRectF in = r.adjusted(7, 5, -7, -5);
            if (m_level == 0) {
                // Hard stair-stepped pixels (None)
                p.setPen(Qt::NoPen);
                p.setBrush(fg);
                for (int i = 0; i < 4; ++i) {
                    p.drawRect(QRectF(in.left() + i * 4.0, in.bottom() - (i + 1) * 3.5, 4.0, 3.5));
                }
            } else {
                // Smooth diagonal stroke with soft halo proportional to AA level
                for (int halo = m_level; halo >= 1; --halo) {
                    QColor hc = fg;
                    hc.setAlpha(45 + (m_level - halo) * 35);
                    p.setPen(QPen(hc, 2.0 + halo * 2.0, Qt::SolidLine, Qt::RoundCap));
                    p.drawLine(in.bottomLeft(), in.topRight());
                }
                p.setPen(QPen(fg, 2.2, Qt::SolidLine, Qt::RoundCap));
                p.drawLine(in.bottomLeft(), in.topRight());
            }
        } else if (m_kind == HardnessDot) {
            // CSP's iconic 5 hardness circles (0=softest feather -> 4=hardest crisp dot)
            const QPointF c = r.center();
            const qreal rad = 8.0;
            if (m_level >= 4) {
                p.setPen(Qt::NoPen);
                p.setBrush(fg);
                p.drawEllipse(c, rad, rad);
            } else {
                QRadialGradient grad(c, rad);
                const qreal innerStop = m_level * 0.22;
                QColor solid = fg;
                QColor clear = fg;
                clear.setAlpha(0);
                grad.setColorAt(0.0, solid);
                grad.setColorAt(innerStop, solid);
                grad.setColorAt(1.0, clear);
                p.setPen(Qt::NoPen);
                p.setBrush(grad);
                p.drawEllipse(c, rad, rad);
            }
        } else if (m_kind == GapSpacing) {
            // CSP's 4 gap icons: 0=Fixed (dot-line-dot), 1=Narrow (tight dots), 2=Normal, 3=Wide
            p.setPen(Qt::NoPen);
            p.setBrush(fg);
            const qreal cy = r.center().y();
            if (m_level == 3) {
                // Wide: 2 spaced dots
                p.drawEllipse(QPointF(r.left() + 9.0, cy), 3.3, 3.3);
                p.drawEllipse(QPointF(r.right() - 9.0, cy), 3.3, 3.3);
            } else if (m_level == 2) {
                // Normal: 3 evenly spaced dots
                for (int i = 0; i < 3; ++i) {
                    p.drawEllipse(QPointF(r.left() + 8.0 + i * 8.0, cy), 2.8, 2.8);
                }
            } else if (m_level == 1) {
                // Narrow: 5 overlapping dots
                for (int i = 0; i < 5; ++i) {
                    p.drawEllipse(QPointF(r.left() + 7.5 + i * 4.2, cy), 2.8, 2.8);
                }
            } else {
                // Fixed: two dots connected by a measurement bar
                p.setPen(QPen(fg, 1.3));
                p.drawLine(QPointF(r.left() + 8.0, cy), QPointF(r.right() - 8.0, cy));
                p.setPen(Qt::NoPen);
                p.drawEllipse(QPointF(r.left() + 8.0, cy), 2.8, 2.8);
                p.drawEllipse(QPointF(r.right() - 8.0, cy), 2.8, 2.8);
            }
        }
    }

private:
    Kind m_kind;
    int m_level;
};

// Live horizontal tip thumbnail strip (mirrors CSP's Brush Tip Material strip!)
class CspTipStripPreview : public QWidget
{
public:
    explicit CspTipStripPreview(QWidget *parent = nullptr)
        : QWidget(parent)
    {
        setFixedHeight(54);
        setMinimumWidth(180);
    }

    void setCirclePreview(double hardness)
    {
        m_isCircle = true;
        m_hardness = hardness;
        m_thumbs.clear();
        m_label = i18n("Circle tip");
        update();
    }

    void setMaterialPreview(const QString &filename, const QString &md5)
    {
        m_isCircle = false;
        m_thumbs.clear();
        m_label = filename.isEmpty() ? i18n("(Select a material tip below)") : filename;

        if (!filename.isEmpty() || !md5.isEmpty()) {
            KisBrushSP brush = KisGlobalResourcesInterface::instance()
                ->source<KisBrush>(ResourceType::Brushes)
                .bestMatch(md5, filename, QString());
            if (brush) {
                m_label = brush->name();
                KisImagePipeBrushSP pipe = brush.dynamicCast<KisImagePipeBrush>();
                if (pipe && !pipe->brushes().isEmpty()) {
                    const int maxShow = qMin(6, pipe->brushes().size());
                    for (int i = 0; i < maxShow; ++i) {
                        if (pipe->brushes()[i]) {
                            m_thumbs.append(pipe->brushes()[i]->brushTipImage());
                        }
                    }
                    if (pipe->brushes().size() > maxShow) {
                        m_label = i18n("%1 (%2 tips)", brush->name(), pipe->brushes().size());
                    }
                } else {
                    m_thumbs.append(brush->brushTipImage());
                }
            }
        }
        update();
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setRenderHint(QPainter::SmoothPixmapTransform, true);

        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        p.setBrush(palette().base());
        p.setPen(QPen(palette().mid().color(), 1.0));
        p.drawRoundedRect(r, 3.0, 3.0);

        if (m_isCircle) {
            const QRectF box(r.left() + 6, r.top() + 5, 44, 44);
            p.fillRect(box, QColor(245, 245, 245));
            p.setPen(QPen(QColor(180, 180, 180), 1.0));
            p.drawRect(box);

            const qreal rad = 16.0;
            QRadialGradient g(box.center(), rad);
            const qreal innerStop = qBound(0.0, m_hardness / 100.0, 0.99);
            g.setColorAt(0.0, Qt::black);
            g.setColorAt(innerStop, Qt::black);
            g.setColorAt(1.0, QColor(0, 0, 0, 0));
            p.setPen(Qt::NoPen);
            p.setBrush(g);
            p.drawEllipse(box.center(), rad, rad);

            p.setPen(palette().text().color());
            p.drawText(QRectF(box.right() + 10, r.top(), r.width() - box.width() - 20, r.height()),
                       Qt::AlignVCenter | Qt::AlignLeft, m_label);
            return;
        }

        if (m_thumbs.isEmpty()) {
            p.setPen(palette().color(QPalette::Disabled, QPalette::Text));
            p.drawText(r.adjusted(8, 0, -8, 0), Qt::AlignVCenter | Qt::AlignLeft, m_label);
            return;
        }

        qreal x = r.left() + 6.0;
        const qreal boxSz = 44.0;
        for (const QImage &img : m_thumbs) {
            if (x + boxSz > r.right() - 4.0) {
                break;
            }
            const QRectF box(x, r.top() + 5.0, boxSz, boxSz);
            p.fillRect(box, QColor(245, 245, 245));
            p.setPen(QPen(QColor(180, 180, 180), 1.0));
            p.drawRect(box);
            if (!img.isNull()) {
                QPixmap pm = QPixmap::fromImage(img.scaled(int(boxSz - 4), int(boxSz - 4),
                                                           Qt::KeepAspectRatio, Qt::SmoothTransformation));
                p.drawPixmap(int(box.center().x() - pm.width() / 2.0),
                             int(box.center().y() - pm.height() / 2.0), pm);
            }
            x += boxSz + 5.0;
        }
        if (x + 40.0 < r.right()) {
            p.setPen(palette().text().color());
            p.drawText(QRectF(x + 4.0, r.top(), r.right() - x - 10.0, r.height()),
                       Qt::AlignVCenter | Qt::AlignLeft,
                       fontMetrics().elidedText(m_label, Qt::ElideRight, int(r.right() - x - 12.0)));
        }
    }

private:
    bool m_isCircle = true;
    double m_hardness = 100.0;
    QVector<QImage> m_thumbs;
    QString m_label;
};

// Live Texture swatch preview (mirrors CSP's Texture thumbnail box!)
class CspTextureSwatchPreview : public QWidget
{
public:
    explicit CspTextureSwatchPreview(QWidget *parent = nullptr)
        : QWidget(parent)
    {
        setFixedHeight(52);
        setMinimumWidth(180);
    }

    void setTexture(const QString &filename, const QString &md5)
    {
        m_swatch = QImage();
        m_label = filename.isEmpty() ? i18n("(None — select a paper texture below)") : filename;
        if (!filename.isEmpty() || !md5.isEmpty()) {
            KoPatternSP pat = KisGlobalResourcesInterface::instance()
                ->source<KoPattern>(ResourceType::Patterns)
                .bestMatch(md5, filename, QString());
            if (pat && !pat->pattern().isNull()) {
                m_swatch = pat->pattern();
                m_label = pat->name();
            }
        }
        update();
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        p.setBrush(palette().base());
        p.setPen(QPen(palette().mid().color(), 1.0));
        p.drawRoundedRect(r, 3.0, 3.0);

        const QRectF box(r.left() + 6, r.top() + 4, 44, 44);
        p.fillRect(box, QColor(235, 235, 235));
        if (!m_swatch.isNull()) {
            p.drawImage(box.adjusted(1, 1, -1, -1), m_swatch);
        }
        p.setPen(QPen(QColor(160, 160, 160), 1.0));
        p.setBrush(Qt::NoBrush);
        p.drawRect(box);

        p.setPen(palette().text().color());
        p.drawText(QRectF(box.right() + 10, r.top(), r.width() - box.width() - 18, r.height()),
                   Qt::AlignVCenter | Qt::AlignLeft,
                   fontMetrics().elidedText(m_label, Qt::ElideRight, int(r.width() - box.width() - 20)));
    }

private:
    QImage m_swatch;
    QString m_label;
};

struct BlendModeEntry {
    const char *label;
    QString compositeOpId;
};

QVector<BlendModeEntry> cspBlendModes()
{
    return {
        {"Normal",         COMPOSITE_OVER},
        {"Darken",         COMPOSITE_DARKEN},
        {"Multiply",       COMPOSITE_MULT},
        {"Color burn",     COMPOSITE_BURN},
        {"Linear burn",    COMPOSITE_LINEAR_BURN},
        {"Lighten",        COMPOSITE_LIGHTEN},
        {"Screen",         COMPOSITE_SCREEN},
        {"Color dodge",    COMPOSITE_DODGE},
        {"Add",            COMPOSITE_ADD},
        {"Overlay",        COMPOSITE_OVERLAY},
        {"Soft light",     COMPOSITE_SOFT_LIGHT_PHOTOSHOP},
        {"Hard light",     COMPOSITE_HARD_LIGHT},
        {"Vivid light",    COMPOSITE_VIVID_LIGHT},
        {"Linear light",   COMPOSITE_LINEAR_LIGHT},
        {"Pin light",      COMPOSITE_PIN_LIGHT},
        {"Difference",     COMPOSITE_DIFF},
        {"Exclusion",      COMPOSITE_EXCLUSION},
        {"Subtract",       COMPOSITE_SUBTRACT},
        {"Divide",         COMPOSITE_DIVIDE},
        {"Hue",            COMPOSITE_HUE},
        {"Saturation",     COMPOSITE_SATURATION},
        {"Color",          COMPOSITE_COLOR},
        {"Luminosity",     COMPOSITE_LUMINIZE},
        {"Erase",          COMPOSITE_ERASE}
    };
}

int angleMaskToComboIdx(int mask)
{
    const bool line = (mask & 0x10) != 0;
    const bool tilt = (mask & 0x20) != 0;
    const bool rot  = (mask & 0x40) != 0;
    const bool rnd  = (mask & 0x80) != 0;
    if (line && rnd) return 5;
    if (line) return 1;
    if (tilt) return 2;
    if (rot)  return 3;
    if (rnd)  return 4;
    return 0;
}

int comboIdxToAngleMask(int idx)
{
    switch (idx) {
    case 1: return 0x10;
    case 2: return 0x20;
    case 3: return 0x40;
    case 4: return 0x80;
    case 5: return 0x90;
    default: return 0;
    }
}

void populateAngleModeCombo(QComboBox *cmb)
{
    cmb->addItem(i18n("None"));
    cmb->addItem(i18n("Direction of line"));
    cmb->addItem(i18n("Direction of pen (Tilt)"));
    cmb->addItem(i18n("Pen rotation"));
    cmb->addItem(i18n("Random"));
    cmb->addItem(i18n("Direction of line + Random"));
}

int hardnessToDotIdx(double h)
{
    if (h < 15.0) return 0;
    if (h < 38.0) return 1;
    if (h < 63.0) return 2;
    if (h < 88.0) return 3;
    return 4;
}

double dotIdxToHardness(int idx)
{
    static const double kLevels[5] = {5.0, 25.0, 50.0, 75.0, 100.0};
    return kLevels[qBound(0, idx, 4)];
}

// ---------------------------------------------------------------------------
// 1. Brush size (CSP Sub Tool Detail: Brush size + Anti-aliasing)
// ---------------------------------------------------------------------------
class CspBrushSizeOption : public KisPaintOpOption
{
public:
    CspBrushSizeOption()
        : KisPaintOpOption(i18n("Brush size"), KisPaintOpOption::GENERAL, false)
    {
        QWidget *page = new QWidget();
        QFormLayout *fl = new QFormLayout(page);

        m_size = makeDoubleSlider(0.5, 1000.0, 1, QStringLiteral(" px"), page);
        m_size->setExponentRatio(3.0);
        m_sizeDyn = new KisCspDynamicsButton(i18n("Brush size"), page);
        fl->addRow(i18n("Brush size:"), makeSliderWithDynamics(m_size, m_sizeDyn, page));

        // CSP 4-icon Anti-aliasing segmented bar
        QWidget *aaRow = new QWidget(page);
        QHBoxLayout *aaLay = new QHBoxLayout(aaRow);
        aaLay->setContentsMargins(0, 0, 0, 0);
        aaLay->setSpacing(4);
        m_aaGroup = new QButtonGroup(page);
        m_aaGroup->setExclusive(true);
        const QString aaTips[4] = {i18n("None"), i18n("Weak"), i18n("Medium"), i18n("Strong")};
        for (int i = 0; i < 4; ++i) {
            auto *btn = new CspVisualIconButton(CspVisualIconButton::AntiAlias, i, aaTips[i], aaRow);
            m_aaGroup->addButton(btn, i);
            aaLay->addWidget(btn);
        }
        aaLay->addStretch(1);
        fl->addRow(i18n("Anti-aliasing:"), aaRow);

        setConfigurationPage(page);

        connect(m_size, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_sizeDyn, &KisCspDynamicsButton::dynamicsChanged, this, [this]() { emitSettingChanged(); });
        connect(m_aaGroup, &QButtonGroup::idClicked, this, [this]() { emitSettingChanged(); });
    }

    void writeOptionSetting(KisPropertiesConfigurationSP setting) const override
    {
        setting->setProperty(QStringLiteral("Csp/BrushSize"), m_size->value());
        m_sizeDyn->dynamics().write(setting.data(), QStringLiteral("Csp/SizeDyn/"));
        const int aaId = m_aaGroup->checkedId();
        setting->setProperty(QStringLiteral("Csp/AntiAlias"), aaId >= 0 ? aaId : 2);
    }

    void readOptionSetting(const KisPropertiesConfigurationSP setting) override
    {
        KisCspBrushData d = KisCspBrushData::createDefault();
        d.read(setting.data());
        m_size->blockSignals(true);
        m_size->setValue(d.brushSize);
        m_size->blockSignals(false);
        m_sizeDyn->setDynamics(d.sizeDynamics);
        if (QAbstractButton *b = m_aaGroup->button(qBound(0, d.antiAlias, 3))) {
            m_aaGroup->blockSignals(true);
            b->setChecked(true);
            m_aaGroup->blockSignals(false);
        }
    }

    OptionalLodLimitationsReader lodLimitationsReader() const override { return std::nullopt; }

private:
    KisDoubleSliderSpinBox *m_size;
    KisCspDynamicsButton *m_sizeDyn;
    QButtonGroup *m_aaGroup;
};

// ---------------------------------------------------------------------------
// 2. Ink & Color Mixing (CSP Sub Tool Detail: Ink)
// ---------------------------------------------------------------------------
class CspInkOption : public KisPaintOpOption
{
public:
    CspInkOption()
        : KisPaintOpOption(i18n("Ink"), KisPaintOpOption::COLOR, false)
    {
        QWidget *page = new QWidget();
        QFormLayout *fl = new QFormLayout(page);

        m_opacity = makeDoubleSlider(1.0, 100.0, 0, QStringLiteral("%"), page);
        m_opacityDyn = new KisCspDynamicsButton(i18n("Opacity"), page);
        fl->addRow(i18n("Opacity:"), makeSliderWithDynamics(m_opacity, m_opacityDyn, page));

        m_blendMode = new QComboBox(page);
        for (const auto &bm : cspBlendModes()) {
            m_blendMode->addItem(i18n(bm.label), bm.compositeOpId);
        }
        fl->addRow(i18n("Blending mode:"), m_blendMode);

        fl->addRow(makeSectionDivider(page));

        m_colorMix = new QCheckBox(i18n("Color mixing"), page);
        fl->addRow(QString(), m_colorMix);

        // CSP-style 3-button Mixing Mode selector (Blend / Running color / Smear)
        QWidget *mixRow = new QWidget(page);
        QHBoxLayout *mixLay = new QHBoxLayout(mixRow);
        mixLay->setContentsMargins(0, 0, 0, 0);
        mixLay->setSpacing(3);
        m_mixModeGroup = new QButtonGroup(page);
        m_mixModeGroup->setExclusive(true);
        const QString mixNames[3] = {i18n("Blend"), i18n("Running color"), i18n("Smear")};
        for (int i = 0; i < 3; ++i) {
            QPushButton *b = new QPushButton(mixNames[i], mixRow);
            b->setCheckable(true);
            b->setFixedHeight(24);
            m_mixModeGroup->addButton(b, i);
            mixLay->addWidget(b, 1);
        }
        m_mixModeGroup->button(0)->setChecked(true);
        fl->addRow(i18n("Mixing mode:"), mixRow);

        m_amount = makeDoubleSlider(0.0, 100.0, 0, QStringLiteral("%"), page);
        m_amountDyn = new KisCspDynamicsButton(i18n("Amount of paint"), page);
        fl->addRow(i18n("Amount of paint:"), makeSliderWithDynamics(m_amount, m_amountDyn, page));

        m_density = makeDoubleSlider(0.0, 100.0, 0, QStringLiteral("%"), page);
        m_densityDyn = new KisCspDynamicsButton(i18n("Density of paint"), page);
        fl->addRow(i18n("Density of paint:"), makeSliderWithDynamics(m_density, m_densityDyn, page));

        m_stretch = makeDoubleSlider(0.0, 100.0, 0, QStringLiteral("%"), page);
        fl->addRow(i18n("Color stretch:"), m_stretch);

        m_perceptual = new QCheckBox(i18n("Perceptual mixing (CSP v2+ OKLab)"), page);
        fl->addRow(QString(), m_perceptual);

        setConfigurationPage(page);

        auto syncEnabled = [this]() {
            const bool en = m_colorMix->isChecked();
            for (QAbstractButton *b : m_mixModeGroup->buttons()) {
                b->setEnabled(en);
            }
            const bool isSmear = (m_mixModeGroup->checkedId() == 2);
            m_amount->setEnabled(en && !isSmear);
            m_amountDyn->setEnabled(en && !isSmear);
            m_density->setEnabled(en);
            m_densityDyn->setEnabled(en);
            m_stretch->setEnabled(en);
            m_perceptual->setEnabled(en);
        };

        connect(m_opacity, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_opacityDyn, &KisCspDynamicsButton::dynamicsChanged, this, [this]() { emitSettingChanged(); });
        connect(m_blendMode, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() { emitSettingChanged(); });
        connect(m_colorMix, &QCheckBox::toggled, this, [this, syncEnabled]() { syncEnabled(); emitSettingChanged(); });
        connect(m_mixModeGroup, &QButtonGroup::idClicked, this, [this, syncEnabled]() { syncEnabled(); emitSettingChanged(); });
        connect(m_amount, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_amountDyn, &KisCspDynamicsButton::dynamicsChanged, this, [this]() { emitSettingChanged(); });
        connect(m_density, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_densityDyn, &KisCspDynamicsButton::dynamicsChanged, this, [this]() { emitSettingChanged(); });
        connect(m_stretch, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_perceptual, &QCheckBox::toggled, this, [this]() { emitSettingChanged(); });
        syncEnabled();
    }

    void writeOptionSetting(KisPropertiesConfigurationSP setting) const override
    {
        setting->setProperty(QStringLiteral("Csp/Opacity"), m_opacity->value());
        m_opacityDyn->dynamics().write(setting.data(), QStringLiteral("Csp/OpacityDyn/"));
        const QString compId = m_blendMode->currentData().toString();
        const bool isErase = (compId == COMPOSITE_ERASE);
        setting->setProperty(QStringLiteral("CompositeOp"), compId);
        setting->setProperty(QStringLiteral("Csp/CompositeOp"), compId);
        setting->setProperty(QStringLiteral("EraserMode"), isErase);
        setting->setProperty(QStringLiteral("Csp/EraserMode"), isErase);

        setting->setProperty(QStringLiteral("Csp/ColorMixEnabled"), m_colorMix->isChecked());
        setting->setProperty(QStringLiteral("Csp/ColorMixMode"), qMax(0, m_mixModeGroup->checkedId()));
        setting->setProperty(QStringLiteral("Csp/AmountOfPaint"), m_amount->value());
        m_amountDyn->dynamics().write(setting.data(), QStringLiteral("Csp/AmountOfPaintDyn/"));
        setting->setProperty(QStringLiteral("Csp/DensityOfPaint"), m_density->value());
        m_densityDyn->dynamics().write(setting.data(), QStringLiteral("Csp/DensityOfPaintDyn/"));
        setting->setProperty(QStringLiteral("Csp/ColorStretch"), m_stretch->value());
        setting->setProperty(QStringLiteral("Csp/PerceptualMixing"), m_perceptual->isChecked());
    }

    void readOptionSetting(const KisPropertiesConfigurationSP setting) override
    {
        KisCspBrushData d = KisCspBrushData::createDefault();
        d.read(setting.data());
        m_opacity->blockSignals(true); m_opacity->setValue(d.opacity); m_opacity->blockSignals(false);
        m_opacityDyn->setDynamics(d.opacityDynamics);

        const QString targetComp = d.eraserMode ? QString(COMPOSITE_ERASE) : d.compositeOpId;
        int bmIdx = m_blendMode->findData(targetComp);
        if (bmIdx < 0) bmIdx = 0;
        m_blendMode->blockSignals(true); m_blendMode->setCurrentIndex(bmIdx); m_blendMode->blockSignals(false);

        m_colorMix->blockSignals(true); m_colorMix->setChecked(d.colorMixEnabled); m_colorMix->blockSignals(false);
        if (QAbstractButton *b = m_mixModeGroup->button(qBound(0, d.colorMixMode, 2))) {
            m_mixModeGroup->blockSignals(true);
            b->setChecked(true);
            m_mixModeGroup->blockSignals(false);
        }
        m_amount->blockSignals(true); m_amount->setValue(d.amountOfPaint); m_amount->blockSignals(false);
        m_amountDyn->setDynamics(d.amountOfPaintDynamics);
        m_density->blockSignals(true); m_density->setValue(d.densityOfPaint); m_density->blockSignals(false);
        m_densityDyn->setDynamics(d.densityOfPaintDynamics);
        m_stretch->blockSignals(true); m_stretch->setValue(d.colorStretch); m_stretch->blockSignals(false);
        m_perceptual->blockSignals(true); m_perceptual->setChecked(d.perceptualMixing); m_perceptual->blockSignals(false);

        const bool en = d.colorMixEnabled;
        for (QAbstractButton *b : m_mixModeGroup->buttons()) {
            b->setEnabled(en);
        }
        const bool isSmear = (d.colorMixMode == 2);
        m_amount->setEnabled(en && !isSmear);
        m_amountDyn->setEnabled(en && !isSmear);
        m_density->setEnabled(en);
        m_densityDyn->setEnabled(en);
        m_stretch->setEnabled(en);
        m_perceptual->setEnabled(en);
    }

    OptionalLodLimitationsReader lodLimitationsReader() const override { return std::nullopt; }

private:
    KisDoubleSliderSpinBox *m_opacity;
    KisCspDynamicsButton *m_opacityDyn;
    QComboBox *m_blendMode;
    QCheckBox *m_colorMix;
    QButtonGroup *m_mixModeGroup;
    KisDoubleSliderSpinBox *m_amount;
    KisCspDynamicsButton *m_amountDyn;
    KisDoubleSliderSpinBox *m_density;
    KisCspDynamicsButton *m_densityDyn;
    KisDoubleSliderSpinBox *m_stretch;
    QCheckBox *m_perceptual;
};

// ---------------------------------------------------------------------------
// 3. Brush Tip (CSP Sub Tool Detail: Brush tip)
// ---------------------------------------------------------------------------
class CspBrushTipOption : public KisPaintOpOption
{
public:
    CspBrushTipOption()
        : KisPaintOpOption(i18n("Brush tip"), KisPaintOpOption::GENERAL, false)
    {
        QWidget *page = new QWidget();
        QVBoxLayout *vl = new QVBoxLayout(page);
        vl->setSpacing(6);
        QFormLayout *fl = new QFormLayout();

        // Tip shape: Circle | Material toggle buttons (CSP layout)
        QWidget *shapeRow = new QWidget(page);
        QHBoxLayout *shapeLay = new QHBoxLayout(shapeRow);
        shapeLay->setContentsMargins(0, 0, 0, 0);
        shapeLay->setSpacing(4);
        m_tipModeGroup = new QButtonGroup(page);
        m_tipModeGroup->setExclusive(true);
        QPushButton *btnCircle = new QPushButton(i18n("Circle"), shapeRow);
        QPushButton *btnMat = new QPushButton(i18n("Material"), shapeRow);
        btnCircle->setCheckable(true);
        btnMat->setCheckable(true);
        btnCircle->setFixedHeight(24);
        btnMat->setFixedHeight(24);
        m_tipModeGroup->addButton(btnCircle, 0);
        m_tipModeGroup->addButton(btnMat, 1);
        btnCircle->setChecked(true);
        shapeLay->addWidget(btnCircle, 1);
        shapeLay->addWidget(btnMat, 1);
        fl->addRow(i18n("Tip shape:"), shapeRow);

        m_tipPreview = new CspTipStripPreview(page);
        fl->addRow(QString(), m_tipPreview);

        // CSP 5-circle Hardness preset bar + fine slider
        QWidget *hardRow = new QWidget(page);
        QHBoxLayout *hardLay = new QHBoxLayout(hardRow);
        hardLay->setContentsMargins(0, 0, 0, 0);
        hardLay->setSpacing(3);
        m_hardGroup = new QButtonGroup(page);
        m_hardGroup->setExclusive(true);
        const QString hTips[5] = {i18n("Softest (5%)"), i18n("Soft (25%)"), i18n("Medium (50%)"), i18n("Hard (75%)"), i18n("Hardest (100%)")};
        for (int i = 0; i < 5; ++i) {
            auto *dot = new CspVisualIconButton(CspVisualIconButton::HardnessDot, i, hTips[i], hardRow);
            m_hardGroup->addButton(dot, i);
            hardLay->addWidget(dot);
        }
        m_hardness = makeDoubleSlider(1.0, 100.0, 0, QStringLiteral("%"), hardRow);
        hardLay->addWidget(m_hardness, 1);
        fl->addRow(i18n("Hardness:"), hardRow);

        // Thickness + Dynamics + Horizontal/Vertical toggle
        m_thickness = makeDoubleSlider(1.0, 1000.0, 0, QStringLiteral("%"), page);
        m_thicknessDyn = new KisCspDynamicsButton(i18n("Thickness"), page);
        fl->addRow(i18n("Thickness:"), makeSliderWithDynamics(m_thickness, m_thicknessDyn, page));

        QWidget *dirRow = new QWidget(page);
        QHBoxLayout *dirLay = new QHBoxLayout(dirRow);
        dirLay->setContentsMargins(0, 0, 0, 0);
        dirLay->setSpacing(4);
        m_thickDirGroup = new QButtonGroup(page);
        m_thickDirGroup->setExclusive(true);
        QPushButton *btnHoriz = new QPushButton(i18n("Horizontal"), dirRow);
        QPushButton *btnVert  = new QPushButton(i18n("Vertical"), dirRow);
        btnHoriz->setCheckable(true);
        btnVert->setCheckable(true);
        btnHoriz->setFixedHeight(22);
        btnVert->setFixedHeight(22);
        m_thickDirGroup->addButton(btnHoriz, 0);
        m_thickDirGroup->addButton(btnVert, 1);
        btnVert->setChecked(true);
        dirLay->addWidget(btnHoriz, 1);
        dirLay->addWidget(btnVert, 1);
        fl->addRow(i18n("Direction:"), dirRow);

        m_angle = makeDoubleSlider(0.0, 360.0, 1, QStringLiteral("°"), page);
        fl->addRow(i18n("Angle:"), m_angle);

        m_angleMode = new QComboBox(page);
        populateAngleModeCombo(m_angleMode);
        fl->addRow(i18n("Angle dynamics:"), m_angleMode);

        m_angleRand = makeDoubleSlider(0.0, 100.0, 0, QStringLiteral("%"), page);
        fl->addRow(i18n("Random angle:"), m_angleRand);

        m_density = makeDoubleSlider(1.0, 100.0, 0, QStringLiteral("%"), page);
        m_densityDyn = new KisCspDynamicsButton(i18n("Brush density"), page);
        fl->addRow(i18n("Brush density:"), makeSliderWithDynamics(m_density, m_densityDyn, page));

        m_adjustByGap = new QCheckBox(i18n("Adjust brush density by gap"), page);
        fl->addRow(QString(), m_adjustByGap);

        m_dualColor = new QCheckBox(i18n("Apply main/sub color to monochrome tip"), page);
        fl->addRow(QString(), m_dualColor);

        m_tipOrder = new QComboBox(page);
        m_tipOrder->addItem(i18n("Repeat"));
        m_tipOrder->addItem(i18n("Reverse"));
        m_tipOrder->addItem(i18n("Random"));
        m_tipOrder->addItem(i18n("Random (no repeat)"));
        fl->addRow(i18n("Tip order:"), m_tipOrder);

        QWidget *flipRow = new QWidget(page);
        QHBoxLayout *flipLay = new QHBoxLayout(flipRow);
        flipLay->setContentsMargins(0, 0, 0, 0);
        flipLay->setSpacing(6);
        m_flipH = new QComboBox(flipRow);
        m_flipV = new QComboBox(flipRow);
        for (QComboBox *c : {m_flipH, m_flipV}) {
            c->addItem(i18n("None"));
            c->addItem(i18n("Flip"));
            c->addItem(i18n("Random"));
            c->addItem(i18n("Alternate"));
        }
        flipLay->addWidget(new QLabel(i18n("H:"), flipRow));
        flipLay->addWidget(m_flipH, 1);
        flipLay->addWidget(new QLabel(i18n("V:"), flipRow));
        flipLay->addWidget(m_flipV, 1);
        fl->addRow(i18n("Flip:"), flipRow);

        vl->addLayout(fl);

        m_tipChooser = new KisResourceItemChooser(ResourceType::Brushes, false, page);
        m_tipChooser->setMaximumHeight(155);
        m_tipChooser->showTaggingBar(true);
        vl->addWidget(m_tipChooser);

        setConfigurationPage(page);

        auto refreshPreview = [this]() {
            const bool isMat = (m_tipModeGroup->checkedId() == 1);
            m_tipChooser->setVisible(isMat);
            if (isMat) {
                m_tipPreview->setMaterialPreview(m_tipFilename, m_tipMd5);
            } else {
                m_tipPreview->setCirclePreview(m_hardness->value());
            }
        };

        connect(m_tipModeGroup, &QButtonGroup::idClicked, this, [this, refreshPreview]() {
            refreshPreview();
            emitSettingChanged();
        });
        connect(m_tipChooser, &KisResourceItemChooser::resourceSelected, this, [this, refreshPreview](KoResourceSP res) {
            if (res) {
                m_tipFilename = res->filename();
                m_tipMd5 = res->md5Sum();
                m_tipModeGroup->button(1)->setChecked(true);
                refreshPreview();
                emitSettingChanged();
            }
        });
        connect(m_hardGroup, &QButtonGroup::idClicked, this, [this, refreshPreview](int idx) {
            m_hardness->blockSignals(true);
            m_hardness->setValue(dotIdxToHardness(idx));
            m_hardness->blockSignals(false);
            refreshPreview();
            emitSettingChanged();
        });
        connect(m_hardness, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this, refreshPreview](qreal v) {
            if (QAbstractButton *b = m_hardGroup->button(hardnessToDotIdx(v))) {
                m_hardGroup->blockSignals(true);
                b->setChecked(true);
                m_hardGroup->blockSignals(false);
            }
            refreshPreview();
            emitSettingChanged();
        });
        connect(m_thickness, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_thicknessDyn, &KisCspDynamicsButton::dynamicsChanged, this, [this]() { emitSettingChanged(); });
        connect(m_thickDirGroup, &QButtonGroup::idClicked, this, [this]() { emitSettingChanged(); });
        connect(m_angle, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_angleMode, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() { emitSettingChanged(); });
        connect(m_angleRand, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_density, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_densityDyn, &KisCspDynamicsButton::dynamicsChanged, this, [this]() { emitSettingChanged(); });
        connect(m_adjustByGap, &QCheckBox::toggled, this, [this]() { emitSettingChanged(); });
        connect(m_dualColor, &QCheckBox::toggled, this, [this]() { emitSettingChanged(); });
        connect(m_tipOrder, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() { emitSettingChanged(); });
        connect(m_flipH, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() { emitSettingChanged(); });
        connect(m_flipV, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() { emitSettingChanged(); });
    }

    void writeOptionSetting(KisPropertiesConfigurationSP setting) const override
    {
        setting->setProperty(QStringLiteral("Csp/TipMode"), qMax(0, m_tipModeGroup->checkedId()));
        setting->setProperty(QStringLiteral("Csp/TipFilename"), m_tipFilename);
        setting->setProperty(QStringLiteral("Csp/TipMd5"), m_tipMd5);
        setting->setProperty(QStringLiteral("Csp/Hardness"), m_hardness->value());
        setting->setProperty(QStringLiteral("Csp/Thickness"), m_thickness->value());
        setting->setProperty(QStringLiteral("Csp/VerticalThickness"), m_thickDirGroup->checkedId() != 0);
        m_thicknessDyn->dynamics().write(setting.data(), QStringLiteral("Csp/ThicknessDyn/"));
        setting->setProperty(QStringLiteral("Csp/Angle"), m_angle->value());
        setting->setProperty(QStringLiteral("Csp/AngleDynamicsMode"), comboIdxToAngleMask(m_angleMode->currentIndex()));
        setting->setProperty(QStringLiteral("Csp/AngleRandomScale"), m_angleRand->value());
        setting->setProperty(QStringLiteral("Csp/BrushDensity"), m_density->value());
        m_densityDyn->dynamics().write(setting.data(), QStringLiteral("Csp/BrushDensityDyn/"));
        setting->setProperty(QStringLiteral("Csp/AdjustDensityByGap"), m_adjustByGap->isChecked());
        setting->setProperty(QStringLiteral("Csp/DualColorTint"), m_dualColor->isChecked());
        setting->setProperty(QStringLiteral("Csp/TipOrderMode"), m_tipOrder->currentIndex());
        setting->setProperty(QStringLiteral("Csp/FlipHorizontal"), m_flipH->currentIndex());
        setting->setProperty(QStringLiteral("Csp/FlipVertical"), m_flipV->currentIndex());
    }

    void readOptionSetting(const KisPropertiesConfigurationSP setting) override
    {
        KisCspBrushData d = KisCspBrushData::createDefault();
        d.read(setting.data());
        m_tipFilename = d.tipFilename;
        m_tipMd5 = d.tipMd5;
        if (QAbstractButton *b = m_tipModeGroup->button(qBound(0, d.tipMode, 1))) {
            m_tipModeGroup->blockSignals(true);
            b->setChecked(true);
            m_tipModeGroup->blockSignals(false);
        }
        m_tipChooser->setVisible(d.tipMode == 1);
        m_hardness->blockSignals(true); m_hardness->setValue(d.hardness); m_hardness->blockSignals(false);
        if (QAbstractButton *b = m_hardGroup->button(hardnessToDotIdx(d.hardness))) {
            m_hardGroup->blockSignals(true);
            b->setChecked(true);
            m_hardGroup->blockSignals(false);
        }
        if (d.tipMode == 1) {
            m_tipPreview->setMaterialPreview(m_tipFilename, m_tipMd5);
        } else {
            m_tipPreview->setCirclePreview(d.hardness);
        }
        m_thickness->blockSignals(true); m_thickness->setValue(d.thickness); m_thickness->blockSignals(false);
        m_thicknessDyn->setDynamics(d.thicknessDynamics);
        if (QAbstractButton *b = m_thickDirGroup->button(d.verticalThickness ? 1 : 0)) {
            m_thickDirGroup->blockSignals(true);
            b->setChecked(true);
            m_thickDirGroup->blockSignals(false);
        }
        m_angle->blockSignals(true); m_angle->setValue(d.angle); m_angle->blockSignals(false);
        m_angleMode->blockSignals(true); m_angleMode->setCurrentIndex(angleMaskToComboIdx(d.angleDynamicsMode)); m_angleMode->blockSignals(false);
        m_angleRand->blockSignals(true); m_angleRand->setValue(d.angleRandomScale); m_angleRand->blockSignals(false);
        m_density->blockSignals(true); m_density->setValue(d.brushDensity); m_density->blockSignals(false);
        m_densityDyn->setDynamics(d.brushDensityDynamics);
        m_adjustByGap->blockSignals(true); m_adjustByGap->setChecked(d.adjustDensityByGap); m_adjustByGap->blockSignals(false);
        m_dualColor->blockSignals(true); m_dualColor->setChecked(d.dualColorTint); m_dualColor->blockSignals(false);
        m_tipOrder->blockSignals(true); m_tipOrder->setCurrentIndex(d.tipOrderMode); m_tipOrder->blockSignals(false);
        m_flipH->blockSignals(true); m_flipH->setCurrentIndex(d.flipHorizontal); m_flipH->blockSignals(false);
        m_flipV->blockSignals(true); m_flipV->setCurrentIndex(d.flipVertical); m_flipV->blockSignals(false);
    }

    OptionalLodLimitationsReader lodLimitationsReader() const override { return std::nullopt; }

private:
    QButtonGroup *m_tipModeGroup;
    CspTipStripPreview *m_tipPreview;
    QString m_tipFilename;
    QString m_tipMd5;
    KisResourceItemChooser *m_tipChooser;
    QButtonGroup *m_hardGroup;
    KisDoubleSliderSpinBox *m_hardness;
    KisDoubleSliderSpinBox *m_thickness;
    KisCspDynamicsButton *m_thicknessDyn;
    QButtonGroup *m_thickDirGroup;
    KisDoubleSliderSpinBox *m_angle;
    QComboBox *m_angleMode;
    KisDoubleSliderSpinBox *m_angleRand;
    KisDoubleSliderSpinBox *m_density;
    KisCspDynamicsButton *m_densityDyn;
    QCheckBox *m_adjustByGap;
    QCheckBox *m_dualColor;
    QComboBox *m_tipOrder;
    QComboBox *m_flipH;
    QComboBox *m_flipV;
};

// ---------------------------------------------------------------------------
// 4. Spraying effect (CSP Sub Tool Detail: Spraying effect)
// ---------------------------------------------------------------------------
class CspSprayOption : public KisPaintOpOption
{
public:
    CspSprayOption()
        : KisPaintOpOption(i18n("Spraying effect"), KisPaintOpOption::GENERAL, true)
    {
        QWidget *page = new QWidget();
        QFormLayout *fl = new QFormLayout(page);

        m_pSize = makeDoubleSlider(0.5, 500.0, 1, QStringLiteral(" px"), page);
        m_pSizeDyn = new KisCspDynamicsButton(i18n("Particle size"), page);
        fl->addRow(i18n("Particle size:"), makeSliderWithDynamics(m_pSize, m_pSizeDyn, page));

        m_pDensity = makeDoubleSlider(1.0, 10.0, 0, QString(), page);
        m_pDensityDyn = new KisCspDynamicsButton(i18n("Particle density"), page);
        fl->addRow(i18n("Particle density:"), makeSliderWithDynamics(m_pDensity, m_pDensityDyn, page));

        m_deviation = makeDoubleSlider(-100.0, 100.0, 0, QString(), page);
        fl->addRow(i18n("Spray deviation:"), m_deviation);

        m_pAngle = makeDoubleSlider(0.0, 360.0, 1, QStringLiteral("°"), page);
        fl->addRow(i18n("Direction of particle:"), m_pAngle);

        m_pAngleMode = new QComboBox(page);
        populateAngleModeCombo(m_pAngleMode);
        fl->addRow(i18n("Direction dynamics:"), m_pAngleMode);

        setConfigurationPage(page);

        connect(m_pSize, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_pSizeDyn, &KisCspDynamicsButton::dynamicsChanged, this, [this]() { emitSettingChanged(); });
        connect(m_pDensity, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_pDensityDyn, &KisCspDynamicsButton::dynamicsChanged, this, [this]() { emitSettingChanged(); });
        connect(m_deviation, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_pAngle, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_pAngleMode, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() { emitSettingChanged(); });
    }

    void writeOptionSetting(KisPropertiesConfigurationSP setting) const override
    {
        setting->setProperty(QStringLiteral("Csp/SprayEnabled"), isChecked());
        setting->setProperty(QStringLiteral("Csp/SprayParticleSize"), m_pSize->value());
        m_pSizeDyn->dynamics().write(setting.data(), QStringLiteral("Csp/SprayParticleSizeDyn/"));
        setting->setProperty(QStringLiteral("Csp/SprayParticleDensity"), int(qRound(m_pDensity->value())));
        m_pDensityDyn->dynamics().write(setting.data(), QStringLiteral("Csp/SprayParticleDensityDyn/"));
        setting->setProperty(QStringLiteral("Csp/SprayDeviation"), m_deviation->value());
        setting->setProperty(QStringLiteral("Csp/SprayAngle"), m_pAngle->value());
        setting->setProperty(QStringLiteral("Csp/SprayAngleDynamicsMode"), comboIdxToAngleMask(m_pAngleMode->currentIndex()));
    }

    void readOptionSetting(const KisPropertiesConfigurationSP setting) override
    {
        KisCspBrushData d = KisCspBrushData::createDefault();
        d.read(setting.data());
        setChecked(d.sprayEnabled);
        m_pSize->blockSignals(true); m_pSize->setValue(d.sprayParticleSize); m_pSize->blockSignals(false);
        m_pSizeDyn->setDynamics(d.sprayParticleSizeDynamics);
        m_pDensity->blockSignals(true); m_pDensity->setValue(d.sprayParticleDensity); m_pDensity->blockSignals(false);
        m_pDensityDyn->setDynamics(d.sprayParticleDensityDynamics);
        m_deviation->blockSignals(true); m_deviation->setValue(d.sprayDeviation); m_deviation->blockSignals(false);
        m_pAngle->blockSignals(true); m_pAngle->setValue(d.sprayAngle); m_pAngle->blockSignals(false);
        m_pAngleMode->blockSignals(true); m_pAngleMode->setCurrentIndex(angleMaskToComboIdx(d.sprayAngleDynamicsMode)); m_pAngleMode->blockSignals(false);
    }

    OptionalLodLimitationsReader lodLimitationsReader() const override { return std::nullopt; }

private:
    KisDoubleSliderSpinBox *m_pSize;
    KisCspDynamicsButton *m_pSizeDyn;
    KisDoubleSliderSpinBox *m_pDensity;
    KisCspDynamicsButton *m_pDensityDyn;
    KisDoubleSliderSpinBox *m_deviation;
    KisDoubleSliderSpinBox *m_pAngle;
    QComboBox *m_pAngleMode;
};

// ---------------------------------------------------------------------------
// 5. Stroke (CSP Sub Tool Detail: Stroke — Gap 4-icon bar, Ribbon, Spray)
// ---------------------------------------------------------------------------
class CspStrokeOption : public KisPaintOpOption
{
public:
    CspStrokeOption()
        : KisPaintOpOption(i18n("Stroke"), KisPaintOpOption::GENERAL, false)
    {
        QWidget *page = new QWidget();
        QFormLayout *fl = new QFormLayout(page);

        // CSP 4-icon Gap bar (Wide, Normal, Narrow, Fixed)
        QWidget *gapRow = new QWidget(page);
        QHBoxLayout *gapLay = new QHBoxLayout(gapRow);
        gapLay->setContentsMargins(0, 0, 0, 0);
        gapLay->setSpacing(4);
        m_gapGroup = new QButtonGroup(page);
        m_gapGroup->setExclusive(true);
        const QPair<int, QString> gapBtns[4] = {
            {3, i18n("Wide")},
            {2, i18n("Normal")},
            {1, i18n("Narrow")},
            {0, i18n("Fixed")}
        };
        for (const auto &gb : gapBtns) {
            auto *btn = new CspVisualIconButton(CspVisualIconButton::GapSpacing, gb.first, gb.second, gapRow);
            m_gapGroup->addButton(btn, gb.first);
            gapLay->addWidget(btn);
        }
        gapLay->addStretch(1);
        fl->addRow(i18n("Gap:"), gapRow);

        m_gapPct = makeDoubleSlider(0.5, 500.0, 1, QStringLiteral("%"), page);
        m_gapDyn = new KisCspDynamicsButton(i18n("Gap"), page);
        fl->addRow(i18n("Fixed gap:"), makeSliderWithDynamics(m_gapPct, m_gapDyn, page));

        fl->addRow(makeSectionDivider(page));

        m_ribbon = new QCheckBox(i18n("Ribbon (continuous warped tip)"), page);
        fl->addRow(QString(), m_ribbon);

        m_continuous = new QCheckBox(i18n("Continuous spraying"), page);
        fl->addRow(QString(), m_continuous);

        m_darken = new QCheckBox(i18n("Blend brush tips with darken"), page);
        fl->addRow(QString(), m_darken);

        setConfigurationPage(page);

        connect(m_gapGroup, &QButtonGroup::idClicked, this, [this](int id) {
            m_gapPct->setEnabled(id == 0);
            emitSettingChanged();
        });
        connect(m_gapPct, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_gapDyn, &KisCspDynamicsButton::dynamicsChanged, this, [this]() { emitSettingChanged(); });
        connect(m_ribbon, &QCheckBox::toggled, this, [this]() { emitSettingChanged(); });
        connect(m_continuous, &QCheckBox::toggled, this, [this]() { emitSettingChanged(); });
        connect(m_darken, &QCheckBox::toggled, this, [this]() { emitSettingChanged(); });
    }

    void writeOptionSetting(KisPropertiesConfigurationSP setting) const override
    {
        const int gm = m_gapGroup->checkedId();
        setting->setProperty(QStringLiteral("Csp/GapMode"), gm >= 0 ? gm : 2);
        setting->setProperty(QStringLiteral("Csp/GapPercent"), m_gapPct->value());
        m_gapDyn->dynamics().write(setting.data(), QStringLiteral("Csp/GapDyn/"));
        setting->setProperty(QStringLiteral("Csp/RibbonEnabled"), m_ribbon->isChecked());
        setting->setProperty(QStringLiteral("Csp/ContinuousSpray"), m_continuous->isChecked());
        setting->setProperty(QStringLiteral("Csp/BlendTipsWithDarken"), m_darken->isChecked());
    }

    void readOptionSetting(const KisPropertiesConfigurationSP setting) override
    {
        KisCspBrushData d = KisCspBrushData::createDefault();
        d.read(setting.data());
        if (QAbstractButton *b = m_gapGroup->button(qBound(0, d.gapMode, 3))) {
            m_gapGroup->blockSignals(true);
            b->setChecked(true);
            m_gapGroup->blockSignals(false);
        }
        m_gapPct->blockSignals(true); m_gapPct->setValue(d.gapPercent); m_gapPct->blockSignals(false);
        m_gapPct->setEnabled(d.gapMode == 0);
        m_gapDyn->setDynamics(d.gapDynamics);
        m_ribbon->blockSignals(true); m_ribbon->setChecked(d.ribbonEnabled); m_ribbon->blockSignals(false);
        m_continuous->blockSignals(true); m_continuous->setChecked(d.continuousSpray); m_continuous->blockSignals(false);
        m_darken->blockSignals(true); m_darken->setChecked(d.blendTipsWithDarken); m_darken->blockSignals(false);
    }

    OptionalLodLimitationsReader lodLimitationsReader() const override { return std::nullopt; }

private:
    QButtonGroup *m_gapGroup;
    KisDoubleSliderSpinBox *m_gapPct;
    KisCspDynamicsButton *m_gapDyn;
    QCheckBox *m_ribbon;
    QCheckBox *m_continuous;
    QCheckBox *m_darken;
};

// ---------------------------------------------------------------------------
// 6. Texture (CSP Sub Tool Detail: Texture)
// ---------------------------------------------------------------------------
class CspTextureOption : public KisPaintOpOption
{
public:
    CspTextureOption()
        : KisPaintOpOption(i18n("Texture"), KisPaintOpOption::TEXTURE, true)
    {
        QWidget *page = new QWidget();
        QVBoxLayout *vl = new QVBoxLayout(page);
        vl->setSpacing(6);
        QFormLayout *fl = new QFormLayout();

        m_texPreview = new CspTextureSwatchPreview(page);
        fl->addRow(i18n("Texture:"), m_texPreview);

        m_density = makeDoubleSlider(0.0, 100.0, 0, QStringLiteral("%"), page);
        m_densityDyn = new KisCspDynamicsButton(i18n("Texture density"), page);
        fl->addRow(i18n("Texture density:"), makeSliderWithDynamics(m_density, m_densityDyn, page));

        m_invert = new QCheckBox(i18n("Invert texture"), page);
        fl->addRow(QString(), m_invert);

        m_stress = new QCheckBox(i18n("Emphasize density"), page);
        fl->addRow(QString(), m_stress);

        m_scale = makeDoubleSlider(1.0, 500.0, 0, QStringLiteral("%"), page);
        fl->addRow(i18n("Scale ratio:"), m_scale);

        m_rot = makeDoubleSlider(0.0, 360.0, 1, QStringLiteral("°"), page);
        fl->addRow(i18n("Rotation angle:"), m_rot);

        m_mode = new QComboBox(page);
        m_mode->addItem(i18n("Multiply"));
        m_mode->addItem(i18n("Subtract"));
        m_mode->addItem(i18n("Compare density"));
        m_mode->addItem(i18n("Height"));
        m_mode->addItem(i18n("Overlay"));
        m_mode->addItem(i18n("Color burn"));
        fl->addRow(i18n("Texture mode:"), m_mode);

        m_brightness = makeDoubleSlider(-100.0, 100.0, 0, QString(), page);
        fl->addRow(i18n("Brightness:"), m_brightness);

        m_contrast = makeDoubleSlider(-100.0, 100.0, 0, QString(), page);
        fl->addRow(i18n("Contrast:"), m_contrast);

        m_perDab = new QCheckBox(i18n("Apply by each plot"), page);
        fl->addRow(QString(), m_perDab);

        vl->addLayout(fl);

        m_patChooser = new KisResourceItemChooser(ResourceType::Patterns, false, page);
        m_patChooser->setMaximumHeight(150);
        m_patChooser->showTaggingBar(true);
        vl->addWidget(m_patChooser);

        setConfigurationPage(page);

        connect(m_patChooser, &KisResourceItemChooser::resourceSelected, this, [this](KoResourceSP res) {
            if (res) {
                m_texFilename = res->filename();
                m_texMd5 = res->md5Sum();
                m_texPreview->setTexture(m_texFilename, m_texMd5);
                setChecked(true);
                emitSettingChanged();
            }
        });
        connect(m_density, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_densityDyn, &KisCspDynamicsButton::dynamicsChanged, this, [this]() { emitSettingChanged(); });
        connect(m_invert, &QCheckBox::toggled, this, [this]() { emitSettingChanged(); });
        connect(m_stress, &QCheckBox::toggled, this, [this]() { emitSettingChanged(); });
        connect(m_scale, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_rot, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_mode, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() { emitSettingChanged(); });
        connect(m_brightness, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_contrast, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_perDab, &QCheckBox::toggled, this, [this]() { emitSettingChanged(); });
    }

    void writeOptionSetting(KisPropertiesConfigurationSP setting) const override
    {
        setting->setProperty(QStringLiteral("Csp/TextureEnabled"), isChecked());
        setting->setProperty(QStringLiteral("Csp/TextureFilename"), m_texFilename);
        setting->setProperty(QStringLiteral("Csp/TextureMd5"), m_texMd5);
        setting->setProperty(QStringLiteral("Csp/TextureDensity"), m_density->value());
        m_densityDyn->dynamics().write(setting.data(), QStringLiteral("Csp/TextureDensityDyn/"));
        setting->setProperty(QStringLiteral("Csp/TextureScale"), m_scale->value());
        setting->setProperty(QStringLiteral("Csp/TextureRotation"), m_rot->value());
        setting->setProperty(QStringLiteral("Csp/TextureMode"), m_mode->currentIndex());
        setting->setProperty(QStringLiteral("Csp/TextureBrightness"), m_brightness->value());
        setting->setProperty(QStringLiteral("Csp/TextureContrast"), m_contrast->value());
        setting->setProperty(QStringLiteral("Csp/TextureInvert"), m_invert->isChecked());
        setting->setProperty(QStringLiteral("Csp/TextureStressDensity"), m_stress->isChecked());
        setting->setProperty(QStringLiteral("Csp/TextureApplyPerDab"), m_perDab->isChecked());
    }

    void readOptionSetting(const KisPropertiesConfigurationSP setting) override
    {
        KisCspBrushData d = KisCspBrushData::createDefault();
        d.read(setting.data());
        setChecked(d.textureEnabled);
        m_texFilename = d.textureFilename;
        m_texMd5 = d.textureMd5;
        m_texPreview->setTexture(m_texFilename, m_texMd5);
        m_density->blockSignals(true); m_density->setValue(d.textureDensity); m_density->blockSignals(false);
        m_densityDyn->setDynamics(d.textureDensityDynamics);
        m_scale->blockSignals(true); m_scale->setValue(d.textureScale); m_scale->blockSignals(false);
        m_rot->blockSignals(true); m_rot->setValue(d.textureRotation); m_rot->blockSignals(false);
        m_mode->blockSignals(true); m_mode->setCurrentIndex(d.textureMode); m_mode->blockSignals(false);
        m_brightness->blockSignals(true); m_brightness->setValue(d.textureBrightness); m_brightness->blockSignals(false);
        m_contrast->blockSignals(true); m_contrast->setValue(d.textureContrast); m_contrast->blockSignals(false);
        m_invert->blockSignals(true); m_invert->setChecked(d.textureInvert); m_invert->blockSignals(false);
        m_stress->blockSignals(true); m_stress->setChecked(d.textureStressDensity); m_stress->blockSignals(false);
        m_perDab->blockSignals(true); m_perDab->setChecked(d.textureApplyPerDab); m_perDab->blockSignals(false);
    }

    OptionalLodLimitationsReader lodLimitationsReader() const override { return std::nullopt; }

private:
    CspTextureSwatchPreview *m_texPreview;
    QString m_texFilename;
    QString m_texMd5;
    KisResourceItemChooser *m_patChooser;
    KisDoubleSliderSpinBox *m_density;
    KisCspDynamicsButton *m_densityDyn;
    KisDoubleSliderSpinBox *m_scale;
    KisDoubleSliderSpinBox *m_rot;
    QComboBox *m_mode;
    KisDoubleSliderSpinBox *m_brightness;
    KisDoubleSliderSpinBox *m_contrast;
    QCheckBox *m_invert;
    QCheckBox *m_stress;
    QCheckBox *m_perDab;
};

// ---------------------------------------------------------------------------
// 7. 2-Brush shape (CSP Sub Tool Detail: Dual Brush)
// ---------------------------------------------------------------------------
class CspDualBrushOption : public KisPaintOpOption
{
public:
    CspDualBrushOption()
        : KisPaintOpOption(i18n("2-Brush shape"), KisPaintOpOption::GENERAL, true)
    {
        QWidget *page = new QWidget();
        QVBoxLayout *vl = new QVBoxLayout(page);
        vl->setSpacing(6);
        QFormLayout *fl = new QFormLayout();

        m_combineMode = new QComboBox(page);
        m_combineMode->addItem(i18n("Multiply"));
        m_combineMode->addItem(i18n("Subtract"));
        m_combineMode->addItem(i18n("Darken"));
        m_combineMode->addItem(i18n("Height"));
        m_combineMode->addItem(i18n("Overlay"));
        m_combineMode->addItem(i18n("Color burn"));
        fl->addRow(i18n("Combine mode:"), m_combineMode);

        QWidget *shapeRow = new QWidget(page);
        QHBoxLayout *shapeLay = new QHBoxLayout(shapeRow);
        shapeLay->setContentsMargins(0, 0, 0, 0);
        shapeLay->setSpacing(4);
        m_tipModeGroup = new QButtonGroup(page);
        m_tipModeGroup->setExclusive(true);
        QPushButton *btnCircle = new QPushButton(i18n("Circle"), shapeRow);
        QPushButton *btnMat = new QPushButton(i18n("Material"), shapeRow);
        btnCircle->setCheckable(true);
        btnMat->setCheckable(true);
        btnCircle->setFixedHeight(24);
        btnMat->setFixedHeight(24);
        m_tipModeGroup->addButton(btnCircle, 0);
        m_tipModeGroup->addButton(btnMat, 1);
        btnCircle->setChecked(true);
        shapeLay->addWidget(btnCircle, 1);
        shapeLay->addWidget(btnMat, 1);
        fl->addRow(i18n("2-Tip shape:"), shapeRow);

        m_tipPreview = new CspTipStripPreview(page);
        fl->addRow(QString(), m_tipPreview);

        m_size = makeDoubleSlider(0.5, 1000.0, 1, QStringLiteral(" px"), page);
        m_size->setExponentRatio(3.0);
        m_sizeDyn = new KisCspDynamicsButton(i18n("2-Brush size"), page);
        fl->addRow(i18n("Brush size:"), makeSliderWithDynamics(m_size, m_sizeDyn, page));

        m_sizeSync = new QCheckBox(i18n("Link to main brush size"), page);
        fl->addRow(QString(), m_sizeSync);

        m_hardness = makeDoubleSlider(1.0, 100.0, 0, QStringLiteral("%"), page);
        fl->addRow(i18n("Hardness:"), m_hardness);

        m_thickness = makeDoubleSlider(1.0, 1000.0, 0, QStringLiteral("%"), page);
        m_thicknessDyn = new KisCspDynamicsButton(i18n("2-Brush thickness"), page);
        fl->addRow(i18n("Thickness:"), makeSliderWithDynamics(m_thickness, m_thicknessDyn, page));

        m_angle = makeDoubleSlider(0.0, 360.0, 1, QStringLiteral("°"), page);
        fl->addRow(i18n("Angle:"), m_angle);

        m_angleMode = new QComboBox(page);
        populateAngleModeCombo(m_angleMode);
        fl->addRow(i18n("Angle dynamics:"), m_angleMode);

        m_density = makeDoubleSlider(1.0, 100.0, 0, QStringLiteral("%"), page);
        m_densityDyn = new KisCspDynamicsButton(i18n("2-Brush density"), page);
        fl->addRow(i18n("Brush density:"), makeSliderWithDynamics(m_density, m_densityDyn, page));

        vl->addLayout(fl);

        m_tipChooser = new KisResourceItemChooser(ResourceType::Brushes, false, page);
        m_tipChooser->setMaximumHeight(140);
        m_tipChooser->showTaggingBar(true);
        vl->addWidget(m_tipChooser);

        setConfigurationPage(page);

        auto refreshPreview = [this]() {
            const bool isMat = (m_tipModeGroup->checkedId() == 1);
            m_tipChooser->setVisible(isMat);
            if (isMat) {
                m_tipPreview->setMaterialPreview(m_tipFilename, m_tipMd5);
            } else {
                m_tipPreview->setCirclePreview(m_hardness->value());
            }
        };

        connect(m_combineMode, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() { emitSettingChanged(); });
        connect(m_tipModeGroup, &QButtonGroup::idClicked, this, [this, refreshPreview]() {
            refreshPreview();
            emitSettingChanged();
        });
        connect(m_tipChooser, &KisResourceItemChooser::resourceSelected, this, [this, refreshPreview](KoResourceSP res) {
            if (res) {
                m_tipFilename = res->filename();
                m_tipMd5 = res->md5Sum();
                m_tipModeGroup->button(1)->setChecked(true);
                setChecked(true);
                refreshPreview();
                emitSettingChanged();
            }
        });
        connect(m_size, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_sizeDyn, &KisCspDynamicsButton::dynamicsChanged, this, [this]() { emitSettingChanged(); });
        connect(m_sizeSync, &QCheckBox::toggled, this, [this]() { emitSettingChanged(); });
        connect(m_hardness, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this, refreshPreview]() {
            refreshPreview();
            emitSettingChanged();
        });
        connect(m_thickness, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_thicknessDyn, &KisCspDynamicsButton::dynamicsChanged, this, [this]() { emitSettingChanged(); });
        connect(m_angle, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_angleMode, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() { emitSettingChanged(); });
        connect(m_density, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_densityDyn, &KisCspDynamicsButton::dynamicsChanged, this, [this]() { emitSettingChanged(); });
    }

    void writeOptionSetting(KisPropertiesConfigurationSP setting) const override
    {
        setting->setProperty(QStringLiteral("Csp/DualEnabled"), isChecked());
        setting->setProperty(QStringLiteral("Csp/DualCombineMode"), m_combineMode->currentIndex());
        setting->setProperty(QStringLiteral("Csp/DualTipMode"), qMax(0, m_tipModeGroup->checkedId()));
        setting->setProperty(QStringLiteral("Csp/DualTipFilename"), m_tipFilename);
        setting->setProperty(QStringLiteral("Csp/DualTipMd5"), m_tipMd5);
        setting->setProperty(QStringLiteral("Csp/DualSize"), m_size->value());
        setting->setProperty(QStringLiteral("Csp/DualSizeSync"), m_sizeSync->isChecked());
        m_sizeDyn->dynamics().write(setting.data(), QStringLiteral("Csp/DualSizeDyn/"));
        setting->setProperty(QStringLiteral("Csp/DualHardness"), m_hardness->value());
        setting->setProperty(QStringLiteral("Csp/DualThickness"), m_thickness->value());
        m_thicknessDyn->dynamics().write(setting.data(), QStringLiteral("Csp/DualThicknessDyn/"));
        setting->setProperty(QStringLiteral("Csp/DualAngle"), m_angle->value());
        setting->setProperty(QStringLiteral("Csp/DualAngleDynamicsMode"), comboIdxToAngleMask(m_angleMode->currentIndex()));
        setting->setProperty(QStringLiteral("Csp/DualDensity"), m_density->value());
        m_densityDyn->dynamics().write(setting.data(), QStringLiteral("Csp/DualDensityDyn/"));
    }

    void readOptionSetting(const KisPropertiesConfigurationSP setting) override
    {
        KisCspBrushData d = KisCspBrushData::createDefault();
        d.read(setting.data());
        setChecked(d.dualEnabled);
        m_combineMode->blockSignals(true); m_combineMode->setCurrentIndex(d.dualCombineMode); m_combineMode->blockSignals(false);
        m_tipFilename = d.dualTipFilename;
        m_tipMd5 = d.dualTipMd5;
        if (QAbstractButton *b = m_tipModeGroup->button(qBound(0, d.dualTipMode, 1))) {
            m_tipModeGroup->blockSignals(true);
            b->setChecked(true);
            m_tipModeGroup->blockSignals(false);
        }
        m_tipChooser->setVisible(d.dualTipMode == 1);
        m_hardness->blockSignals(true); m_hardness->setValue(d.dualHardness); m_hardness->blockSignals(false);
        if (d.dualTipMode == 1) {
            m_tipPreview->setMaterialPreview(m_tipFilename, m_tipMd5);
        } else {
            m_tipPreview->setCirclePreview(d.dualHardness);
        }
        m_size->blockSignals(true); m_size->setValue(d.dualSize); m_size->blockSignals(false);
        m_sizeSync->blockSignals(true); m_sizeSync->setChecked(d.dualSizeSync); m_sizeSync->blockSignals(false);
        m_sizeDyn->setDynamics(d.dualSizeDynamics);
        m_thickness->blockSignals(true); m_thickness->setValue(d.dualThickness); m_thickness->blockSignals(false);
        m_thicknessDyn->setDynamics(d.dualThicknessDynamics);
        m_angle->blockSignals(true); m_angle->setValue(d.dualAngle); m_angle->blockSignals(false);
        m_angleMode->blockSignals(true); m_angleMode->setCurrentIndex(angleMaskToComboIdx(d.dualAngleDynamicsMode)); m_angleMode->blockSignals(false);
        m_density->blockSignals(true); m_density->setValue(d.dualDensity); m_density->blockSignals(false);
        m_densityDyn->setDynamics(d.dualDensityDynamics);
    }

    OptionalLodLimitationsReader lodLimitationsReader() const override { return std::nullopt; }

private:
    QComboBox *m_combineMode;
    QButtonGroup *m_tipModeGroup;
    CspTipStripPreview *m_tipPreview;
    QString m_tipFilename;
    QString m_tipMd5;
    KisResourceItemChooser *m_tipChooser;
    KisDoubleSliderSpinBox *m_size;
    KisCspDynamicsButton *m_sizeDyn;
    QCheckBox *m_sizeSync;
    KisDoubleSliderSpinBox *m_hardness;
    KisDoubleSliderSpinBox *m_thickness;
    KisCspDynamicsButton *m_thicknessDyn;
    KisDoubleSliderSpinBox *m_angle;
    QComboBox *m_angleMode;
    KisDoubleSliderSpinBox *m_density;
    KisCspDynamicsButton *m_densityDyn;
};

// ---------------------------------------------------------------------------
// 8. Watercolor edge (CSP Sub Tool Detail: Watercolor edge)
// ---------------------------------------------------------------------------
class CspWatercolorEdgeOption : public KisPaintOpOption
{
public:
    CspWatercolorEdgeOption()
        : KisPaintOpOption(i18n("Watercolor edge"), KisPaintOpOption::GENERAL, true)
    {
        QWidget *page = new QWidget();
        QFormLayout *fl = new QFormLayout(page);

        m_radius = makeDoubleSlider(0.5, 30.0, 1, QStringLiteral(" px"), page);
        fl->addRow(i18n("Range:"), m_radius);

        m_alpha = makeDoubleSlider(0.0, 100.0, 0, QStringLiteral("%"), page);
        fl->addRow(i18n("Opacity effect:"), m_alpha);

        m_darkness = makeDoubleSlider(0.0, 100.0, 0, QStringLiteral("%"), page);
        fl->addRow(i18n("Darkness effect:"), m_darkness);

        m_blur = makeDoubleSlider(0.0, 20.0, 1, QStringLiteral(" px"), page);
        fl->addRow(i18n("Blurring width:"), m_blur);

        m_afterDrag = new QCheckBox(i18n("Process after drag"), page);
        fl->addRow(QString(), m_afterDrag);

        setConfigurationPage(page);

        connect(m_radius, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_alpha, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_darkness, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_blur, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_afterDrag, &QCheckBox::toggled, this, [this]() { emitSettingChanged(); });
    }

    void writeOptionSetting(KisPropertiesConfigurationSP setting) const override
    {
        setting->setProperty(QStringLiteral("Csp/WatercolorEdgeEnabled"), isChecked());
        setting->setProperty(QStringLiteral("Csp/WatercolorEdgeRadius"), m_radius->value());
        setting->setProperty(QStringLiteral("Csp/WatercolorEdgeAlpha"), m_alpha->value());
        setting->setProperty(QStringLiteral("Csp/WatercolorEdgeDarkness"), m_darkness->value());
        setting->setProperty(QStringLiteral("Csp/WatercolorEdgeBlur"), m_blur->value());
        setting->setProperty(QStringLiteral("Csp/WatercolorEdgeAfterDrag"), m_afterDrag->isChecked());
    }

    void readOptionSetting(const KisPropertiesConfigurationSP setting) override
    {
        KisCspBrushData d = KisCspBrushData::createDefault();
        d.read(setting.data());
        setChecked(d.watercolorEdgeEnabled);
        m_radius->blockSignals(true); m_radius->setValue(d.watercolorEdgeRadius); m_radius->blockSignals(false);
        m_alpha->blockSignals(true); m_alpha->setValue(d.watercolorEdgeAlpha); m_alpha->blockSignals(false);
        m_darkness->blockSignals(true); m_darkness->setValue(d.watercolorEdgeDarkness); m_darkness->blockSignals(false);
        m_blur->blockSignals(true); m_blur->setValue(d.watercolorEdgeBlur); m_blur->blockSignals(false);
        m_afterDrag->blockSignals(true); m_afterDrag->setChecked(d.watercolorEdgeAfterDrag); m_afterDrag->blockSignals(false);
    }

    OptionalLodLimitationsReader lodLimitationsReader() const override { return std::nullopt; }

private:
    KisDoubleSliderSpinBox *m_radius;
    KisDoubleSliderSpinBox *m_alpha;
    KisDoubleSliderSpinBox *m_darkness;
    KisDoubleSliderSpinBox *m_blur;
    QCheckBox *m_afterDrag;
};

// ---------------------------------------------------------------------------
// 9. Starting and ending (CSP Sub Tool Detail: Starting and ending)
// ---------------------------------------------------------------------------
class CspTaperOption : public KisPaintOpOption
{
public:
    CspTaperOption()
        : KisPaintOpOption(i18n("Starting and ending"), KisPaintOpOption::GENERAL, false)
    {
        QWidget *page = new QWidget();
        QFormLayout *fl = new QFormLayout(page);

        fl->addRow(makeSectionHeader(i18n("Starting and ending targets"), page));
        m_affectSize = new QCheckBox(i18n("Brush size"), page);
        m_affectDensity = new QCheckBox(i18n("Brush density"), page);
        fl->addRow(QString(), m_affectSize);
        fl->addRow(QString(), m_affectDensity);

        fl->addRow(makeSectionDivider(page));

        m_inEnabled = new QCheckBox(i18n("Starting"), page);
        fl->addRow(QString(), m_inEnabled);
        m_inLen = makeDoubleSlider(1.0, 300.0, 0, QStringLiteral(" px"), page);
        fl->addRow(i18n("Starting length:"), m_inLen);

        m_outEnabled = new QCheckBox(i18n("Ending"), page);
        fl->addRow(QString(), m_outEnabled);
        m_outLen = makeDoubleSlider(1.0, 300.0, 0, QStringLiteral(" px"), page);
        fl->addRow(i18n("Ending length:"), m_outLen);

        m_minPct = makeDoubleSlider(0.0, 100.0, 0, QStringLiteral("%"), page);
        fl->addRow(i18n("Minimum value:"), m_minPct);

        setConfigurationPage(page);

        connect(m_inEnabled, &QCheckBox::toggled, this, [this]() { m_inLen->setEnabled(m_inEnabled->isChecked()); emitSettingChanged(); });
        connect(m_inLen, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_outEnabled, &QCheckBox::toggled, this, [this]() { m_outLen->setEnabled(m_outEnabled->isChecked()); emitSettingChanged(); });
        connect(m_outLen, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_minPct, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_affectSize, &QCheckBox::toggled, this, [this]() { emitSettingChanged(); });
        connect(m_affectDensity, &QCheckBox::toggled, this, [this]() { emitSettingChanged(); });
    }

    void writeOptionSetting(KisPropertiesConfigurationSP setting) const override
    {
        setting->setProperty(QStringLiteral("Csp/TaperInEnabled"), m_inEnabled->isChecked());
        setting->setProperty(QStringLiteral("Csp/TaperInLength"), m_inLen->value());
        setting->setProperty(QStringLiteral("Csp/TaperOutEnabled"), m_outEnabled->isChecked());
        setting->setProperty(QStringLiteral("Csp/TaperOutLength"), m_outLen->value());
        setting->setProperty(QStringLiteral("Csp/TaperMinPercent"), m_minPct->value());
        setting->setProperty(QStringLiteral("Csp/TaperAffectsSize"), m_affectSize->isChecked());
        setting->setProperty(QStringLiteral("Csp/TaperAffectsDensity"), m_affectDensity->isChecked());
    }

    void readOptionSetting(const KisPropertiesConfigurationSP setting) override
    {
        KisCspBrushData d = KisCspBrushData::createDefault();
        d.read(setting.data());
        m_inEnabled->blockSignals(true); m_inEnabled->setChecked(d.taperInEnabled); m_inEnabled->blockSignals(false);
        m_inLen->blockSignals(true); m_inLen->setValue(d.taperInLength); m_inLen->blockSignals(false);
        m_inLen->setEnabled(d.taperInEnabled);
        m_outEnabled->blockSignals(true); m_outEnabled->setChecked(d.taperOutEnabled); m_outEnabled->blockSignals(false);
        m_outLen->blockSignals(true); m_outLen->setValue(d.taperOutLength); m_outLen->blockSignals(false);
        m_outLen->setEnabled(d.taperOutEnabled);
        m_minPct->blockSignals(true); m_minPct->setValue(d.taperMinPercent); m_minPct->blockSignals(false);
        m_affectSize->blockSignals(true); m_affectSize->setChecked(d.taperAffectsSize); m_affectSize->blockSignals(false);
        m_affectDensity->blockSignals(true); m_affectDensity->setChecked(d.taperAffectsDensity); m_affectDensity->blockSignals(false);
    }

    OptionalLodLimitationsReader lodLimitationsReader() const override { return std::nullopt; }

private:
    QCheckBox *m_inEnabled;
    KisDoubleSliderSpinBox *m_inLen;
    QCheckBox *m_outEnabled;
    KisDoubleSliderSpinBox *m_outLen;
    KisDoubleSliderSpinBox *m_minPct;
    QCheckBox *m_affectSize;
    QCheckBox *m_affectDensity;
};

// ---------------------------------------------------------------------------
// 10. Color jitter (CSP Sub Tool Detail: Color jitter)
// ---------------------------------------------------------------------------
class CspColorJitterOption : public KisPaintOpOption
{
public:
    CspColorJitterOption()
        : KisPaintOpOption(i18n("Color jitter"), KisPaintOpOption::COLOR, false)
    {
        QWidget *page = new QWidget();
        QFormLayout *fl = new QFormLayout(page);

        m_tipEnabled = new QCheckBox(i18n("Change brush tip color"), page);
        fl->addRow(QString(), m_tipEnabled);

        m_subMix = makeDoubleSlider(0.0, 100.0, 0, QStringLiteral("%"), page);
        m_subMixDyn = new KisCspDynamicsButton(i18n("Mix with sub color"), page);
        fl->addRow(i18n("Mix with sub color:"), makeSliderWithDynamics(m_subMix, m_subMixDyn, page));

        m_tipH = makeDoubleSlider(0.0, 180.0, 0, QString(), page);
        m_tipHDyn = new KisCspDynamicsButton(i18n("Hue"), page);
        fl->addRow(i18n("Hue:"), makeSliderWithDynamics(m_tipH, m_tipHDyn, page));

        m_tipS = makeDoubleSlider(0.0, 100.0, 0, QString(), page);
        m_tipSDyn = new KisCspDynamicsButton(i18n("Saturation"), page);
        fl->addRow(i18n("Saturation:"), makeSliderWithDynamics(m_tipS, m_tipSDyn, page));

        m_tipL = makeDoubleSlider(0.0, 100.0, 0, QString(), page);
        m_tipLDyn = new KisCspDynamicsButton(i18n("Luminosity"), page);
        fl->addRow(i18n("Luminosity:"), makeSliderWithDynamics(m_tipL, m_tipLDyn, page));

        fl->addRow(makeSectionDivider(page));

        m_strokeEnabled = new QCheckBox(i18n("Randomize per stroke"), page);
        fl->addRow(QString(), m_strokeEnabled);
        m_strokeH = makeDoubleSlider(0.0, 180.0, 0, QString(), page);
        m_strokeS = makeDoubleSlider(0.0, 100.0, 0, QString(), page);
        m_strokeL = makeDoubleSlider(0.0, 100.0, 0, QString(), page);
        fl->addRow(i18n("Stroke Hue:"), m_strokeH);
        fl->addRow(i18n("Stroke Saturation:"), m_strokeS);
        fl->addRow(i18n("Stroke Luminosity:"), m_strokeL);

        setConfigurationPage(page);

        auto syncEnabled = [this]() {
            const bool tEn = m_tipEnabled->isChecked();
            m_subMix->setEnabled(tEn); m_subMixDyn->setEnabled(tEn);
            m_tipH->setEnabled(tEn);   m_tipHDyn->setEnabled(tEn);
            m_tipS->setEnabled(tEn);   m_tipSDyn->setEnabled(tEn);
            m_tipL->setEnabled(tEn);   m_tipLDyn->setEnabled(tEn);
            const bool sEn = m_strokeEnabled->isChecked();
            m_strokeH->setEnabled(sEn);
            m_strokeS->setEnabled(sEn);
            m_strokeL->setEnabled(sEn);
        };

        connect(m_tipEnabled, &QCheckBox::toggled, this, [this, syncEnabled]() { syncEnabled(); emitSettingChanged(); });
        connect(m_subMix, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_subMixDyn, &KisCspDynamicsButton::dynamicsChanged, this, [this]() { emitSettingChanged(); });
        connect(m_tipH, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_tipHDyn, &KisCspDynamicsButton::dynamicsChanged, this, [this]() { emitSettingChanged(); });
        connect(m_tipS, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_tipSDyn, &KisCspDynamicsButton::dynamicsChanged, this, [this]() { emitSettingChanged(); });
        connect(m_tipL, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_tipLDyn, &KisCspDynamicsButton::dynamicsChanged, this, [this]() { emitSettingChanged(); });
        connect(m_strokeEnabled, &QCheckBox::toggled, this, [this, syncEnabled]() { syncEnabled(); emitSettingChanged(); });
        connect(m_strokeH, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_strokeS, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        connect(m_strokeL, QOverload<qreal>::of(&KisDoubleSliderSpinBox::valueChanged), this, [this]() { emitSettingChanged(); });
        syncEnabled();
    }

    void writeOptionSetting(KisPropertiesConfigurationSP setting) const override
    {
        setting->setProperty(QStringLiteral("Csp/JitterPerTipEnabled"), m_tipEnabled->isChecked());
        setting->setProperty(QStringLiteral("Csp/SubColorMix"), m_subMix->value());
        m_subMixDyn->dynamics().write(setting.data(), QStringLiteral("Csp/SubColorMixDyn/"));
        setting->setProperty(QStringLiteral("Csp/TipHueJitter"), m_tipH->value());
        m_tipHDyn->dynamics().write(setting.data(), QStringLiteral("Csp/TipHueDyn/"));
        setting->setProperty(QStringLiteral("Csp/TipSatJitter"), m_tipS->value());
        m_tipSDyn->dynamics().write(setting.data(), QStringLiteral("Csp/TipSatDyn/"));
        setting->setProperty(QStringLiteral("Csp/TipLumJitter"), m_tipL->value());
        m_tipLDyn->dynamics().write(setting.data(), QStringLiteral("Csp/TipLumDyn/"));
        setting->setProperty(QStringLiteral("Csp/JitterPerStrokeEnabled"), m_strokeEnabled->isChecked());
        setting->setProperty(QStringLiteral("Csp/StrokeHueJitter"), m_strokeH->value());
        setting->setProperty(QStringLiteral("Csp/StrokeSatJitter"), m_strokeS->value());
        setting->setProperty(QStringLiteral("Csp/StrokeLumJitter"), m_strokeL->value());
    }

    void readOptionSetting(const KisPropertiesConfigurationSP setting) override
    {
        KisCspBrushData d = KisCspBrushData::createDefault();
        d.read(setting.data());
        m_tipEnabled->blockSignals(true); m_tipEnabled->setChecked(d.jitterPerTipEnabled); m_tipEnabled->blockSignals(false);
        m_subMix->blockSignals(true); m_subMix->setValue(d.subColorMix); m_subMix->blockSignals(false);
        m_subMixDyn->setDynamics(d.subColorMixDynamics);
        m_tipH->blockSignals(true); m_tipH->setValue(d.tipHueJitter); m_tipH->blockSignals(false);
        m_tipHDyn->setDynamics(d.tipHueDynamics);
        m_tipS->blockSignals(true); m_tipS->setValue(d.tipSatJitter); m_tipS->blockSignals(false);
        m_tipSDyn->setDynamics(d.tipSatDynamics);
        m_tipL->blockSignals(true); m_tipL->setValue(d.tipLumJitter); m_tipL->blockSignals(false);
        m_tipLDyn->setDynamics(d.tipLumDynamics);
        m_strokeEnabled->blockSignals(true); m_strokeEnabled->setChecked(d.jitterPerStrokeEnabled); m_strokeEnabled->blockSignals(false);
        m_strokeH->blockSignals(true); m_strokeH->setValue(d.strokeHueJitter); m_strokeH->blockSignals(false);
        m_strokeS->blockSignals(true); m_strokeS->setValue(d.strokeSatJitter); m_strokeS->blockSignals(false);
        m_strokeL->blockSignals(true); m_strokeL->setValue(d.strokeLumJitter); m_strokeL->blockSignals(false);

        const bool tEn = d.jitterPerTipEnabled;
        m_subMix->setEnabled(tEn); m_subMixDyn->setEnabled(tEn);
        m_tipH->setEnabled(tEn);   m_tipHDyn->setEnabled(tEn);
        m_tipS->setEnabled(tEn);   m_tipSDyn->setEnabled(tEn);
        m_tipL->setEnabled(tEn);   m_tipLDyn->setEnabled(tEn);
        const bool sEn = d.jitterPerStrokeEnabled;
        m_strokeH->setEnabled(sEn);
        m_strokeS->setEnabled(sEn);
        m_strokeL->setEnabled(sEn);
    }

    OptionalLodLimitationsReader lodLimitationsReader() const override { return std::nullopt; }

private:
    QCheckBox *m_tipEnabled;
    KisDoubleSliderSpinBox *m_subMix;
    KisCspDynamicsButton *m_subMixDyn;
    KisDoubleSliderSpinBox *m_tipH;
    KisCspDynamicsButton *m_tipHDyn;
    KisDoubleSliderSpinBox *m_tipS;
    KisCspDynamicsButton *m_tipSDyn;
    KisDoubleSliderSpinBox *m_tipL;
    KisCspDynamicsButton *m_tipLDyn;
    QCheckBox *m_strokeEnabled;
    KisDoubleSliderSpinBox *m_strokeH;
    KisDoubleSliderSpinBox *m_strokeS;
    KisDoubleSliderSpinBox *m_strokeL;
};

} // namespace

KisCspPaintOpSettingsWidget::KisCspPaintOpSettingsWidget(QWidget *parent)
    : KisPaintOpSettingsWidget(parent)
{
    // CSP Sub Tool Detail sidebar categories in Clip Studio Paint's exact order:
    addPaintOpOption(new CspBrushSizeOption());
    addPaintOpOption(new CspInkOption());
    addPaintOpOption(new CspBrushTipOption());
    addPaintOpOption(new CspSprayOption());
    addPaintOpOption(new CspStrokeOption());
    addPaintOpOption(new CspTextureOption());
    addPaintOpOption(new CspDualBrushOption());
    addPaintOpOption(new CspWatercolorEdgeOption());
    addPaintOpOption(new CspTaperOption());
    addPaintOpOption(new CspColorJitterOption());
}

KisPropertiesConfigurationSP KisCspPaintOpSettingsWidget::configuration() const
{
    KisCspPaintOpSettings *config = new KisCspPaintOpSettings(resourcesInterface());
    config->setProperty("paintop", "cspbrush");
    writeConfiguration(config);
    return config;
}
