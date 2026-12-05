/*
 *  SPDX-License-Identifier: GPL-2.0-or-later AND MIT
 */
#include "OkColorSpace.h"

#include <KConfigGroup>
#include <KSharedConfig>
#include <cmath>
#include <limits>

namespace OkColor {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kAlpha = 0.055;
constexpr double kGamma = 2.4;
constexpr double kPhi = 12.92;

constexpr double kK1 = 0.206;
constexpr double kK2 = 0.03;
constexpr double kK3 = (1.0 + kK1) / (1.0 + kK2);

inline double toe(double x) {
    return 0.5 * (kK3 * x - kK1 + std::sqrt((kK3 * x - kK1) * (kK3 * x - kK1) + 4.0 * kK2 * kK3 * x));
}

inline double toeInv(double x) {
    return (x * x + kK1 * x) / (kK3 * (x + kK2));
}

double computeMaxSaturation(double a, double b) {
    double k0 = 1.35733652, k1 = -0.00915799, k2 = -1.15130210, k3 = -0.50559606, k4 = 0.00692167;
    double wl = -0.0041960863, wm = -0.7034186147, ws = 1.7076147010;

    if (-1.88170328 * a - 0.80936493 * b > 1.0) {
        k0 = 1.19086277; k1 = 1.76576728; k2 = 0.59662641; k3 = 0.75515197; k4 = 0.56771245;
        wl = 4.0767416621; wm = -3.3077115913; ws = 0.2309699292;
    } else if (1.81444104 * a - 1.19445276 * b > 1.0) {
        k0 = 0.73956515; k1 = -0.45954404; k2 = 0.08285427; k3 = 0.12541070; k4 = 0.14503204;
        wl = -1.2684380046; wm = 2.6097574011; ws = -0.3413193965;
    }

    double S = k0 + k1 * a + k2 * b + k3 * a * a + k4 * a * b;

    const double k_l = 0.3963377774 * a + 0.2158037573 * b;
    const double k_m = -0.1055613458 * a - 0.0638541728 * b;
    const double k_s = -0.0894841775 * a - 1.2914855480 * b;

    const double l_ = 1.0 + S * k_l;
    const double m_ = 1.0 + S * k_m;
    const double s_ = 1.0 + S * k_s;

    const double l = l_ * l_ * l_;
    const double m = m_ * m_ * m_;
    const double s = s_ * s_ * s_;

    const double l_dS = 3.0 * k_l * l_ * l_;
    const double m_dS = 3.0 * k_m * m_ * m_;
    const double s_dS = 3.0 * k_s * s_ * s_;

    const double l_dS2 = 6.0 * k_l * k_l * l_;
    const double m_dS2 = 6.0 * k_m * k_m * m_;
    const double s_dS2 = 6.0 * k_s * k_s * s_;

    const double f  = wl * l + wm * m + ws * s;
    const double f1 = wl * l_dS + wm * m_dS + ws * s_dS;
    const double f2 = wl * l_dS2 + wm * m_dS2 + ws * s_dS2;

    S = S - f * f1 / (f1 * f1 - 0.5 * f * f2);
    return S;
}

struct Cusp { double L; double C; };

Cusp findCusp(double a, double b) {
    const double S_cusp = computeMaxSaturation(a, b);
    const OkRGB rgb = oklabToLinear(1.0, S_cusp * a, S_cusp * b);
    const double L_cusp = std::cbrt(1.0 / std::max({rgb.r, rgb.g, rgb.b, 0.00001}));
    return {L_cusp, L_cusp * S_cusp};
}

double findGamutIntersection(double a, double b, double L1, double C1, double L0, Cusp cusp) {
    double t = 0.0;
    if (((L1 - L0) * cusp.C - (cusp.L - L0) * C1) <= 0.0) {
        t = cusp.C * L0 / (C1 * cusp.L + cusp.C * (L0 - L1));
    } else {
        t = cusp.C * (L0 - 1.0) / (C1 * (cusp.L - 1.0) + cusp.C * (L0 - L1));

        const double dL = L1 - L0;
        const double dC = C1;
        const double k_l = 0.3963377774 * a + 0.2158037573 * b;
        const double k_m = -0.1055613458 * a - 0.0638541728 * b;
        const double k_s = -0.0894841775 * a - 1.2914855480 * b;

        const double l_dt = dL + dC * k_l;
        const double m_dt = dL + dC * k_m;
        const double s_dt = dL + dC * k_s;

        const double L = L0 * (1.0 - t) + t * L1;
        const double C = t * C1;

        const double l_ = L + C * k_l;
        const double m_ = L + C * k_m;
        const double s_ = L + C * k_s;

        const double l = l_ * l_ * l_;
        const double m = m_ * m_ * m_;
        const double s = s_ * s_ * s_;

        const double ldt = 3.0 * l_dt * l_ * l_;
        const double mdt = 3.0 * m_dt * m_ * m_;
        const double sdt = 3.0 * s_dt * s_ * s_;

        const double ldt2 = 6.0 * l_dt * l_dt * l_;
        const double mdt2 = 6.0 * m_dt * m_dt * m_;
        const double sdt2 = 6.0 * s_dt * s_dt * s_;

        auto solve = [](double val, double d1, double d2) -> double {
            const double denom = d1 * d1 - 0.5 * val * d2;
            const double u = (std::abs(denom) > 1e-10) ? (d1 / denom) : 0.0;
            return (u >= 0.0) ? (-val * u) : 1e10;
        };

        const double t_r = solve(4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s - 1.0,
                                 4.0767416621 * ldt - 3.3077115913 * mdt + 0.2309699292 * sdt,
                                 4.0767416621 * ldt2 - 3.3077115913 * mdt2 + 0.2309699292 * sdt2);
        const double t_g = solve(-1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s - 1.0,
                                 -1.2684380046 * ldt + 2.6097574011 * mdt - 0.3413193965 * sdt,
                                 -1.2684380046 * ldt2 + 2.6097574011 * mdt2 - 0.3413193965 * sdt2);
        const double t_b = solve(-0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s - 1.0,
                                 -0.0041960863 * ldt - 0.7034186147 * mdt + 1.7076147010 * sdt,
                                 -0.0041960863 * ldt2 - 0.7034186147 * mdt2 + 1.7076147010 * sdt2);

        t += std::min({t_r, t_g, t_b});
    }
    return t;
}

struct STMax { double S; double T; };

STMax getSTMax(double a_, double b_, Cusp cusp) {
    return {
        (cusp.L > 0.0) ? (cusp.C / cusp.L) : 0.0,
        (cusp.L < 1.0) ? (cusp.C / (1.0 - cusp.L)) : 0.0
    };
}

struct CsTriple { double C0; double Cmid; double Cmax; };

CsTriple getCs(double L, double a_, double b_) {
    const Cusp cusp = findCusp(a_, b_);
    const double C_max = findGamutIntersection(a_, b_, L, 1.0, L, cusp);
    const STMax st = getSTMax(a_, b_, cusp);

    const double S_mid = 0.11516993 + 1.0 / (
        7.44778970 + 4.15901240 * b_
        + a_ * (-2.19557347 + 1.75198401 * b_
        + a_ * (-2.13704948 - 10.02301043 * b_
        + a_ * (-4.24894561 + 5.38770819 * b_ + 4.69891013 * a_))));

    const double T_mid = 0.11239642 + 1.0 / (
        1.61320320 - 0.68124379 * b_
        + a_ * (0.40370612 + 0.90148123 * b_
        + a_ * (-0.27087943 + 0.61223990 * b_
        + a_ * (0.00299215 - 0.45399568 * b_ - 0.14661872 * a_))));

    const double k = C_max / std::min(st.S > 0.0 ? L * st.S : 1e10,
                                      st.T > 0.0 ? (1.0 - L) * st.T : 1e10);

    double C_a = L * S_mid;
    double C_b = (1.0 - L) * T_mid;
    const double C_mid = 0.9 * k * std::pow(1.0 / (1.0 / (std::pow(C_a, 4) + 1e-10) + 1.0 / (std::pow(C_b, 4) + 1e-10)), 0.25);

    C_a = L * 0.4;
    C_b = (1.0 - L) * 0.8;
    const double C_0 = std::sqrt(1.0 / (1.0 / (C_a * C_a + 1e-10) + 1.0 / (C_b * C_b + 1e-10)));

    return {C_0, C_mid, C_max};
}

// HSLuv constants
constexpr double kHsluvM[3][3] = {
    { 3.240969941904521, -1.537383177570093, -0.498610760293 },
    {-0.96924363628087,   1.87596750150772,   0.041555057407175 },
    { 0.055630079696993, -0.20397695888897,   1.056971514242878 }
};
constexpr double kHsluvMInv[3][3] = {
    { 0.41239079926595,  0.35758433938387, 0.18048078840183 },
    { 0.21263900587151,  0.71516867876775, 0.072192315360733 },
    { 0.019330818715591, 0.11919477979462, 0.95053215224966 }
};
constexpr double kHsluvRefU = 0.19783000664283;
constexpr double kHsluvRefV = 0.46831999493879;
constexpr double kHsluvKappa = 903.2962962;
constexpr double kHsluvEps = 0.0088564516;

double hsluvMaxChromaForLH(double L, double H) {
    const double hRad = H * (kPi / 180.0);
    const double sinH = std::sin(hRad);
    const double cosH = std::cos(hRad);
    const double sub1 = std::pow(L + 16.0, 3) / 1560896.0;
    const double sub2 = (sub1 > kHsluvEps) ? sub1 : (L / kHsluvKappa);
    double minVal = std::numeric_limits<double>::infinity();

    for (int c = 0; c < 3; ++c) {
        const double m1 = kHsluvM[c][0];
        const double m2 = kHsluvM[c][1];
        const double m3 = kHsluvM[c][2];
        for (int t = 0; t < 2; ++t) {
            const double top1 = (284517.0 * m1 - 94839.0 * m3) * sub2;
            const double top2 = (838422.0 * m3 + 769860.0 * m2 + 731718.0 * m1) * L * sub2 - 769860.0 * t * L;
            const double bottom = (632260.0 * m3 - 126452.0 * m2) * sub2 + 126452.0 * t;
            const double slope = top1 / bottom;
            const double intercept = top2 / bottom;
            const double denom = sinH - slope * cosH;
            if (std::abs(denom) > 1e-12) {
                const double len = intercept / denom;
                if (len >= 0.0) {
                    minVal = std::min(minVal, len);
                }
            }
        }
    }
    return minVal;
}

} // namespace

double srgbToLinear(double c) {
    return (c > 0.04045) ? std::pow((c + kAlpha) / (1.0 + kAlpha), kGamma) : (c / kPhi);
}

double linearToSrgb(double c) {
    if (c <= 0.0) return 0.0;
    return (c > 0.0031308) ? ((1.0 + kAlpha) * std::pow(c, 1.0 / kGamma) - kAlpha) : (c * kPhi);
}

OkTriple linearToOklab(double r, double g, double b) {
    const double l = 0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b;
    const double m = 0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b;
    const double s = 0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b;

    const double l_ = std::cbrt(l);
    const double m_ = std::cbrt(m);
    const double s_ = std::cbrt(s);

    return {
        0.2104542553 * l_ + 0.7936177850 * m_ - 0.0040720468 * s_,
        1.9779984951 * l_ - 2.4285922050 * m_ + 0.4505937099 * s_,
        0.0259040371 * l_ + 0.7827717662 * m_ - 0.8086757660 * s_
    };
}

OkRGB oklabToLinear(double L, double a, double b) {
    const double l_ = L + 0.3963377774 * a + 0.2158037573 * b;
    const double m_ = L - 0.1055613458 * a - 0.0638541728 * b;
    const double s_ = L - 0.0894841775 * a - 1.2914855480 * b;

    const double l = l_ * l_ * l_;
    const double m = m_ * m_ * m_;
    const double s = s_ * s_ * s_;

    return {
        +4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s,
        -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s,
        -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s
    };
}

OkTriple srgbToOkhsl(double r, double g, double b) {
    const OkTriple lab = linearToOklab(srgbToLinear(r), srgbToLinear(g), srgbToLinear(b));
    const double L = lab.v1;
    const double C = std::hypot(lab.v2, lab.v3);
    if (C < 1e-6) {
        return {0.0, 0.0, toe(L) * 100.0};
    }

    const double a_ = lab.v2 / C;
    const double b_ = lab.v3 / C;
    double h = std::atan2(lab.v3, lab.v2) * (180.0 / kPi);
    if (h < 0.0) h += 360.0;

    const CsTriple cs = getCs(L, a_, b_);
    double s = 0.0;
    if (C < cs.Cmid) {
        const double k1 = 0.8 * cs.C0;
        const double k2 = (cs.Cmid > 0.0) ? (1.0 - k1 / cs.Cmid) : 0.0;
        const double denom = k1 + k2 * C;
        const double t = (denom > 0.0) ? (C / denom) : 0.0;
        s = t * 0.8;
    } else {
        const double k1 = (cs.C0 > 0.0) ? (0.2 * cs.Cmid * cs.Cmid * 1.5625 / cs.C0) : 0.0;
        const double k2 = (cs.Cmax > cs.Cmid) ? (1.0 - k1 / (cs.Cmax - cs.Cmid)) : 0.0;
        const double dC = C - cs.Cmid;
        const double denom = k1 + k2 * dC;
        const double t = (denom > 0.0) ? (dC / denom) : 0.0;
        s = 0.8 + 0.2 * t;
    }
    return {h, std::clamp(s, 0.0, 1.0) * 100.0, std::clamp(toe(L), 0.0, 1.0) * 100.0};
}

OkRGB okhslToSrgb(double h, double s, double l) {
    h /= 360.0;
    s /= 100.0;
    l /= 100.0;

    if (l >= 1.0) return {1.0, 1.0, 1.0};
    if (l <= 0.0) return {0.0, 0.0, 0.0};

    const double a_ = std::cos(2.0 * kPi * h);
    const double b_ = std::sin(2.0 * kPi * h);
    const double L = toeInv(l);

    if (s < 1e-6) {
        const OkRGB rgb = oklabToLinear(L, 0.0, 0.0);
        return {clamp01(linearToSrgb(rgb.r)), clamp01(linearToSrgb(rgb.g)), clamp01(linearToSrgb(rgb.b))};
    }

    const CsTriple cs = getCs(L, a_, b_);
    double C = 0.0;
    if (s < 0.8) {
        const double t = 1.25 * s;
        const double k1 = 0.8 * cs.C0;
        const double k2 = (cs.Cmid > 0.0) ? (1.0 - k1 / cs.Cmid) : 0.0;
        const double denom = 1.0 - k2 * t;
        C = (std::abs(denom) > 1e-12) ? (t * k1 / denom) : 0.0;
    } else {
        const double t = 5.0 * (s - 0.8);
        const double k1 = (cs.C0 > 0.0) ? (0.2 * cs.Cmid * cs.Cmid * 1.5625 / cs.C0) : 0.0;
        const double k2 = (cs.Cmax > cs.Cmid) ? (1.0 - k1 / (cs.Cmax - cs.Cmid)) : 0.0;
        const double denom = 1.0 - k2 * t;
        C = (std::abs(denom) > 1e-12) ? (cs.Cmid + t * k1 / denom) : cs.Cmid;
    }

    const OkRGB rgb = oklabToLinear(L, C * a_, C * b_);
    return {clamp01(linearToSrgb(rgb.r)), clamp01(linearToSrgb(rgb.g)), clamp01(linearToSrgb(rgb.b))};
}

OkTriple srgbToOkhsv(double r, double g, double b) {
    const OkTriple lab = linearToOklab(srgbToLinear(r), srgbToLinear(g), srgbToLinear(b));
    double L = lab.v1;
    double C = std::hypot(lab.v2, lab.v3);
    if (C < 1e-6) {
        return {0.0, 0.0, toe(L) * 100.0};
    }

    const double a_ = lab.v2 / C;
    const double b_ = lab.v3 / C;
    double h = std::atan2(lab.v3, lab.v2) * (180.0 / kPi);
    if (h < 0.0) h += 360.0;

    const STMax st = getSTMax(a_, b_, findCusp(a_, b_));
    constexpr double S0 = 0.5;
    const double k = (st.S > 0.0) ? (1.0 - S0 / st.S) : 1.0;

    const double denom = C + L * st.T;
    const double t = (denom > 0.0) ? (st.T / denom) : 0.0;
    const double Lv = t * L;
    const double Cv = t * C;

    const double Lvt = toeInv(Lv);
    const double Cvt = (Lv > 0.0) ? (Cv * Lvt / Lv) : 0.0;

    const OkRGB rgbScale = oklabToLinear(Lvt, a_ * Cvt, b_ * Cvt);
    const double scaleL = std::cbrt(1.0 / std::max({rgbScale.r, rgbScale.g, rgbScale.b, 1e-10}));

    L /= scaleL;
    C /= scaleL;
    C = (L > 0.0) ? (C * toe(L) / L) : 0.0;
    L = toe(L);

    const double v = (Lv > 0.0) ? (L / Lv) : 0.0;
    const double sDenom = st.T * S0 + st.T * k * Cv;
    const double s = (sDenom > 0.0) ? ((S0 + st.T) * Cv / sDenom) : 0.0;

    return {h, std::clamp(s, 0.0, 1.0) * 100.0, std::clamp(v, 0.0, 1.0) * 100.0};
}

OkRGB okhsvToSrgb(double h, double s, double v) {
    h /= 360.0;
    s /= 100.0;
    v /= 100.0;
    if (v <= 0.0) return {0.0, 0.0, 0.0};

    const double a_ = std::cos(2.0 * kPi * h);
    const double b_ = std::sin(2.0 * kPi * h);
    if (s <= 0.0) {
        const double L = toeInv(v);
        const OkRGB rgb = oklabToLinear(L, 0.0, 0.0);
        return {clamp01(linearToSrgb(rgb.r)), clamp01(linearToSrgb(rgb.g)), clamp01(linearToSrgb(rgb.b))};
    }

    const STMax st = getSTMax(a_, b_, findCusp(a_, b_));
    constexpr double S0 = 0.5;
    const double k = (st.S > 0.0) ? (1.0 - S0 / st.S) : 1.0;

    const double d = S0 + st.T - st.T * k * s;
    const double Lv = 1.0 - s * S0 / d;
    const double Cv = s * st.T * S0 / d;

    double L = v * Lv;
    double C = v * Cv;

    const double Lvt = toeInv(Lv);
    const double Cvt = (Lv > 0.0) ? (Cv * Lvt / Lv) : 0.0;

    const double Lnew = toeInv(L);
    C = (L > 0.0) ? (C * Lnew / L) : 0.0;
    L = Lnew;

    const OkRGB rgbScale = oklabToLinear(Lvt, a_ * Cvt, b_ * Cvt);
    const double scaleL = std::cbrt(1.0 / std::max({rgbScale.r, rgbScale.g, rgbScale.b, 1e-10}));

    L *= scaleL;
    C *= scaleL;

    const OkRGB rgb = oklabToLinear(L, C * a_, C * b_);
    return {clamp01(linearToSrgb(rgb.r)), clamp01(linearToSrgb(rgb.g)), clamp01(linearToSrgb(rgb.b))};
}

OkTriple srgbToHsl(double r, double g, double b) {
    const double maxv = std::max({r, g, b});
    const double minv = std::min({r, g, b});
    const double l = 0.5 * (maxv + minv);
    if (maxv == minv) {
        return {0.0, 0.0, l * 100.0};
    }
    const double d = maxv - minv;
    const double s = (l <= 0.5) ? (d / (maxv + minv)) : (d / (2.0 - maxv - minv));
    double h = 0.0;
    if (maxv == r) {
        h = (g - b) / d + (g < b ? 6.0 : 0.0);
    } else if (maxv == g) {
        h = (b - r) / d + 2.0;
    } else {
        h = (r - g) / d + 4.0;
    }
    h *= 60.0;
    return {h, s * 100.0, l * 100.0};
}

OkRGB hslToSrgb(double h, double s, double l) {
    h = std::fmod(h, 360.0);
    if (h < 0.0) h += 360.0;
    s = clamp01(s / 100.0);
    l = clamp01(l / 100.0);
    if (s <= 0.0) return {l, l, l};

    const double q = (l < 0.5) ? (l * (1.0 + s)) : (l + s - l * s);
    const double p = 2.0 * l - q;
    const double hk = h / 360.0;

    auto hue2rgb = [p, q](double t) {
        if (t < 0.0) t += 1.0;
        if (t > 1.0) t -= 1.0;
        if (t < 1.0 / 6.0) return p + (q - p) * 6.0 * t;
        if (t < 0.5) return q;
        if (t < 2.0 / 3.0) return p + (q - p) * (2.0 / 3.0 - t) * 6.0;
        return p;
    };
    return {clamp01(hue2rgb(hk + 1.0 / 3.0)), clamp01(hue2rgb(hk)), clamp01(hue2rgb(hk - 1.0 / 3.0))};
}

OkRGB hsluvToSrgb(double h, double s, double l) {
    if (l > 99.9999999) return {1.0, 1.0, 1.0};
    if (l < 1e-8) return {0.0, 0.0, 0.0};

    const double mx = hsluvMaxChromaForLH(l, h);
    const double c = mx * (s / 100.0);
    const double hRad = h * (kPi / 180.0);
    const double u = std::cos(hRad) * c;
    const double v = std::sin(hRad) * c;

    const double varU = u / (13.0 * l) + kHsluvRefU;
    const double varV = v / (13.0 * l) + kHsluvRefV;
    const double Y = (l <= 8.0) ? (l / kHsluvKappa) : std::pow((l + 16.0) / 116.0, 3);
    const double X = -(9.0 * Y * varU) / ((varU - 4.0) * varV - varU * varV);
    const double Z = (9.0 * Y - 15.0 * varV * Y - varV * X) / (3.0 * varV);

    const double r = linearToSrgb(kHsluvM[0][0] * X + kHsluvM[0][1] * Y + kHsluvM[0][2] * Z);
    const double g = linearToSrgb(kHsluvM[1][0] * X + kHsluvM[1][1] * Y + kHsluvM[1][2] * Z);
    const double b = linearToSrgb(kHsluvM[2][0] * X + kHsluvM[2][1] * Y + kHsluvM[2][2] * Z);
    return {clamp01(r), clamp01(g), clamp01(b)};
}

OkTriple srgbToHsluv(double r, double g, double b) {
    const double rl = srgbToLinear(r);
    const double gl = srgbToLinear(g);
    const double bl = srgbToLinear(b);
    const double X = kHsluvMInv[0][0] * rl + kHsluvMInv[0][1] * gl + kHsluvMInv[0][2] * bl;
    const double Y = kHsluvMInv[1][0] * rl + kHsluvMInv[1][1] * gl + kHsluvMInv[1][2] * bl;
    const double Z = kHsluvMInv[2][0] * rl + kHsluvMInv[2][1] * gl + kHsluvMInv[2][2] * bl;

    const double denom = X + 15.0 * Y + 3.0 * Z;
    if (denom <= 1e-12) return {0.0, 0.0, 0.0};
    const double varU = 4.0 * X / denom;
    const double varV = 9.0 * Y / denom;
    const double L = (Y <= kHsluvEps) ? (Y * kHsluvKappa) : (116.0 * std::cbrt(Y) - 16.0);
    if (L <= 1e-8) return {0.0, 0.0, 0.0};
    if (L > 99.9999999) return {0.0, 0.0, 100.0};

    const double u = 13.0 * L * (varU - kHsluvRefU);
    const double v = 13.0 * L * (varV - kHsluvRefV);
    const double C = std::hypot(u, v);
    double H = 0.0;
    if (C >= 1e-8) {
        H = std::atan2(v, u) * (180.0 / kPi);
        if (H < 0.0) H += 360.0;
    }
    const double mx = hsluvMaxChromaForLH(L, H);
    const double S = (mx > 1e-8) ? std::clamp((C / mx) * 100.0, 0.0, 100.0) : 0.0;
    return {H, S, std::clamp(L, 0.0, 100.0)};
}

OkRGB spaceToSrgb(OkColorSpace space, double v1, double v2, double v3) {
    switch (space) {
    case OkColorSpace::HSL:   return hslToSrgb(v1, v2, v3);
    case OkColorSpace::OkHSL: return okhslToSrgb(v1, v2, v3);
    case OkColorSpace::HSLuv: return hsluvToSrgb(v1, v2, v3);
    case OkColorSpace::OkHSV: return okhsvToSrgb(v1, v2, v3);
    case OkColorSpace::OkLab: {
        // v1 = L (0..100), v2 = a (-128..128 -> -0.4..0.4), v3 = b (-128..128 -> -0.4..0.4)
        const OkRGB lin = oklabToLinear(v1 / 100.0, (v2 / 128.0) * 0.4, (v3 / 128.0) * 0.4);
        return {clamp01(linearToSrgb(lin.r)), clamp01(linearToSrgb(lin.g)), clamp01(linearToSrgb(lin.b))};
    }
    }
    return okhslToSrgb(v1, v2, v3);
}

OkTriple srgbToSpace(OkColorSpace space, double r, double g, double b) {
    switch (space) {
    case OkColorSpace::HSL:   return srgbToHsl(r, g, b);
    case OkColorSpace::OkHSL: return srgbToOkhsl(r, g, b);
    case OkColorSpace::HSLuv: return srgbToHsluv(r, g, b);
    case OkColorSpace::OkHSV: return srgbToOkhsv(r, g, b);
    case OkColorSpace::OkLab: {
        const OkTriple lab = linearToOklab(srgbToLinear(r), srgbToLinear(g), srgbToLinear(b));
        return {
            std::clamp(lab.v1 * 100.0, 0.0, 100.0),
            std::clamp((lab.v2 / 0.4) * 128.0, -128.0, 128.0),
            std::clamp((lab.v3 / 0.4) * 128.0, -128.0, 128.0)
        };
    }
    }
    return srgbToOkhsl(r, g, b);
}

QString spaceName(OkColorSpace space) {
    switch (space) {
    case OkColorSpace::HSL:   return QStringLiteral("HSL");
    case OkColorSpace::OkHSL: return QStringLiteral("OkHSL");
    case OkColorSpace::HSLuv: return QStringLiteral("HSLuv");
    case OkColorSpace::OkHSV: return QStringLiteral("OkHSV");
    case OkColorSpace::OkLab: return QStringLiteral("OkLab");
    }
    return QStringLiteral("OkHSL");
}

QString readSetting(const QString &key, const QString &def) {
    KConfigGroup grp = KSharedConfig::openConfig()->group(QString());
    return grp.readEntry(QStringLiteral("okcolorpicker_") + key, def);
}

void writeSetting(const QString &key, const QString &value) {
    KConfigGroup grp = KSharedConfig::openConfig()->group(QString());
    grp.writeEntry(QStringLiteral("okcolorpicker_") + key, value);
}

} // namespace OkColor
