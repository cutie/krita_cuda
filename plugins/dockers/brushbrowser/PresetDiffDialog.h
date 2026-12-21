/*
 *  SPDX-FileCopyrightText: 2026
 *  SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PRESET_DIFF_DIALOG_H
#define PRESET_DIFF_DIALOG_H

#include <QDialog>
#include <QMap>
#include <QPixmap>
#include <QString>
#include <QVector>

class QCheckBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QTabWidget;
class QTextEdit;
class QTreeWidget;

struct PresetDiffRow {
    enum Status {
        Changed,
        OnlyA,
        OnlyB,
        Same,
    };

    QString category;
    QString key;
    QString label;
    bool hasA = false;
    bool hasB = false;
    QString valA;
    QString valB;
    Status status = Same;
    bool inactive = false;
};

namespace PresetDiffEngine {

QMap<QString, QString> parsePresetXml(const QString &xmlText);
QVector<PresetDiffRow> diffPresetXml(const QString &xmlA, const QString &xmlB);
QString formatDiffText(const QString &nameA,
                       const QString &nameB,
                       const QVector<PresetDiffRow> &rows,
                       bool includeInactive = false);

} // namespace PresetDiffEngine

class PresetDiffDialog : public QDialog
{
    Q_OBJECT
public:
    explicit PresetDiffDialog(const QString &nameA,
                              const QString &nameB,
                              const QString &xmlA,
                              const QString &xmlB,
                              const QPixmap &pixA = QPixmap(),
                              const QPixmap &pixB = QPixmap(),
                              QWidget *parent = nullptr);

private Q_SLOTS:
    void swapSides();
    void rebuildTree();
    void copyDiff();

private:
    void buildUi();
    void updateHeaders();

    QString m_nameA;
    QString m_nameB;
    QString m_xmlA;
    QString m_xmlB;
    QPixmap m_pixA;
    QPixmap m_pixB;
    QVector<PresetDiffRow> m_rows;

    QLabel *m_thumbA = nullptr;
    QLabel *m_labelA = nullptr;
    QLabel *m_thumbB = nullptr;
    QLabel *m_labelB = nullptr;
    QLineEdit *m_filterEdit = nullptr;
    QCheckBox *m_chkShowInactive = nullptr;
    QCheckBox *m_chkShowSame = nullptr;
    QTabWidget *m_tabs = nullptr;
    QTreeWidget *m_tree = nullptr;
    QTextEdit *m_rawA = nullptr;
    QTextEdit *m_rawB = nullptr;
    QLabel *m_summaryLabel = nullptr;
};

#endif // PRESET_DIFF_DIALOG_H
