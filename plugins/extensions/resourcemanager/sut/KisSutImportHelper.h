/*
 * SPDX-FileCopyrightText: 2026 Krita Contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef KIS_SUT_IMPORT_HELPER_H
#define KIS_SUT_IMPORT_HELPER_H

#include <QString>
#include <QStringList>

class QWidget;

struct KisSutImportSummary {
    int importedCount = 0;
    int skippedCount = 0;
    int failedCount = 0;
    QStringList importedNames;
    QStringList warnings;
    QStringList errors;
};

class KisSutImportHelper
{
public:
    /**
     * Opens a file dialog to select one or more .sut or .todb files and imports
     * their brushes into Krita's resource system (with a searchable picker dialog
     * whenever a file contains multiple brushes).
     */
    static void importWithFileDialog(QWidget *parent);

    /**
     * Imports brushes from the given list of .sut / .todb file paths.
     * If interactive is true and a file contains multiple brushes, shows a picker dialog.
     */
    static KisSutImportSummary importFiles(const QStringList &filePaths,
                                           QWidget *parent = nullptr,
                                           bool interactive = true);
};

#endif // KIS_SUT_IMPORT_HELPER_H
