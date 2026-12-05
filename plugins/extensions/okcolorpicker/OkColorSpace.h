/*
 *  SPDX-License-Identifier: GPL-2.0-or-later AND MIT
 *  Perceptually uniform color space conversions (OkHSL, OkHSV, OkLab, HSLuv, HSL)
 */
#ifndef OK_COLOR_SPACE_H
#define OK_COLOR_SPACE_H

#include <QColor>
#include <QString>
#include <algorithm>
#include <array>

enum class OkColorSpace : int {
    HSL = 0,
    OkHSL = 1,
    HSLuv = 2,
    OkHSV = 3,
    OkLab = 4
};

enum class OkPickerStyle : int {
    RingSquare = 0,
    DiscSlider = 1
};

enum class OkRingMode : int {
    Hue = 0,
    Lightness = 1
};

struct OkRGB {
    double r = 0.0;
    double g = 0.0;
    double b = 0.0;
};

struct OkTriple {
    double v1 = 0.0;
    double v2 = 0.0;
    double v3 = 0.0;
};

namespace OkColor {

inline double clamp01(double x) {
    return std::clamp(x, 0.0, 1.0);
}

inline QColor toQColor(const OkRGB &c) {
    return QColor(int(std::clamp(c.r, 0.0, 1.0) * 255.0 + 0.5),
                  int(std::clamp(c.g, 0.0, 1.0) * 255.0 + 0.5),
                  int(std::clamp(c.b, 0.0, 1.0) * 255.0 + 0.5));
}

double srgbToLinear(double c);
double linearToSrgb(double c);

OkTriple linearToOklab(double r, double g, double b);
OkRGB oklabToLinear(double L, double a, double b);

OkTriple srgbToOkhsl(double r, double g, double b);
OkRGB okhslToSrgb(double h, double s, double l);

OkTriple srgbToOkhsv(double r, double g, double b);
OkRGB okhsvToSrgb(double h, double s, double v);

OkTriple srgbToHsl(double r, double g, double b);
OkRGB hslToSrgb(double h, double s, double l);

OkTriple srgbToHsluv(double r, double g, double b);
OkRGB hsluvToSrgb(double h, double s, double l);

OkRGB spaceToSrgb(OkColorSpace space, double v1, double v2, double v3);
OkTriple srgbToSpace(OkColorSpace space, double r, double g, double b);

QString spaceName(OkColorSpace space);

// Krita config helpers (reads/writes okcolorpicker_<key> in default group)
QString readSetting(const QString &key, const QString &def = QString());
void writeSetting(const QString &key, const QString &value);

} // namespace OkColor

#endif // OK_COLOR_SPACE_H
