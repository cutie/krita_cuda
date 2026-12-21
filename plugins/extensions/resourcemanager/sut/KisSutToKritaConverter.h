/*
 * SPDX-FileCopyrightText: 2026 Krita Contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef KIS_SUT_TO_KRITA_CONVERTER_H
#define KIS_SUT_TO_KRITA_CONVERTER_H

#include "KisSutParser.h"

#include <KoPattern.h>
#include <kis_brush.h>
#include <kis_paintop_preset.h>

#include <QStringList>
#include <QVector>

struct KisSutConvertedBrush {
    bool ok = false;
    QString errorMessage;
    QStringList warnings;

    KisPaintOpPresetSP preset;
    QVector<KisBrushSP> extractedBrushes;
    QVector<KoPatternSP> extractedPatterns;
};

class KisSutToKritaConverter
{
public:
    enum TargetEngine {
        AutoNativeCsp,       // Use native "cspbrush" engine if loaded, else fall back to Pixel/ColorSmudge
        KritaBuiltInEngines  // Always convert to Krita Pixel Brush ("paintbrush") / Color Smudge ("colorsmudge")
    };

    /**
     * Converts a parsed Clip Studio Paint brush into a Krita KisPaintOpPreset
     * (by default targeting the native Clip Studio Brush engine "cspbrush" for 1:1
     * CSP dynamics, Ribbon, Watercolor Edge, Spray, Taper, and Sub Tool Detail UI).
     */
    static KisSutConvertedBrush convert(const KisSutBrush &sutBrush,
                                        TargetEngine targetEngine = AutoNativeCsp);

    /**
     * Sanitizes a brush name into a safe resource filename stem.
     */
    static QString sanitizeFilenameStem(const QString &name);

    /**
     * Normalizes a CSP brush tip image for Krita:
     *  - Monochrome/grayscale tips are composited on white -> Format_Grayscale8 (ALPHAMASK)
     *  - Colored tips are preserved as Format_ARGB32 (IMAGESTAMP)
     * Sets *outIsColorful accordingly.
     */
    static QImage normalizeTipImage(const QImage &src, bool *outIsColorful = nullptr);

    /**
     * Converts a collection of CSP brushes and writes them into a self-contained
     * Krita .bundle archive (brushes, patterns, presets, tags, manifest, metadata).
     */
    static bool exportToBundle(const QVector<KisSutBrush> &sutBrushes,
                               const QString &bundlePath,
                               const QString &bundleName,
                               const QString &tagName = QStringLiteral("Clip Studio"),
                               int *outExportedCount = nullptr,
                               QString *outError = nullptr);
};

#endif // KIS_SUT_TO_KRITA_CONVERTER_H
