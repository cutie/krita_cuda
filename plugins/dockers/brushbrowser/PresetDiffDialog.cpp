/*
 *  SPDX-FileCopyrightText: 2026
 *  SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "PresetDiffDialog.h"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QColor>
#include <QDomDocument>
#include <QFont>
#include <QFrame>
#include <QHBoxLayout>
#include <QHash>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QSet>
#include <QTabWidget>
#include <QTextEdit>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>

namespace {

QString stripDoctype(const QString &raw)
{
    static const QRegularExpression kDoctypeRe(
        QStringLiteral("<!DOCTYPE[^>]*>"),
        QRegularExpression::CaseInsensitiveOption);
    QString s = raw;
    s.remove(kDoctypeRe);
    return s.trimmed();
}

QString fmtNumber(const QString &raw)
{
    const QString s = raw.trimmed();
    bool ok = false;
    const double v = s.toDouble(&ok);
    if (!ok || !std::isfinite(v)) {
        return s;
    }
    if (std::abs(v - std::round(v)) < 1e-6) {
        return QString::number(qRound64(v));
    }
    QString out = QString::number(v, 'f', 4);
    while (out.endsWith(QLatin1Char('0'))) {
        out.chop(1);
    }
    if (out.endsWith(QLatin1Char('.'))) {
        out.chop(1);
    }
    return out;
}

bool valuesEqual(const QString &a, const QString &b)
{
    if (a == b) {
        return true;
    }
    const QString sa = a.trimmed();
    const QString sb = b.trimmed();
    if (sa == sb) {
        return true;
    }
    bool okA = false;
    bool okB = false;
    const double fa = sa.toDouble(&okA);
    const double fb = sb.toDouble(&okB);
    if (okA && okB && std::isfinite(fa) && std::isfinite(fb)) {
        const double scale = std::max({1.0, std::abs(fa), std::abs(fb)});
        return std::abs(fa - fb) <= 1e-5 * scale;
    }
    return false;
}

QString formatCurve(const QString &raw)
{
    const QStringList pts = raw.trimmed().split(QLatin1Char(';'), Qt::SkipEmptyParts);
    if (pts.isEmpty()) {
        return QStringLiteral("(empty)");
    }
    QVector<QPair<QString, QString>> parsed;
    parsed.reserve(pts.size());
    for (const QString &pt : pts) {
        const QString p = pt.trimmed();
        if (p.isEmpty()) {
            continue;
        }
        const int comma = p.indexOf(QLatin1Char(','));
        if (comma >= 0) {
            parsed.append({fmtNumber(p.left(comma)), fmtNumber(p.mid(comma + 1))});
        } else {
            parsed.append({p, QString()});
        }
    }
    if (parsed.size() == 2
        && parsed[0].first == QStringLiteral("0") && parsed[0].second == QStringLiteral("0")
        && parsed[1].first == QStringLiteral("1") && parsed[1].second == QStringLiteral("1")) {
        return QStringLiteral("linear (0,0 → 1,1)");
    }
    QStringList formatted;
    for (const auto &pair : parsed) {
        if (!pair.second.isEmpty()) {
            formatted.append(QStringLiteral("(%1,%2)").arg(pair.first, pair.second));
        } else {
            formatted.append(pair.first);
        }
    }
    return formatted.join(QStringLiteral(" → "));
}

QString formatSensorXml(const QString &raw)
{
    const QString cleaned = stripDoctype(raw);
    if (cleaned.isEmpty()) {
        return {};
    }
    QDomDocument doc;
    if (!doc.setContent(cleaned)) {
        return raw.trimmed();
    }
    const QDomElement el = doc.documentElement();
    const QString sid = el.attribute(QStringLiteral("id"));

    auto describeElement = [](const QDomElement &elem, const QString &fallbackId) -> QString {
        const QString id = elem.attribute(QStringLiteral("id"), fallbackId);
        const QDomNamedNodeMap attrs = elem.attributes();
        QMap<QString, QString> sortedAttrs;
        for (int i = 0; i < attrs.count(); ++i) {
            const QDomAttr a = attrs.item(i).toAttr();
            if (a.name() != QStringLiteral("id")) {
                sortedAttrs.insert(a.name(), fmtNumber(a.value()));
            }
        }
        QString desc = id;
        if (!sortedAttrs.isEmpty()) {
            QStringList extras;
            for (auto it = sortedAttrs.constBegin(); it != sortedAttrs.constEnd(); ++it) {
                extras.append(it.key() + QLatin1Char('=') + it.value());
            }
            desc += QStringLiteral(" (%1)").arg(extras.join(QStringLiteral(", ")));
        }
        const QDomElement curveEl = elem.firstChildElement(QStringLiteral("curve"));
        if (!curveEl.isNull() && !curveEl.text().trimmed().isEmpty()) {
            desc += QStringLiteral(": ") + formatCurve(curveEl.text());
        }
        return desc;
    };

    if (sid == QStringLiteral("sensorslist")) {
        QStringList parts;
        QDomElement child = el.firstChildElement(QStringLiteral("ChildSensor"));
        while (!child.isNull()) {
            parts.append(describeElement(child, QStringLiteral("?")));
            child = child.nextSiblingElement(QStringLiteral("ChildSensor"));
        }
        return parts.isEmpty() ? QStringLiteral("sensorslist (none)") : parts.join(QStringLiteral("; "));
    }
    return describeElement(el, QStringLiteral("sensor"));
}

QMap<QString, QString> parseBrushDefinition(const QString &raw)
{
    QMap<QString, QString> out;
    const QString cleaned = stripDoctype(raw);
    if (cleaned.isEmpty()) {
        return out;
    }
    QDomDocument doc;
    if (!doc.setContent(cleaned)) {
        out.insert(QStringLiteral("Brush / Definition"), raw.trimmed());
        return out;
    }
    const QDomElement el = doc.documentElement();
    const QDomNamedNodeMap attrs = el.attributes();
    for (int i = 0; i < attrs.count(); ++i) {
        const QDomAttr a = attrs.item(i).toAttr();
        if (a.name() == QStringLiteral("BrushVersion")) {
            continue;
        }
        out.insert(QStringLiteral("Tip/") + a.name(), fmtNumber(a.value()));
    }
    QDomElement child = el.firstChildElement();
    while (!child.isNull()) {
        const QString tag = child.tagName();
        const QDomNamedNodeMap cAttrs = child.attributes();
        for (int i = 0; i < cAttrs.count(); ++i) {
            const QDomAttr a = cAttrs.item(i).toAttr();
            out.insert(QStringLiteral("Tip/%1/%2").arg(tag, a.name()), fmtNumber(a.value()));
        }
        child = child.nextSiblingElement();
    }
    return out;
}

const QStringList &optionalDynamics()
{
    static const QStringList kList = {
        QStringLiteral("Darken"),
        QStringLiteral("LightnessStrength"),
        QStringLiteral("Mirror"),
        QStringLiteral("Mix"),
        QStringLiteral("Rate"),
        QStringLiteral("Ratio"),
        QStringLiteral("Rotation"),
        QStringLiteral("Scatter"),
        QStringLiteral("Sharpness"),
        QStringLiteral("Softness"),
        QStringLiteral("Spacing"),
        QStringLiteral("h"),
        QStringLiteral("s"),
        QStringLiteral("v"),
    };
    return kList;
}

const QStringList &coreDynamics()
{
    static const QStringList kList = {
        QStringLiteral("Size"),
        QStringLiteral("Opacity"),
        QStringLiteral("Flow"),
    };
    return kList;
}

const QStringList &sensorSuffixes()
{
    static const QStringList kList = {
        QStringLiteral("Sensor"),
        QStringLiteral("UseCurve"),
        QStringLiteral("UseSameCurve"),
        QStringLiteral("Value"),
        QStringLiteral("commonCurve"),
        QStringLiteral("curveMode"),
    };
    return kList;
}

QString friendlyDynName(const QString &dyn)
{
    if (dyn == QStringLiteral("h")) return QStringLiteral("Hue");
    if (dyn == QStringLiteral("s")) return QStringLiteral("Saturation");
    if (dyn == QStringLiteral("v")) return QStringLiteral("Value");
    if (dyn == QStringLiteral("LightnessStrength")) return QStringLiteral("Lightness Strength");
    return dyn;
}

QPair<QString, QString> categorizeKey(const QString &key)
{
    if (key == QStringLiteral("Engine/paintopid") || key == QStringLiteral("paintop")) {
        return {QStringLiteral("Engine & General"),
                key == QStringLiteral("Engine/paintopid") ? QStringLiteral("Brush Engine") : QStringLiteral("PaintOp")};
    }
    if (key == QStringLiteral("CompositeOp")) return {QStringLiteral("Engine & General"), QStringLiteral("Blending Mode")};
    if (key == QStringLiteral("EraserMode")) return {QStringLiteral("Engine & General"), QStringLiteral("Eraser Mode")};
    if (key == QStringLiteral("PaintOpAction")) return {QStringLiteral("Engine & General"), QStringLiteral("Painting Mode")};
    if (key == QStringLiteral("ColorSource/Type")) return {QStringLiteral("Engine & General"), QStringLiteral("Color Source")};

    if (key.startsWith(QStringLiteral("PaintOpSettings/")) || key.startsWith(QStringLiteral("KisPrecisionOption/"))) {
        return {QStringLiteral("Engine & General"), key.section(QLatin1Char('/'), 1)};
    }
    if (key.startsWith(QStringLiteral("Tip/"))) {
        QString lbl = key.mid(4);
        lbl.replace(QLatin1Char('/'), QStringLiteral(" · "));
        return {QStringLiteral("Brush Tip"), lbl};
    }
    if (key.startsWith(QStringLiteral("MaskingBrush/"))) {
        QString lbl = key.mid(13);
        lbl.replace(QLatin1Char('/'), QStringLiteral(" · "));
        return {QStringLiteral("Masking Brush"), lbl};
    }
    if (key.startsWith(QStringLiteral("Texture/")) || key == QStringLiteral("PressureTexture/Strength/")) {
        QString lbl = key;
        lbl.replace(QStringLiteral("Texture/"), QString());
        lbl.replace(QLatin1Char('/'), QStringLiteral(" · "));
        return {QStringLiteral("Texture / Pattern"), lbl};
    }
    if (key.startsWith(QStringLiteral("Scattering/")) || key.startsWith(QStringLiteral("Scatter")) || key == QStringLiteral("PressureScatter")) {
        return {QStringLiteral("Dynamics: Scatter"), key};
    }
    if (key.startsWith(QStringLiteral("Sharpness/")) || key.startsWith(QStringLiteral("Sharpness")) || key == QStringLiteral("PressureSharpness")) {
        return {QStringLiteral("Dynamics: Sharpness"), key};
    }
    if (key.startsWith(QStringLiteral("Spacing/")) || key.startsWith(QStringLiteral("Spacing")) || key == QStringLiteral("PressureSpacing")) {
        return {QStringLiteral("Dynamics: Spacing"), key};
    }
    if (key == QStringLiteral("HorizontalMirrorEnabled") || key == QStringLiteral("VerticalMirrorEnabled")) {
        return {QStringLiteral("Dynamics: Mirror"), key};
    }

    const QStringList allDyn = coreDynamics() + optionalDynamics();
    for (const QString &dyn : allDyn) {
        const QString friendly = friendlyDynName(dyn);
        if (key == QStringLiteral("Pressure") + dyn) {
            return {QStringLiteral("Dynamics: ") + friendly, QStringLiteral("Enabled (%1)").arg(friendly)};
        }
        for (const QString &suf : sensorSuffixes()) {
            if (key == dyn + suf) {
                return {QStringLiteral("Dynamics: ") + friendly, suf};
            }
        }
    }
    return {QStringLiteral("Other"), key};
}

bool isInactiveInBoth(const QString &key, const QMap<QString, QString> &mapA, const QMap<QString, QString> &mapB)
{
    auto bothFalse = [&](const QString &k) {
        return mapA.value(k) == QStringLiteral("false") && mapB.value(k) == QStringLiteral("false");
    };

    if (key.startsWith(QStringLiteral("MaskingBrush/")) && key != QStringLiteral("MaskingBrush/Enabled")) {
        if (bothFalse(QStringLiteral("MaskingBrush/Enabled"))) return true;
    }
    if ((key.startsWith(QStringLiteral("Texture/")) && key != QStringLiteral("Texture/Pattern/Enabled"))
        || key == QStringLiteral("PressureTexture/Strength/")) {
        if (bothFalse(QStringLiteral("Texture/Pattern/Enabled"))) return true;
    }

    for (const QString &dyn : optionalDynamics()) {
        if (!bothFalse(QStringLiteral("Pressure") + dyn)) {
            continue;
        }
        for (const QString &suf : sensorSuffixes()) {
            if (key == dyn + suf) return true;
        }
        if (dyn == QStringLiteral("Scatter") && key.startsWith(QStringLiteral("Scattering/"))) return true;
        if (dyn == QStringLiteral("Sharpness") && key.startsWith(QStringLiteral("Sharpness/"))) return true;
        if (dyn == QStringLiteral("Spacing") && key.startsWith(QStringLiteral("Spacing/"))) return true;
        if (dyn == QStringLiteral("Mirror") && (key == QStringLiteral("HorizontalMirrorEnabled") || key == QStringLiteral("VerticalMirrorEnabled"))) return true;
    }

    const QStringList allDyn = coreDynamics() + optionalDynamics();
    for (const QString &dyn : allDyn) {
        if (bothFalse(dyn + QStringLiteral("UseCurve"))) {
            if (key == dyn + QStringLiteral("Sensor")
                || key == dyn + QStringLiteral("commonCurve")
                || key == dyn + QStringLiteral("curveMode")
                || key == dyn + QStringLiteral("UseSameCurve")) {
                return true;
            }
        }
    }
    return false;
}

int categoryOrder(const QString &cat)
{
    static const QHash<QString, int> kOrder = {
        {QStringLiteral("Engine & General"), 0},
        {QStringLiteral("Brush Tip"), 1},
        {QStringLiteral("Dynamics: Size"), 2},
        {QStringLiteral("Dynamics: Opacity"), 3},
        {QStringLiteral("Dynamics: Flow"), 4},
        {QStringLiteral("Dynamics: Rotation"), 5},
        {QStringLiteral("Dynamics: Spacing"), 6},
        {QStringLiteral("Dynamics: Scatter"), 7},
        {QStringLiteral("Dynamics: Ratio"), 8},
        {QStringLiteral("Dynamics: Softness"), 9},
        {QStringLiteral("Dynamics: Sharpness"), 10},
        {QStringLiteral("Texture / Pattern"), 20},
        {QStringLiteral("Masking Brush"), 25},
        {QStringLiteral("Other"), 99},
    };
    return kOrder.value(cat, 50);
}

} // namespace

namespace PresetDiffEngine {

QMap<QString, QString> parsePresetXml(const QString &xmlText)
{
    QMap<QString, QString> params;
    const QString cleaned = stripDoctype(xmlText);
    if (cleaned.isEmpty()) {
        return params;
    }
    QDomDocument doc;
    if (!doc.setContent(cleaned)) {
        params.insert(QStringLiteral("raw_xml"), xmlText.trimmed());
        return params;
    }
    const QDomElement root = doc.documentElement();
    const QString paintop = root.attribute(QStringLiteral("paintopid"));
    if (!paintop.isEmpty()) {
        params.insert(QStringLiteral("Engine/paintopid"), paintop);
    }

    QDomElement p = root.firstChildElement(QStringLiteral("param"));
    while (!p.isNull()) {
        const QString name = p.attribute(QStringLiteral("name")).trimmed();
        const QString val = p.text().trimmed();
        if (!name.isEmpty()) {
            if (name == QStringLiteral("brush_definition")) {
                const auto sub = parseBrushDefinition(val);
                for (auto it = sub.constBegin(); it != sub.constEnd(); ++it) {
                    params.insert(it.key(), it.value());
                }
            } else if (name == QStringLiteral("MaskingBrush/Preset/brush_definition")) {
                const auto sub = parseBrushDefinition(val);
                for (auto it = sub.constBegin(); it != sub.constEnd(); ++it) {
                    params.insert(QStringLiteral("MaskingBrush/Preset/") + it.key(), it.value());
                }
            } else if (name == QStringLiteral("PaintOpAction")) {
                if (val == QStringLiteral("1")) params.insert(name, QStringLiteral("Build-up (1)"));
                else if (val == QStringLiteral("2")) params.insert(name, QStringLiteral("Wash (2)"));
                else params.insert(name, val);
            } else if (name.endsWith(QStringLiteral("Sensor")) && val.contains(QStringLiteral("<params"))) {
                params.insert(name, formatSensorXml(val));
            } else if (name.endsWith(QStringLiteral("commonCurve")) && val.contains(QLatin1Char(';'))) {
                params.insert(name, formatCurve(val));
            } else {
                params.insert(name, fmtNumber(val));
            }
        }
        p = p.nextSiblingElement(QStringLiteral("param"));
    }
    return params;
}

QVector<PresetDiffRow> diffPresetXml(const QString &xmlA, const QString &xmlB)
{
    const QMap<QString, QString> mapA = parsePresetXml(xmlA);
    const QMap<QString, QString> mapB = parsePresetXml(xmlB);

    QSet<QString> keySet;
    for (auto it = mapA.constBegin(); it != mapA.constEnd(); ++it) keySet.insert(it.key());
    for (auto it = mapB.constBegin(); it != mapB.constEnd(); ++it) keySet.insert(it.key());
    QStringList allKeys = keySet.values();
    std::sort(allKeys.begin(), allKeys.end());

    QVector<PresetDiffRow> rows;
    rows.reserve(allKeys.size());
    for (const QString &key : allKeys) {
        if (key == QStringLiteral("paintop")
            && mapA.value(QStringLiteral("paintop")) == mapA.value(QStringLiteral("Engine/paintopid"))
            && mapB.value(QStringLiteral("paintop")) == mapB.value(QStringLiteral("Engine/paintopid"))) {
            continue;
        }
        PresetDiffRow r;
        r.key = key;
        r.hasA = mapA.contains(key);
        r.hasB = mapB.contains(key);
        r.valA = mapA.value(key);
        r.valB = mapB.value(key);
        if (!r.hasA) {
            r.status = PresetDiffRow::OnlyB;
        } else if (!r.hasB) {
            r.status = PresetDiffRow::OnlyA;
        } else if (valuesEqual(r.valA, r.valB)) {
            r.status = PresetDiffRow::Same;
        } else {
            r.status = PresetDiffRow::Changed;
        }
        const auto catLabel = categorizeKey(key);
        r.category = catLabel.first;
        r.label = catLabel.second;
        r.inactive = isInactiveInBoth(key, mapA, mapB);
        rows.append(std::move(r));
    }

    std::sort(rows.begin(), rows.end(), [](const PresetDiffRow &a, const PresetDiffRow &b) {
        const int oa = categoryOrder(a.category);
        const int ob = categoryOrder(b.category);
        if (oa != ob) return oa < ob;
        if (a.category != b.category) return a.category < b.category;
        return a.label.toLower() < b.label.toLower();
    });
    return rows;
}

QString formatDiffText(const QString &nameA,
                       const QString &nameB,
                       const QVector<PresetDiffRow> &rows,
                       bool includeInactive)
{
    QStringList lines;
    lines.append(QStringLiteral("Preset Diff: %1  vs  %2").arg(nameA, nameB));

    QVector<const PresetDiffRow *> diffs;
    for (const auto &r : rows) {
        if (r.status != PresetDiffRow::Same && (includeInactive || !r.inactive)) {
            diffs.append(&r);
        }
    }
    if (diffs.isEmpty()) {
        lines.append(QStringLiteral("  (No differences)"));
        return lines.join(QLatin1Char('\n'));
    }
    QString lastCat;
    for (const PresetDiffRow *r : diffs) {
        if (r->category != lastCat) {
            lines.append(QStringLiteral("\n[%1]").arg(r->category));
            lastCat = r->category;
        }
        const QString va = r->hasA ? r->valA : QStringLiteral("—");
        const QString vb = r->hasB ? r->valB : QStringLiteral("—");
        lines.append(QStringLiteral("  %1:  %2   |   %3").arg(r->label, va, vb));
    }
    return lines.join(QLatin1Char('\n'));
}

} // namespace PresetDiffEngine

// ------------------------------------------------------------------
// PresetDiffDialog
// ------------------------------------------------------------------

PresetDiffDialog::PresetDiffDialog(const QString &nameA,
                                   const QString &nameB,
                                   const QString &xmlA,
                                   const QString &xmlB,
                                   const QPixmap &pixA,
                                   const QPixmap &pixB,
                                   QWidget *parent)
    : QDialog(parent)
    , m_nameA(nameA)
    , m_nameB(nameB)
    , m_xmlA(xmlA)
    , m_xmlB(xmlB)
    , m_pixA(pixA)
    , m_pixB(pixB)
    , m_rows(PresetDiffEngine::diffPresetXml(xmlA, xmlB))
{
    setAttribute(Qt::WA_DeleteOnClose, true);
    resize(780, 560);
    buildUi();
    rebuildTree();
}

void PresetDiffDialog::buildUi()
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(10, 10, 10, 10);
    layout->setSpacing(8);

    auto *header = new QFrame(this);
    auto *headerLayout = new QHBoxLayout(header);
    headerLayout->setContentsMargins(6, 4, 6, 4);
    headerLayout->setSpacing(10);

    m_thumbA = new QLabel(header);
    m_thumbA->setFixedSize(56, 56);
    m_thumbA->setAlignment(Qt::AlignCenter);
    m_labelA = new QLabel(header);
    m_labelA->setWordWrap(true);

    auto *btnSwap = new QPushButton(QStringLiteral("⇄ Swap"), header);
    btnSwap->setFixedWidth(76);
    connect(btnSwap, &QPushButton::clicked, this, &PresetDiffDialog::swapSides);

    m_thumbB = new QLabel(header);
    m_thumbB->setFixedSize(56, 56);
    m_thumbB->setAlignment(Qt::AlignCenter);
    m_labelB = new QLabel(header);
    m_labelB->setWordWrap(true);

    headerLayout->addWidget(m_thumbA);
    headerLayout->addWidget(m_labelA, 1);
    headerLayout->addWidget(btnSwap);
    headerLayout->addWidget(m_thumbB);
    headerLayout->addWidget(m_labelB, 1);
    layout->addWidget(header);

    auto *controls = new QHBoxLayout();
    controls->setSpacing(8);
    m_filterEdit = new QLineEdit(this);
    m_filterEdit->setPlaceholderText(QStringLiteral("Filter settings…"));
    m_filterEdit->setClearButtonEnabled(true);
    connect(m_filterEdit, &QLineEdit::textChanged, this, &PresetDiffDialog::rebuildTree);

    m_chkShowInactive = new QCheckBox(QStringLiteral("Show inactive params"), this);
    connect(m_chkShowInactive, &QCheckBox::toggled, this, &PresetDiffDialog::rebuildTree);

    m_chkShowSame = new QCheckBox(QStringLiteral("Show identical"), this);
    connect(m_chkShowSame, &QCheckBox::toggled, this, &PresetDiffDialog::rebuildTree);

    controls->addWidget(m_filterEdit, 1);
    controls->addWidget(m_chkShowInactive);
    controls->addWidget(m_chkShowSame);
    layout->addLayout(controls);

    m_tabs = new QTabWidget(this);

    m_tree = new QTreeWidget(this);
    m_tree->setColumnCount(3);
    m_tree->setAlternatingRowColors(true);
    m_tree->setRootIsDecorated(true);
    m_tree->setWordWrap(true);
    QHeaderView *hdr = m_tree->header();
    hdr->setSectionResizeMode(0, QHeaderView::Interactive);
    hdr->setSectionResizeMode(1, QHeaderView::Stretch);
    hdr->setSectionResizeMode(2, QHeaderView::Stretch);
    m_tree->setColumnWidth(0, 210);
    m_tabs->addTab(m_tree, QStringLiteral("Differences"));

    auto *rawTab = new QWidget(this);
    auto *rawLayout = new QHBoxLayout(rawTab);
    rawLayout->setContentsMargins(4, 4, 4, 4);
    m_rawA = new QTextEdit(rawTab);
    m_rawA->setReadOnly(true);
    m_rawB = new QTextEdit(rawTab);
    m_rawB->setReadOnly(true);
    QFont mono(QStringLiteral("monospace"));
    mono.setPointSize(8);
    m_rawA->setFont(mono);
    m_rawB->setFont(mono);
    rawLayout->addWidget(m_rawA);
    rawLayout->addWidget(m_rawB);
    m_tabs->addTab(rawTab, QStringLiteral("Raw XML"));

    layout->addWidget(m_tabs, 1);

    auto *footer = new QHBoxLayout();
    m_summaryLabel = new QLabel(this);
    auto *btnCopy = new QPushButton(QStringLiteral("Copy Diff"), this);
    connect(btnCopy, &QPushButton::clicked, this, &PresetDiffDialog::copyDiff);
    auto *btnClose = new QPushButton(QStringLiteral("Close"), this);
    connect(btnClose, &QPushButton::clicked, this, &QDialog::accept);

    footer->addWidget(m_summaryLabel, 1);
    footer->addWidget(btnCopy);
    footer->addWidget(btnClose);
    layout->addLayout(footer);

    updateHeaders();
}

void PresetDiffDialog::updateHeaders()
{
    setWindowTitle(QStringLiteral("Compare Presets: %1 vs %2").arg(m_nameA, m_nameB));
    m_labelA->setText(QStringLiteral("<b>A:</b> %1").arg(m_nameA.toHtmlEscaped()));
    m_labelB->setText(QStringLiteral("<b>B:</b> %1").arg(m_nameB.toHtmlEscaped()));
    if (!m_pixA.isNull()) {
        m_thumbA->setPixmap(m_pixA.scaled(52, 52, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    }
    if (!m_pixB.isNull()) {
        m_thumbB->setPixmap(m_pixB.scaled(52, 52, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    }
    m_tree->setHeaderLabels({QStringLiteral("Setting"),
                             QStringLiteral("A: %1").arg(m_nameA),
                             QStringLiteral("B: %1").arg(m_nameB)});
    m_rawA->setPlainText(m_xmlA);
    m_rawB->setPlainText(m_xmlB);
}

void PresetDiffDialog::swapSides()
{
    std::swap(m_nameA, m_nameB);
    std::swap(m_xmlA, m_xmlB);
    std::swap(m_pixA, m_pixB);
    m_rows = PresetDiffEngine::diffPresetXml(m_xmlA, m_xmlB);
    updateHeaders();
    rebuildTree();
}

void PresetDiffDialog::rebuildTree()
{
    m_tree->clear();
    const QString query = m_filterEdit->text().trimmed().toLower();
    const QStringList tokens = query.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    const bool showInactive = m_chkShowInactive->isChecked();
    const bool showSame = m_chkShowSame->isChecked();

    int activeDiffs = 0;
    int hiddenInactiveDiffs = 0;
    int sameCount = 0;
    for (const auto &r : m_rows) {
        if (r.status == PresetDiffRow::Same) {
            ++sameCount;
        } else if (r.inactive) {
            ++hiddenInactiveDiffs;
        } else {
            ++activeDiffs;
        }
    }

    QHash<QString, QTreeWidgetItem *> catItems;
    int shown = 0;

    const QColor colorChangedA(120, 88, 35, 70);
    const QColor colorChangedB(45, 95, 130, 75);
    const QColor colorOnlyA(135, 50, 50, 75);
    const QColor colorOnlyB(45, 115, 65, 75);
    const QColor colorMuted(145, 150, 160);

    for (const auto &r : m_rows) {
        if (!showSame && r.status == PresetDiffRow::Same) continue;
        if (!showInactive && r.inactive) continue;
        if (!tokens.isEmpty()) {
            const QString hay = (r.category + QLatin1Char(' ') + r.label + QLatin1Char(' ')
                                 + r.key + QLatin1Char(' ') + r.valA + QLatin1Char(' ') + r.valB)
                                    .toLower();
            bool ok = true;
            for (const QString &tok : tokens) {
                if (!hay.contains(tok)) {
                    ok = false;
                    break;
                }
            }
            if (!ok) continue;
        }

        QTreeWidgetItem *parent = catItems.value(r.category, nullptr);
        if (!parent) {
            parent = new QTreeWidgetItem(m_tree, {r.category, QString(), QString()});
            QFont f = parent->font(0);
            f.setBold(true);
            parent->setFont(0, f);
            parent->setFirstColumnSpanned(true);
            catItems.insert(r.category, parent);
        }

        const QString va = r.hasA ? r.valA : QStringLiteral("—");
        const QString vb = r.hasB ? r.valB : QStringLiteral("—");
        const QString lbl = r.inactive ? QStringLiteral("%1 (inactive)").arg(r.label) : r.label;
        auto *item = new QTreeWidgetItem(parent, {lbl, va, vb});
        item->setToolTip(0, r.key);
        item->setToolTip(1, va);
        item->setToolTip(2, vb);

        if (r.status == PresetDiffRow::Changed) {
            item->setBackground(1, colorChangedA);
            item->setBackground(2, colorChangedB);
        } else if (r.status == PresetDiffRow::OnlyA) {
            item->setBackground(1, colorOnlyA);
            item->setForeground(2, colorMuted);
        } else if (r.status == PresetDiffRow::OnlyB) {
            item->setForeground(1, colorMuted);
            item->setBackground(2, colorOnlyB);
        } else {
            for (int col = 0; col < 3; ++col) {
                item->setForeground(col, colorMuted);
            }
        }
        ++shown;
    }

    m_tree->expandAll();

    QString summary;
    if (activeDiffs == 0 && hiddenInactiveDiffs == 0) {
        summary = QStringLiteral("Identical presets (%1 parameters match).").arg(sameCount);
    } else {
        QStringList parts;
        parts.append(QStringLiteral("%1 active difference%2").arg(activeDiffs).arg(activeDiffs == 1 ? QString() : QStringLiteral("s")));
        if (hiddenInactiveDiffs > 0) {
            parts.append(QStringLiteral("%1 inactive").arg(hiddenInactiveDiffs));
        }
        parts.append(QStringLiteral("%1 identical").arg(sameCount));
        summary = parts.join(QStringLiteral(" · "));
        if (!query.isEmpty()) {
            summary += QStringLiteral(" · showing %1").arg(shown);
        }
    }
    m_summaryLabel->setText(summary);
}

void PresetDiffDialog::copyDiff()
{
    const QString text = PresetDiffEngine::formatDiffText(
        m_nameA, m_nameB, m_rows, m_chkShowInactive->isChecked());
    if (QClipboard *cb = QApplication::clipboard()) {
        cb->setText(text);
        m_summaryLabel->setText(QStringLiteral("Copied diff to clipboard."));
    }
}
