/*
 * SPDX-FileCopyrightText: 2026 Krita Contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "KisSutImportHelper.h"

#include "KisSutParser.h"
#include "KisSutToKritaConverter.h"

#include <KisCursorOverrideLock.h>
#include <KisResourceModel.h>
#include <KisResourceTypes.h>
#include <KisTagModel.h>
#include <KoDialog.h>

#include <QCheckBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QStandardPaths>
#include <QVBoxLayout>

#include <klocalizedstring.h>

namespace {

class SutBrushPickerDialog : public KoDialog
{
public:
    SutBrushPickerDialog(const QString &sourceName,
                         const QVector<KisSutBrush> &brushes,
                         QWidget *parent)
        : KoDialog(parent)
    {
        setCaption(i18n("Select Clip Studio Brushes to Import — %1", sourceName));
        setButtons(Ok | Cancel);
        setDefaultButton(Ok);

        QWidget *page = new QWidget(this);
        QVBoxLayout *layout = new QVBoxLayout(page);

        QLabel *info = new QLabel(
            i18n("Found %1 brushes in %2. Choose which ones to convert and import into Krita:",
                 brushes.size(),
                 sourceName),
            page);
        info->setWordWrap(true);
        layout->addWidget(info);

        QHBoxLayout *topBar = new QHBoxLayout();
        m_filterEdit = new QLineEdit(page);
        m_filterEdit->setPlaceholderText(i18n("Filter by brush or group name..."));
        m_filterEdit->setClearButtonEnabled(true);
        topBar->addWidget(m_filterEdit, 1);

        QPushButton *btnAll = new QPushButton(i18n("Select Visible"), page);
        QPushButton *btnNone = new QPushButton(i18n("Clear Visible"), page);
        topBar->addWidget(btnAll);
        topBar->addWidget(btnNone);
        layout->addLayout(topBar);

        m_list = new QListWidget(page);
        m_list->setMinimumSize(460, 360);
        for (int i = 0; i < brushes.size(); ++i) {
            const KisSutBrush &b = brushes[i];
            QString label = b.groupName.isEmpty()
                ? b.name
                : QStringLiteral("[%1] %2").arg(b.groupName, b.name);
            QStringList tags;
            if (b.useWaterColor) {
                tags << QStringLiteral("Color Smudge");
            }
            if (!b.tipImages.isEmpty()) {
                tags << (b.tipImages.size() > 1
                             ? QStringLiteral("%1 tips").arg(b.tipImages.size())
                             : QStringLiteral("tip"));
            }
            if (b.hasTexture) {
                tags << QStringLiteral("texture");
            }
            if (b.dualEnabled) {
                tags << QStringLiteral("dual");
            }
            if (!tags.isEmpty()) {
                label += QStringLiteral("  (%1)").arg(tags.join(QStringLiteral(", ")));
            }

            QListWidgetItem *item = new QListWidgetItem(label, m_list);
            item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
            // Default checked for small packs (<= 20), unchecked for full EditImageTool.todb
            item->setCheckState(brushes.size() <= 20 ? Qt::Checked : Qt::Unchecked);
            item->setData(Qt::UserRole, i);
        }
        layout->addWidget(m_list, 1);

        setMainWidget(page);

        connect(m_filterEdit, &QLineEdit::textChanged, this, [this](const QString &text) {
            const QString needle = text.trimmed();
            for (int r = 0; r < m_list->count(); ++r) {
                QListWidgetItem *it = m_list->item(r);
                const bool visible = needle.isEmpty() || it->text().contains(needle, Qt::CaseInsensitive);
                it->setHidden(!visible);
            }
        });

        connect(btnAll, &QPushButton::clicked, this, [this]() {
            for (int r = 0; r < m_list->count(); ++r) {
                QListWidgetItem *it = m_list->item(r);
                if (!it->isHidden()) {
                    it->setCheckState(Qt::Checked);
                }
            }
        });

        connect(btnNone, &QPushButton::clicked, this, [this]() {
            for (int r = 0; r < m_list->count(); ++r) {
                QListWidgetItem *it = m_list->item(r);
                if (!it->isHidden()) {
                    it->setCheckState(Qt::Unchecked);
                }
            }
        });
    }

    QVector<int> selectedIndices() const
    {
        QVector<int> indices;
        for (int r = 0; r < m_list->count(); ++r) {
            QListWidgetItem *it = m_list->item(r);
            if (it->checkState() == Qt::Checked) {
                indices.append(it->data(Qt::UserRole).toInt());
            }
        }
        return indices;
    }

private:
    QLineEdit *m_filterEdit = nullptr;
    QListWidget *m_list = nullptr;
};

void showImportSummaryDialog(QWidget *parent, const KisSutImportSummary &summary)
{
    if (!parent && summary.importedCount == 0 && summary.errors.isEmpty()) {
        return;
    }

    KoDialog dlg(parent);
    dlg.setCaption(i18n("Clip Studio Brush Import Complete"));
    dlg.setButtons(KoDialog::Ok);

    QWidget *w = new QWidget(&dlg);
    QVBoxLayout *layout = new QVBoxLayout(w);

    QLabel *headline = new QLabel(
        i18n("Imported %1 brush preset(s) into Krita (tagged \"Clip Studio\").", summary.importedCount),
        w);
    headline->setWordWrap(true);
    layout->addWidget(headline);

    if (!summary.errors.isEmpty() || !summary.warnings.isEmpty()) {
        QPlainTextEdit *details = new QPlainTextEdit(w);
        details->setReadOnly(true);
        details->setMinimumSize(440, 180);

        if (!summary.errors.isEmpty()) {
            details->appendPlainText(i18n("Errors:"));
            for (const QString &e : summary.errors) {
                details->appendPlainText(QStringLiteral("  • ") + e);
            }
            details->appendPlainText(QString());
        }
        if (!summary.warnings.isEmpty()) {
            details->appendPlainText(i18n("Notes / Approximations:"));
            QStringList uniqueWarnings = summary.warnings;
            uniqueWarnings.removeDuplicates();
            for (const QString &warn : uniqueWarnings) {
                details->appendPlainText(QStringLiteral("  • ") + warn);
            }
        }
        layout->addWidget(details);
    }

    dlg.setMainWidget(w);
    dlg.exec();
}

} // namespace

void KisSutImportHelper::importWithFileDialog(QWidget *parent)
{
    const QString defaultDir = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
    const QStringList files = QFileDialog::getOpenFileNames(
        parent,
        i18n("Import Clip Studio Paint Brushes"),
        defaultDir,
        i18n("Clip Studio Paint Brushes (*.sut *.todb);;Sub Tool Files (*.sut);;CSP Tool Databases (*.todb);;All Files (*)"));

    if (files.isEmpty()) {
        return;
    }

    const KisSutImportSummary summary = importFiles(files, parent, true);
    if (summary.importedCount > 0 || !summary.errors.isEmpty()) {
        showImportSummaryDialog(parent, summary);
    }
}

KisSutImportSummary KisSutImportHelper::importFiles(const QStringList &filePaths,
                                                    QWidget *parent,
                                                    bool interactive)
{
    KisSutImportSummary summary;
    if (filePaths.isEmpty()) {
        return summary;
    }

    KisResourceModel brushModel(ResourceType::Brushes);
    KisResourceModel patternModel(ResourceType::Patterns);
    KisResourceModel presetModel(ResourceType::PaintOpPresets);
    QVector<KoResourceSP> importedPresets;

    for (const QString &filePath : filePaths) {
        KisSutParseResult parsed;
        {
            KisCursorOverrideLock lock(Qt::BusyCursor);
            parsed = KisSutParser::parseFile(filePath);
        }

        if (!parsed.ok) {
            summary.failedCount++;
            summary.errors << QStringLiteral("%1: %2").arg(QFileInfo(filePath).fileName(), parsed.errorMessage);
            continue;
        }
        summary.warnings << parsed.warnings;

        QVector<int> chosenIndices;
        if (interactive && parsed.brushes.size() > 1) {
            SutBrushPickerDialog picker(QFileInfo(filePath).fileName(), parsed.brushes, parent);
            if (picker.exec() != QDialog::Accepted) {
                summary.skippedCount += parsed.brushes.size();
                continue;
            }
            chosenIndices = picker.selectedIndices();
            if (chosenIndices.isEmpty()) {
                summary.skippedCount += parsed.brushes.size();
                continue;
            }
        } else {
            chosenIndices.reserve(parsed.brushes.size());
            for (int i = 0; i < parsed.brushes.size(); ++i) {
                chosenIndices.append(i);
            }
        }

        KisCursorOverrideLock lock(Qt::BusyCursor);
        for (int idx : chosenIndices) {
            if (idx < 0 || idx >= parsed.brushes.size()) {
                continue;
            }
            const KisSutBrush &sutBrush = parsed.brushes[idx];
            KisSutConvertedBrush conv = KisSutToKritaConverter::convert(sutBrush);
            if (!conv.ok || !conv.preset) {
                summary.failedCount++;
                summary.errors << QStringLiteral("%1: %2").arg(sutBrush.name, conv.errorMessage);
                continue;
            }
            summary.warnings << conv.warnings;

            // Register extracted brush tips and paper patterns first so the preset links cleanly
            for (const KisBrushSP &tip : conv.extractedBrushes) {
                brushModel.addResource(tip, QString());
            }
            for (const KoPatternSP &pat : conv.extractedPatterns) {
                patternModel.addResource(pat, QString());
            }

            if (presetModel.addResource(conv.preset, QString())) {
                summary.importedCount++;
                summary.importedNames << conv.preset->name();
                importedPresets.append(conv.preset);
            } else {
                summary.failedCount++;
                summary.errors << QStringLiteral("%1: Failed to save preset into Krita resource storage.").arg(sutBrush.name);
            }
        }
    }

    // Tag all newly imported presets under "Clip Studio" for instant filtering in Brush Presets docker
    if (!importedPresets.isEmpty()) {
        KisTagModel tagModel(ResourceType::PaintOpPresets);
        tagModel.addTag(QStringLiteral("Clip Studio"), true, importedPresets);
    }

    return summary;
}
