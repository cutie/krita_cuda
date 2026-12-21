/*
 * SPDX-FileCopyrightText: 2026 Krita Contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "KisSutParser.h"
#include "KisSutToKritaConverter.h"

#include <KoResourceBundle.h>
#include <KisBundleStorage.h>
#include <QApplication>
#include <QDebug>
#include <QFileInfo>
#include <QTextStream>

int main(int argc, char **argv)
{
    QApplication app(argc, argv);

    QTextStream err(stderr);
    QTextStream out(stdout);

    if (argc < 3) {
        err << "Usage: krita_sut_to_bundle <input.sut|EditImageTool.todb> <output.bundle> [bundle_name]\n";
        return 1;
    }

    const QString inputPath = QString::fromLocal8Bit(argv[1]);
    const QString outputPath = QString::fromLocal8Bit(argv[2]);
    const QString bundleName = (argc >= 4)
        ? QString::fromLocal8Bit(argv[3])
        : QFileInfo(outputPath).completeBaseName();

    const KisSutParseResult parsed = KisSutParser::parseFile(inputPath);
    if (!parsed.ok) {
        err << "Parse failed: " << parsed.errorMessage << "\n";
        return 2;
    }

    int exported = 0;
    QString error;
    if (!KisSutToKritaConverter::exportToBundle(parsed.brushes, outputPath, bundleName, QStringLiteral("Clip Studio"), &exported, &error)) {
        err << "Export failed: " << error << "\n";
        return 3;
    }

    // Verify the written bundle loads cleanly via Krita's KoResourceBundle + KisBundleStorage
    KoResourceBundle verify(outputPath);
    if (!verify.load()) {
        err << "Verification failed: could not reload generated bundle!\n";
        return 4;
    }

    out << "Successfully exported " << exported << " brushes (" << verify.resourceCount()
        << " total resources incl. tips & patterns) to " << outputPath << "\n";
    return 0;
}
