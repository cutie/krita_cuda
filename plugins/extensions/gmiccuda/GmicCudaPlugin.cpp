/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "GmicCudaPlugin.h"

#include <KisGpuGmicOps.h>
#include <KisViewManager.h>
#include <KoCompositeOpRegistry.h>
#include <kis_action.h>
#include <kis_action_manager.h>
#include <kis_image.h>
#include <kis_node.h>
#include <kis_paint_device.h>
#include <kis_painter.h>
#include <kis_processing_applicator.h>
#include <kis_selection.h>
#include <kis_transaction.h>
#include <klocalizedstring.h>
#include <kpluginfactory.h>
#include <kundo2command.h>

#include <QApplication>
#include <QCheckBox>
#include <QDialog>
#include <QDir>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QFile>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollArea>
#include <QSlider>
#include <QSplitter>
#include <QStandardPaths>
#include <QVBoxLayout>
#include <cmath>

namespace {

struct GmicFavoriteEntry {
    QString name;
    QString command;
    QStringList defaultParams;
    bool cudaSupported = false;
};

QVector<GmicFavoriteEntry> loadGmicFavorites()
{
    QVector<GmicFavoriteEntry> out;
    QStringList candidates = {
        QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + QStringLiteral("/krita/gmic/gmic_qt_faves.json"),
        QStandardPaths::writableLocation(QStandardPaths::ConfigLocation) + QStringLiteral("/gmic/gmic_qt_faves.json"),
        QDir::homePath() + QStringLiteral("/.config/gmic/gmic_qt_faves.json"),
    };
    QFile file;
    for (const QString &path : candidates) {
        if (QFile::exists(path)) {
            file.setFileName(path);
            break;
        }
    }
    if (file.fileName().isEmpty() || !file.open(QIODevice::ReadOnly)) {
        // Fallback: expose all built-in CUDA filters directly
        for (const auto &info : KisGpuGmicOps::supportedFilters()) {
            GmicFavoriteEntry e;
            e.name = info.displayName;
            e.command = info.command;
            e.cudaSupported = true;
            out.append(e);
        }
        return out;
    }

    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
    if (doc.isArray()) {
        for (const QJsonValue &v : doc.array()) {
            const QJsonObject obj = v.toObject();
            GmicFavoriteEntry e;
            e.name = obj.value(QStringLiteral("Name")).toString();
            e.command = obj.value(QStringLiteral("command")).toString();
            const QJsonArray arr = obj.value(QStringLiteral("defaultParameters")).toArray();
            for (const QJsonValue &pv : arr) {
                e.defaultParams.append(pv.toString());
            }
            e.cudaSupported = KisGpuGmicOps::isCommandSupported(e.command);
            if (!e.name.isEmpty() && !e.command.isEmpty()) {
                out.append(e);
            }
        }
    }
    return out;
}

class GmicCudaApplyCommand : public KUndo2Command
{
public:
    GmicCudaApplyCommand(KisNodeSP node,
                         KisSelectionSP selection,
                         const QRect &rect,
                         const QString &command,
                         const QVector<float> &params)
        : KUndo2Command(kundo2_i18n("G'MIC CUDA: %1", command))
        , m_node(node)
        , m_selection(selection)
        , m_rect(rect)
        , m_command(command)
        , m_params(params)
    {
    }

    ~GmicCudaApplyCommand() override
    {
        delete m_txCmd;
    }

    void redo() override
    {
        if (m_txCmd) {
            m_txCmd->redo();
            if (m_node) m_node->setDirty(m_rect);
            return;
        }
        if (!m_node || !m_node->paintDevice() || m_rect.isEmpty()) return;
        KisPaintDeviceSP dev = m_node->paintDevice();
        KisTransaction tx(dev);
        if (m_selection) {
            KisPaintDeviceSP tmp = new KisPaintDevice(dev->colorSpace());
            if (KisGpuGmicOps::applyFilterToDevice(dev, tmp, m_rect, m_command, m_params)) {
                KisPainter painter(dev, m_selection);
                painter.setCompositeOpId(COMPOSITE_COPY);
                painter.bitBlt(m_rect.topLeft(), tmp, m_rect);
            }
        } else {
            KisGpuGmicOps::applyFilterToDevice(dev, dev, m_rect, m_command, m_params);
        }
        m_txCmd = tx.endAndTake();
        m_node->setDirty(m_rect);
    }

    void undo() override
    {
        if (m_txCmd) {
            m_txCmd->undo();
            if (m_node) m_node->setDirty(m_rect);
        }
    }

private:
    KisNodeSP m_node;
    KisSelectionSP m_selection;
    QRect m_rect;
    QString m_command;
    QVector<float> m_params;
    KUndo2Command *m_txCmd = nullptr;
};

class GmicCudaDialog : public QDialog
{
public:
    GmicCudaDialog(KisViewManager *viewManager,
                   const QImage &previewSrc,
                   QWidget *parent = nullptr)
        : QDialog(parent)
        , m_viewManager(viewManager)
        , m_previewSrc(previewSrc)
    {
        setWindowTitle(i18n("G'MIC CUDA Favorites"));
        resize(1080, 680);

        m_favorites = loadGmicFavorites();

        auto *root = new QVBoxLayout(this);
        auto *splitter = new QSplitter(Qt::Horizontal, this);

        // --- Left: favorites list ---
        auto *leftPane = new QWidget(splitter);
        auto *leftLay = new QVBoxLayout(leftPane);
        leftLay->setContentsMargins(0, 0, 0, 0);

        m_searchEdit = new QLineEdit(leftPane);
        m_searchEdit->setPlaceholderText(i18n("Search favorites..."));
        leftLay->addWidget(m_searchEdit);

        m_cudaOnlyCheck = new QCheckBox(i18n("CUDA-accelerated only"), leftPane);
        m_cudaOnlyCheck->setChecked(true);
        leftLay->addWidget(m_cudaOnlyCheck);

        m_listWidget = new QListWidget(leftPane);
        leftLay->addWidget(m_listWidget, 1);

        // --- Center: live CUDA preview ---
        auto *centerPane = new QWidget(splitter);
        auto *centerLay = new QVBoxLayout(centerPane);
        centerLay->setContentsMargins(0, 0, 0, 0);

        m_previewLabel = new QLabel(centerPane);
        m_previewLabel->setAlignment(Qt::AlignCenter);
        m_previewLabel->setMinimumSize(360, 360);
        m_previewLabel->setStyleSheet(QStringLiteral("background: #1c1c1f; border: 1px solid #3f3f46;"));
        centerLay->addWidget(m_previewLabel, 1);

        auto *prevBar = new QHBoxLayout();
        m_origCheck = new QCheckBox(i18n("Show Original"), centerPane);
        m_timingLabel = new QLabel(centerPane);
        prevBar->addWidget(m_origCheck);
        prevBar->addStretch();
        prevBar->addWidget(m_timingLabel);
        centerLay->addLayout(prevBar);

        // --- Right: parameter sliders ---
        auto *rightPane = new QWidget(splitter);
        auto *rightLay = new QVBoxLayout(rightPane);
        rightLay->setContentsMargins(0, 0, 0, 0);

        m_filterTitle = new QLabel(rightPane);
        m_filterTitle->setStyleSheet(QStringLiteral("font-weight: 700; font-size: 14px;"));
        rightLay->addWidget(m_filterTitle);

        auto *scroll = new QScrollArea(rightPane);
        scroll->setWidgetResizable(true);
        m_paramsHost = new QWidget(scroll);
        m_paramsForm = new QFormLayout(m_paramsHost);
        scroll->setWidget(m_paramsHost);
        rightLay->addWidget(scroll, 1);

        auto *btnRow = new QHBoxLayout();
        m_resetBtn = new QPushButton(i18n("Reset"), rightPane);
        m_openGmicBtn = new QPushButton(i18n("Open G'MIC-Qt"), rightPane);
        m_applyBtn = new QPushButton(i18n("Apply (CUDA)"), rightPane);
        m_applyBtn->setDefault(true);
        auto *cancelBtn = new QPushButton(i18n("Cancel"), rightPane);
        btnRow->addWidget(m_resetBtn);
        btnRow->addWidget(m_openGmicBtn);
        btnRow->addStretch();
        btnRow->addWidget(cancelBtn);
        btnRow->addWidget(m_applyBtn);
        rightLay->addLayout(btnRow);

        splitter->setStretchFactor(0, 2);
        splitter->setStretchFactor(1, 5);
        splitter->setStretchFactor(2, 3);
        root->addWidget(splitter, 1);

        connect(m_searchEdit, &QLineEdit::textChanged, this, [this]() { rebuildList(); });
        connect(m_cudaOnlyCheck, &QCheckBox::toggled, this, [this]() { rebuildList(); });
        connect(m_origCheck, &QCheckBox::toggled, this, [this]() { updatePreview(); });
        connect(m_listWidget, &QListWidget::currentRowChanged, this, [this](int row) {
            onFilterSelected(row);
        });
        connect(m_resetBtn, &QPushButton::clicked, this, [this]() { resetCurrentParams(); });
        connect(m_openGmicBtn, &QPushButton::clicked, this, [this]() {
            m_launchFallbackGmic = true;
            reject();
        });
        connect(cancelBtn, &QPushButton::clicked, this, &QDialog::reject);
        connect(m_applyBtn, &QPushButton::clicked, this, &QDialog::accept);

        rebuildList();
        if (m_listWidget->count() > 0) {
            m_listWidget->setCurrentRow(0);
        }
    }

    QString selectedCommand() const { return m_currentCommand; }
    QVector<float> selectedParams() const { return m_currentParams; }
    bool wantsFallbackGmic() const { return m_launchFallbackGmic; }

private:
    void rebuildList()
    {
        m_listWidget->clear();
        m_visibleIndices.clear();
        const QString query = m_searchEdit->text().trimmed();
        const bool cudaOnly = m_cudaOnlyCheck->isChecked();
        for (int i = 0; i < m_favorites.size(); ++i) {
            const auto &f = m_favorites[i];
            if (cudaOnly && !f.cudaSupported) continue;
            if (!query.isEmpty()
                && !f.name.contains(query, Qt::CaseInsensitive)
                && !f.command.contains(query, Qt::CaseInsensitive)) {
                continue;
            }
            const QString prefix = f.cudaSupported ? QStringLiteral("⚡ ") : QStringLiteral("   ");
            m_listWidget->addItem(prefix + f.name);
            m_visibleIndices.append(i);
        }
    }

    void clearParamsUi()
    {
        while (m_paramsForm->rowCount() > 0) {
            m_paramsForm->removeRow(0);
        }
        m_spinBoxes.clear();
    }

    void onFilterSelected(int row)
    {
        clearParamsUi();
        m_currentCommand.clear();
        m_currentParams.clear();
        if (row < 0 || row >= m_visibleIndices.size()) {
            m_applyBtn->setEnabled(false);
            return;
        }
        const auto &fav = m_favorites[m_visibleIndices[row]];
        m_currentFavIndex = m_visibleIndices[row];
        m_filterTitle->setText(fav.name + QStringLiteral("  [") + fav.command + QLatin1Char(']'));

        if (!fav.cudaSupported) {
            m_applyBtn->setEnabled(false);
            m_resetBtn->setEnabled(false);
            m_paramsForm->addRow(new QLabel(
                i18n("Not yet ported to CUDA.\nClick 'Open G'MIC-Qt' to run with the accelerated CUDA transfer bridge."),
                m_paramsHost));
            updatePreview();
            return;
        }

        m_currentCommand = fav.command;
        const KisGpuGmicFilterInfo info = KisGpuGmicOps::filterInfo(fav.command);
        m_currentParams = KisGpuGmicOps::parseGmicParameters(fav.command, fav.defaultParams);
        m_applyBtn->setEnabled(true);
        m_resetBtn->setEnabled(true);

        for (int i = 0; i < info.params.size(); ++i) {
            const auto &spec = info.params[i];
            auto *rowWidget = new QWidget(m_paramsHost);
            auto *rowLay = new QHBoxLayout(rowWidget);
            rowLay->setContentsMargins(0, 0, 0, 0);

            auto *slider = new QSlider(Qt::Horizontal, rowWidget);
            const int steps = std::max(1, int(std::round((spec.maxVal - spec.minVal) / std::max(1e-4f, spec.step))));
            slider->setRange(0, steps);

            auto *spin = new QDoubleSpinBox(rowWidget);
            spin->setRange(spec.minVal, spec.maxVal);
            spin->setSingleStep(spec.step);
            spin->setDecimals(spec.step < 0.1f ? 2 : (spec.step < 1.0f ? 1 : 0));
            spin->setValue(m_currentParams[i]);
            slider->setValue(int(std::round((m_currentParams[i] - spec.minVal) / std::max(1e-4f, spec.step))));

            connect(slider, &QSlider::valueChanged, this, [this, i, spec, spin](int sv) {
                const float val = spec.minVal + float(sv) * spec.step;
                if (std::fabs(float(spin->value()) - val) > 1e-4f) {
                    spin->blockSignals(true);
                    spin->setValue(val);
                    spin->blockSignals(false);
                }
                m_currentParams[i] = val;
                updatePreview();
            });
            connect(spin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
                    [this, i, spec, slider](double dv) {
                const float val = float(dv);
                slider->blockSignals(true);
                slider->setValue(int(std::round((val - spec.minVal) / std::max(1e-4f, spec.step))));
                slider->blockSignals(false);
                m_currentParams[i] = val;
                updatePreview();
            });

            rowLay->addWidget(slider, 1);
            rowLay->addWidget(spin);
            m_paramsForm->addRow(spec.label, rowWidget);
            m_spinBoxes.append(spin);
        }
        updatePreview();
    }

    void resetCurrentParams()
    {
        if (m_currentFavIndex < 0 || m_currentFavIndex >= m_favorites.size()) return;
        const auto &fav = m_favorites[m_currentFavIndex];
        const QVector<float> defaults = KisGpuGmicOps::parseGmicParameters(fav.command, fav.defaultParams);
        for (int i = 0; i < m_spinBoxes.size() && i < defaults.size(); ++i) {
            m_spinBoxes[i]->setValue(defaults[i]);
        }
    }

    void updatePreview()
    {
        if (m_previewSrc.isNull()) return;
        QImage shown = m_previewSrc;
        if (!m_origCheck->isChecked() && !m_currentCommand.isEmpty()) {
            QElapsedTimer timer;
            timer.start();
            shown = KisGpuGmicOps::applyFilterToQImage(m_previewSrc, m_currentCommand, m_currentParams);
            const double ms = double(timer.nsecsElapsed()) * 1e-6;
            m_timingLabel->setText(i18n("CUDA preview (%1×%2): %3 ms",
                                        shown.width(), shown.height(),
                                        QString::number(ms, 'f', 2)));
        } else {
            m_timingLabel->setText(i18n("Original (%1×%2)", shown.width(), shown.height()));
        }
        const QPixmap pm = QPixmap::fromImage(shown).scaled(
            m_previewLabel->size(), Qt::KeepAspectRatio, Qt::SmoothTransformation);
        m_previewLabel->setPixmap(pm);
    }

    KisViewManager *m_viewManager = nullptr;
    QImage m_previewSrc;
    QVector<GmicFavoriteEntry> m_favorites;
    QVector<int> m_visibleIndices;
    int m_currentFavIndex = -1;
    QString m_currentCommand;
    QVector<float> m_currentParams;
    bool m_launchFallbackGmic = false;

    QLineEdit *m_searchEdit = nullptr;
    QCheckBox *m_cudaOnlyCheck = nullptr;
    QListWidget *m_listWidget = nullptr;
    QLabel *m_previewLabel = nullptr;
    QCheckBox *m_origCheck = nullptr;
    QLabel *m_timingLabel = nullptr;
    QLabel *m_filterTitle = nullptr;
    QWidget *m_paramsHost = nullptr;
    QFormLayout *m_paramsForm = nullptr;
    QVector<QDoubleSpinBox *> m_spinBoxes;
    QPushButton *m_resetBtn = nullptr;
    QPushButton *m_openGmicBtn = nullptr;
    QPushButton *m_applyBtn = nullptr;
};

} // namespace

K_PLUGIN_FACTORY_WITH_JSON(GmicCudaPluginFactory, "kritagmiccuda.json", registerPlugin<GmicCudaPlugin>();)

GmicCudaPlugin::GmicCudaPlugin(QObject *parent, const QVariantList &)
    : KisActionPlugin(parent)
    , m_action(createAction("GmicCuda"))
{
    m_action->setActivationFlags(KisAction::ACTIVE_DEVICE);
    connect(m_action, &QAction::triggered, this, &GmicCudaPlugin::slotLaunchDialog);
}

void GmicCudaPlugin::slotLaunchDialog()
{
    if (!viewManager() || !viewManager()->image() || !viewManager()->activeNode()) {
        return;
    }
    if (!KisGpuGmicOps::isCudaAvailable()) {
        QMessageBox::warning(qApp->activeWindow(),
                             i18n("G'MIC CUDA"),
                             i18n("CUDA is not available on this system."));
        return;
    }

    KisImageSP image = viewManager()->image();
    KisNodeSP node = viewManager()->activeNode();
    KisPaintDeviceSP dev = node->paintDevice();
    if (!dev) return;

    KisSelectionSP selection = image->globalSelection();
    const QRect targetRect = selection ? selection->selectedExactRect() : image->bounds();
    if (targetRect.isEmpty()) return;

    // Build preview thumbnail (capped at 768px on longest side for instant CUDA feedback)
    QImage fullThumb = dev->convertToQImage(nullptr, targetRect.x(), targetRect.y(),
                                            targetRect.width(), targetRect.height());
    if (fullThumb.width() > 768 || fullThumb.height() > 768) {
        fullThumb = fullThumb.scaled(768, 768, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }

    GmicCudaDialog dlg(viewManager().data(), fullThumb, qApp->activeWindow());
    if (dlg.exec() == QDialog::Accepted && !dlg.selectedCommand().isEmpty()) {
        KisProcessingApplicator applicator(image,
                                           node,
                                           KisProcessingApplicator::NONE,
                                           KisImageSignalVector(),
                                           kundo2_i18n("G'MIC CUDA: %1", dlg.selectedCommand()));
        applicator.applyCommand(
            new GmicCudaApplyCommand(node, selection, targetRect,
                                     dlg.selectedCommand(), dlg.selectedParams()),
            KisStrokeJobData::SEQUENTIAL,
            KisStrokeJobData::EXCLUSIVE);
        applicator.end();
    } else if (dlg.wantsFallbackGmic()) {
        if (KisAction *qmic = viewManager()->actionManager()->actionByName(QStringLiteral("QMic"))) {
            qmic->trigger();
        }
    }
}

#include "GmicCudaPlugin.moc"
