/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "GpuPreviewGLWidget.h"

#include <QAbstractSpinBox>
#include <QAction>
#include <QApplication>
#include <QCoreApplication>
#include <QCursor>
#include <QDebug>
#include <QKeyEvent>
#include <QKeySequence>
#include <QLineEdit>
#include <QMatrix4x4>
#include <QMouseEvent>
#include <QMutex>
#include <QMutexLocker>
#include <QOpenGLContext>
#include <QPlainTextEdit>
#include <QRunnable>
#include <QSinglePointEvent>
#include <QTextEdit>
#include <QThread>
#include <QThreadPool>
#include <QWaitCondition>
#include <QWheelEvent>
#include <QtMath>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <vector>

#include <kactioncollection.h>

#include <KoCanvasController.h>
#include <KoColor.h>
#include <KoColorModelStandardIds.h>
#include <KoColorSpace.h>
#include <KoCompositeOpRegistry.h>
#include <KisDocument.h>
#include <KisGpuMergeHook.h>
#include <KisView.h>
#include <KisViewManager.h>
#include <kis_coordinates_converter.h>
#include <kis_display_color_converter.h>
#include <kis_group_layer.h>
#include <kis_image.h>
#include <kis_image_animation_interface.h>
#include <kis_keyframe_channel.h>
#include <kis_layer.h>
#include <kis_painter.h>
#include <kis_raster_keyframe_channel.h>
#include <kis_time_span.h>
#include <opengl/kis_opengl_canvas2.h>
#include <opengl/kis_opengl_image_textures.h>
#include <opengl/kis_texture_tile.h>

namespace {

// Pass 1: blit KisTextureTile directly into our compact preview FBO
const char *kTileVertSrc = R"GLSL(
#version 330 core
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aTex;
uniform mat4 uMvp;
out vec2 vTex;
void main() {
    gl_Position = uMvp * vec4(aPos, 0.0, 1.0);
    vTex = aTex;
}
)GLSL";

const char *kTileFragSrc = R"GLSL(
#version 330 core
in vec2 vTex;
uniform sampler2D uTex;
uniform int uAntiAlias;
uniform int uHasMipmaps;
uniform vec4 uUvBounds;
out vec4 fragColor;
void main() {
    if (uAntiAlias == 0) {
        fragColor = texture(uTex, vTex);
        return;
    }
    vec2 dx = dFdx(vTex);
    vec2 dy = dFdy(vTex);
    vec2 texSize = vec2(textureSize(uTex, 0));
    vec2 pxDx = dx * texSize;
    vec2 pxDy = dy * texSize;
    float lenX = length(pxDx);
    float lenY = length(pxDy);
    float maxSpan = max(lenX, lenY);
    float minSpan = min(lenX, lenY);

    // Detect rotation/skew so rotated views still get supersampled AA even near 1:1
    bool rotated = (lenX > 1e-4 && abs(pxDx.y) > 0.015 * lenX)
                || (lenY > 1e-4 && abs(pxDy.x) > 0.015 * lenY);

    if (maxSpan <= 1.05 && !rotated) {
        fragColor = texture(uTex, vTex);
        return;
    }

    // Adaptive NxN rotated-footprint grid based on the ACTUAL transformed pixel
    // footprint (accounts for zoom, pan, rotation, docker size, and split panes).
    int samples = 2;
    if (maxSpan > 8.5) {
        samples = 8;
    } else if (maxSpan > 4.5) {
        samples = 6;
    } else if (maxSpan > 2.2) {
        samples = 4;
    } else {
        samples = 2;
    }

    float lod = 0.0;
    if (uHasMipmaps != 0) {
        samples = min(samples, 4);
        lod = max(0.0, log2(max(minSpan, maxSpan / float(samples))));
    }

    float invN = 1.0 / float(samples);
    vec3 sumRgb = vec3(0.0);
    float sumA = 0.0;
    for (int j = 0; j < samples; ++j) {
        float oy = (float(j) + 0.5) * invN - 0.5;
        for (int i = 0; i < samples; ++i) {
            float ox = (float(i) + 0.5) * invN - 0.5;
            vec2 uv = clamp(vTex + dx * ox + dy * oy, uUvBounds.xy, uUvBounds.zw);
            vec4 s = (uHasMipmaps != 0) ? textureLod(uTex, uv, lod) : texture(uTex, uv);
            sumRgb += s.rgb * s.a;
            sumA += s.a;
        }
    }
    float avgA = sumA / float(samples * samples);
    vec3 avgRgb = (sumA > 1e-5) ? (sumRgb / sumA) : vec3(0.0);
    fragColor = vec4(avgRgb, avgA);
}
)GLSL";

// Optional FXAA anti-aliasing pre-step on m_baseFbo before wavelet/filter passes
const char *kAntiAliasFragSrc = R"GLSL(
#version 330 core
in vec2 vTex;
uniform sampler2D uTex;
uniform vec2 uTexelSize;
out vec4 fragColor;

float aaLuma(vec4 c) {
    vec3 comp = mix(vec3(0.28), c.rgb, c.a);
    return dot(comp, vec3(0.299, 0.587, 0.114));
}

vec4 premulSample(vec2 uv) {
    vec4 s = texture(uTex, clamp(uv, vec2(0.0), vec2(1.0)));
    return vec4(s.rgb * s.a, s.a);
}

vec4 unpremul(vec4 p) {
    vec3 rgb = (p.a > 1e-5) ? clamp(p.rgb / p.a, 0.0, 1.0) : vec3(0.0);
    return vec4(rgb, clamp(p.a, 0.0, 1.0));
}

void main() {
    vec4 cM  = texture(uTex, vTex);
    float lumaM  = aaLuma(cM);
    float lumaNW = aaLuma(texture(uTex, clamp(vTex + vec2(-1.0, -1.0) * uTexelSize, vec2(0.0), vec2(1.0))));
    float lumaNE = aaLuma(texture(uTex, clamp(vTex + vec2( 1.0, -1.0) * uTexelSize, vec2(0.0), vec2(1.0))));
    float lumaSW = aaLuma(texture(uTex, clamp(vTex + vec2(-1.0,  1.0) * uTexelSize, vec2(0.0), vec2(1.0))));
    float lumaSE = aaLuma(texture(uTex, clamp(vTex + vec2( 1.0,  1.0) * uTexelSize, vec2(0.0), vec2(1.0))));

    float lumaMin = min(lumaM, min(min(lumaNW, lumaNE), min(lumaSW, lumaSE)));
    float lumaMax = max(lumaM, max(max(lumaNW, lumaNE), max(lumaSW, lumaSE)));
    float lumaRange = lumaMax - lumaMin;

    if (lumaRange < max(0.0312, lumaMax * 0.125)) {
        fragColor = cM;
        return;
    }

    vec2 dir;
    dir.x = -((lumaNW + lumaNE) - (lumaSW + lumaSE));
    dir.y =  ((lumaNW + lumaSW) - (lumaNE + lumaSE));

    float dirReduce = max((lumaNW + lumaNE + lumaSW + lumaSE) * (0.25 * 0.125), 1.0 / 128.0);
    float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);
    dir = clamp(dir * rcpDirMin, vec2(-8.0), vec2(8.0)) * uTexelSize;

    vec4 pA = 0.5 * (
        premulSample(vTex + dir * (1.0 / 3.0 - 0.5)) +
        premulSample(vTex + dir * (2.0 / 3.0 - 0.5)));
    vec4 pB = pA * 0.5 + 0.25 * (
        premulSample(vTex + dir * -0.5) +
        premulSample(vTex + dir *  0.5));

    vec4 cA = unpremul(pA);
    vec4 cB = unpremul(pB);
    float lumaB = aaLuma(cB);
    fragColor = (lumaB < lumaMin || lumaB > lumaMax) ? cA : cB;
}
)GLSL";

// Separable 5-tap B3-spline à-trous wavelet pass: (1, 4, 6, 4, 1) / 16
const char *kWaveletVertSrc = R"GLSL(
#version 330 core
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aTex;
out vec2 vTex;
void main() {
    gl_Position = vec4(aPos, 0.0, 1.0);
    vTex = aTex;
}
)GLSL";

const char *kWaveletFragSrc = R"GLSL(
#version 330 core
in vec2 vTex;
uniform sampler2D uTex;
uniform vec2 uStep; // (d / width, 0) for X pass, (0, d / height) for Y pass
out vec4 fragColor;
void main() {
    vec4 c0 = texture(uTex, clamp(vTex - 2.0 * uStep, vec2(0.0), vec2(1.0)));
    vec4 c1 = texture(uTex, clamp(vTex - 1.0 * uStep, vec2(0.0), vec2(1.0)));
    vec4 c2 = texture(uTex, vTex);
    vec4 c3 = texture(uTex, clamp(vTex + 1.0 * uStep, vec2(0.0), vec2(1.0)));
    vec4 c4 = texture(uTex, clamp(vTex + 2.0 * uStep, vec2(0.0), vec2(1.0)));
    vec3 rgb = (c0.rgb + 4.0 * c1.rgb + 6.0 * c2.rgb + 4.0 * c3.rgb + c4.rgb) * (1.0 / 16.0);
    fragColor = vec4(rgb, c2.a);
}
)GLSL";

// Pass 2: all built-in channel isolations, contact sheets, and checkerboard backdrop
const char *kFilterVertSrc = R"GLSL(
#version 330 core
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aTex;
out vec2 vTex;
void main() {
    gl_Position = vec4(aPos, 0.0, 1.0);
    vTex = aTex;
}
)GLSL";

const char *kFilterFragSrc = R"GLSL(
#version 330 core
in vec2 vTex;
uniform sampler2D uBase;
uniform sampler2D uWav0; // cur_1 (fine)
uniform sampler2D uWav1; // cur_2 (mid)
uniform sampler2D uWav2; // cur_3 (coarse)
uniform sampler2D uWav3; // cur_4 (base)
uniform int uMode;       // GpuPreviewFilter int value
uniform int uGreyscale;
uniform vec2 uViewportSize;
uniform float uBlurScale;
out vec4 fragColor;

vec3 rgbToHsv(vec3 c) {
    float maxv = max(max(c.r, c.g), c.b);
    float minv = min(min(c.r, c.g), c.b);
    float delta = maxv - minv;
    float h = 0.0;
    if (delta > 1e-6) {
        if (maxv == c.r) {
            h = mod((c.g - c.b) / delta, 6.0);
        } else if (maxv == c.g) {
            h = (c.b - c.r) / delta + 2.0;
        } else {
            h = (c.r - c.g) / delta + 4.0;
        }
        h *= 60.0;
        if (h < 0.0) h += 360.0;
    }
    float s = (maxv > 1e-6) ? (delta / maxv) : 0.0;
    return vec3(h, s, maxv);
}

vec3 hueColorRgb(float hDeg, float s) {
    if (s < 0.02) {
        return vec3(128.0 / 255.0);
    }
    float hp = hDeg / 60.0;
    float i = floor(hp);
    float f = hp - i;
    int sector = int(mod(i, 6.0));
    float q = 1.0 - f;
    float t = f;
    if (sector == 0) return vec3(1.0, t, 0.0);
    if (sector == 1) return vec3(q, 1.0, 0.0);
    if (sector == 2) return vec3(0.0, 1.0, t);
    if (sector == 3) return vec3(0.0, q, 1.0);
    if (sector == 4) return vec3(t, 0.0, 1.0);
    return vec3(1.0, 0.0, q);
}

float srgbToLin(float c) {
    return (c <= 0.04045) ? (c / 12.92) : pow((c + 0.055) / 1.055, 2.4);
}

float labL(vec4 rgba) {
    // Alpha composited over white, matching custompreview.py _lab_l
    vec3 rgb = rgba.rgb * rgba.a + vec3(1.0 - rgba.a);
    vec3 lin = vec3(srgbToLin(rgb.r), srgbToLin(rgb.g), srgbToLin(rgb.b));
    float y = lin.r * 0.2126 + lin.g * 0.7152 + lin.b * 0.0722;
    const float eps = 216.0 / 24389.0; // (6/29)^3
    const float k = 24389.0 / 27.0;
    float fy = (y > eps) ? pow(y, 1.0 / 3.0) : (y * (k / 116.0) + 4.0 / 29.0);
    float lstar = 116.0 * fy - 16.0;
    return clamp(lstar / 100.0, 0.0, 1.0);
}

vec3 overChecker(vec4 c) {
    vec2 cell = floor(gl_FragCoord.xy / 8.0);
    float chk = mod(cell.x + cell.y, 2.0);
    vec3 bg = mix(vec3(0.24), vec3(0.32), chk);
    return mix(bg, c.rgb, c.a);
}

vec3 evalSplitPane(int pane, bool alt, vec2 uv) {
    vec4 rgba = texture(uBase, uv);
    if (pane == 0) {
        return vec3(labL(rgba));
    }
    vec3 hsv = rgbToHsv(rgba.rgb);
    if (pane == 1) {
        float sat = alt ? (1.0 - hsv.y) : hsv.y;
        return vec3(clamp(sat, 0.0, 1.0));
    }
    if (pane == 2) {
        return alt ? overChecker(rgba) : vec3(clamp(hsv.x / 360.0, 0.0, 1.0));
    }
    return hueColorRgb(hsv.x, hsv.y);
}

// Kuwahara edge-preserving painterly simplification filter (4-quadrant min-variance).
// Scale-invariant across docker sizes/HiDPI and responsive to uBlurScale.
// Uses R=4 (100 taps/px vs 144 for R=5 -> 31% fewer fetches) with compensated
// stepScale so visual smoothing radius stays identical.
vec3 evalKuwahara4(vec2 uv) {
    vec2 vp = max(uViewportSize, vec2(1.0));
    float refDim = max(64.0, sqrt(vp.x * vp.y));
    float stepScale = max(1.0, (refDim / 256.0) * max(0.25, uBlurScale));
    vec2 stepUv = (stepScale / vp);

    const int R = 4;
    const float invN = 1.0 / float((R + 1) * (R + 1));
    vec4 center = texture(uBase, uv);
    vec3 bestMean = center.rgb;
    float bestVar = 1e9;

    for (int q = 0; q < 4; ++q) {
        int x0 = (q == 0 || q == 2) ? -R : 0;
        int x1 = (q == 0 || q == 2) ? 0  : R;
        int y0 = (q == 0 || q == 1) ? -R : 0;
        int y1 = (q == 0 || q == 1) ? 0  : R;

        vec3 sum = vec3(0.0);
        vec3 sum2 = vec3(0.0);
        for (int dy = y0; dy <= y1; ++dy) {
            for (int dx = x0; dx <= x1; ++dx) {
                vec3 c = texture(uBase, clamp(uv + vec2(float(dx), float(dy)) * stepUv, vec2(0.0), vec2(1.0))).rgb;
                sum += c;
                sum2 += c * c;
            }
        }
        vec3 mean = sum * invN;
        vec3 var3 = max(sum2 * invN - mean * mean, vec3(0.0));
        float v = var3.r + var3.g + var3.b;
        if (v < bestVar) {
            bestVar = v;
            bestMean = mean;
        }
    }
    return overChecker(vec4(bestMean, center.a));
}

// G'MIC `fx_posterize 67.2,15.9,1,2,0,0,1,0,50,50` port:
// strong pre-smoothing (67.2) + 2-level posterization ($4 = 2)
vec3 evalPosterize(vec2 uv) {
    vec4 s = texture(uWav2, uv);
    // 2 levels -> quantize to 2 bins (0.0, 0.5, 1.0 -> 2 intervals)
    const float levels = 2.0;
    vec3 q = floor(s.rgb * levels + 0.5) / levels;
    return overChecker(vec4(clamp(q, 0.0, 1.0), s.a));
}

// G'MIC `fx_LCE 80,0.5,1,1,0,0` port:
// luminance-only local contrast enhancement (radius ~80, amount 0.5, channels=luminance)
vec3 evalLocalContrastLce(vec2 uv) {
    vec4 base = texture(uBase, uv);
    vec3 low = texture(uWav3, uv).rgb;
    float yBase = dot(base.rgb, vec3(0.2126, 0.7152, 0.0722));
    float yLow  = dot(low,      vec3(0.2126, 0.7152, 0.0722));
    float yNew  = clamp(yBase + (yBase - yLow) * 0.5, 0.0, 1.0);
    vec3 outRgb = (yBase > 1e-4) ? clamp(base.rgb * (yNew / yBase), 0.0, 1.0) : vec3(yNew);
    return overChecker(vec4(outRgb, base.a));
}

// G'MIC `cartoon 3,200,20,0,0,7,0,50,50` port:
// smoothness=3, sharpening=200, threshold=20, thickness=0 (no ink outlines),
// color=0 (no chroma boost), quantization=7
vec3 evalCartoonMid(vec2 uv) {
    vec4 sm = texture(uWav1, uv);
    vec3 coarse = texture(uWav2, uv).rgb;
    vec3 sharp = clamp(sm.rgb + (sm.rgb - coarse) * 1.0, 0.0, 1.0);
    const float levels = 7.0;
    vec3 quant = floor(sharp * levels + 0.5) / levels;
    return overChecker(vec4(clamp(quant, 0.0, 1.0), sm.a));
}

vec3 evalDetailBand(vec3 hi, vec3 lo, float gain) {
    return clamp(vec3(0.5) + (hi - lo) * gain, 0.0, 1.0);
}

vec3 evalMorph(vec2 uv, int radius, bool isDilate, int shape) {
    // shape: 0 = square, 1 = circle, 2 = octagon
    vec2 vp = max(uViewportSize, vec2(1.0));
    float refDim = max(64.0, sqrt(vp.x * vp.y));
    float stepScale = max(1.0, (refDim / 480.0) * max(0.25, uBlurScale));
    vec2 stepUv = stepScale / vp;
    vec4 center = texture(uBase, uv);
    vec3 acc = center.rgb;
    float rF = float(radius);
    for (int dy = -radius; dy <= radius; ++dy) {
        for (int dx = -radius; dx <= radius; ++dx) {
            if (shape == 1 && float(dx * dx + dy * dy) > rF * rF + 0.25) continue;
            if (shape == 2 && (abs(dx) + abs(dy)) > int(ceil(rF * 1.45))) continue;
            vec3 c = texture(uBase, clamp(uv + vec2(float(dx), float(dy)) * stepUv, vec2(0.0), vec2(1.0))).rgb;
            acc = isDilate ? max(acc, c) : min(acc, c);
        }
    }
    return overChecker(vec4(acc, center.a));
}

// Fast 9-sample (3x3 ring scaled to radius) luminance-ordered median approximation
vec3 evalMedian(vec2 uv, float radiusPx) {
    vec2 vp = max(uViewportSize, vec2(1.0));
    float refDim = max(64.0, sqrt(vp.x * vp.y));
    float r = max(1.0, radiusPx * (refDim / 500.0) * max(0.25, uBlurScale));
    vec2 stepUv = (r * 0.5) / vp;
    vec4 center = texture(uBase, uv);

    vec3 samples[9];
    float lumas[9];
    int k = 0;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            vec2 sUv = clamp(uv + vec2(float(dx), float(dy)) * stepUv, vec2(0.0), vec2(1.0));
            vec3 c = texture(uBase, sUv).rgb;
            samples[k] = c;
            lumas[k] = dot(c, vec3(0.2126, 0.7152, 0.0722));
            ++k;
        }
    }
    // Partial selection sort up to index 4 (median of 9)
    for (int i = 0; i <= 4; ++i) {
        int minIdx = i;
        for (int j = i + 1; j < 9; ++j) {
            if (lumas[j] < lumas[minIdx]) minIdx = j;
        }
        float tl = lumas[i]; lumas[i] = lumas[minIdx]; lumas[minIdx] = tl;
        vec3 tc = samples[i]; samples[i] = samples[minIdx]; samples[minIdx] = tc;
    }
    return overChecker(vec4(samples[4], center.a));
}

// Bilateral / edge-preserving PDE flow approximation
vec3 evalPdeFlow(vec2 uv) {
    vec2 vp = max(uViewportSize, vec2(1.0));
    float refDim = max(64.0, sqrt(vp.x * vp.y));
    vec2 stepUv = max(1.0, (refDim / 360.0) * max(0.25, uBlurScale)) / vp;
    vec4 center = texture(uBase, uv);
    vec3 sum = vec3(0.0);
    float wSum = 0.0;
    const float invTwoSigmaS2 = 1.0 / (2.0 * 9.0);
    const float invTwoSigmaR2 = 1.0 / (2.0 * 0.018);
    for (int dy = -3; dy <= 3; ++dy) {
        for (int dx = -3; dx <= 3; ++dx) {
            vec3 c = texture(uBase, clamp(uv + vec2(float(dx), float(dy)) * stepUv, vec2(0.0), vec2(1.0))).rgb;
            vec3 diff = c - center.rgb;
            float w = exp(-float(dx * dx + dy * dy) * invTwoSigmaS2 - dot(diff, diff) * invTwoSigmaR2);
            sum += c * w;
            wSum += w;
        }
    }
    return overChecker(vec4(sum / max(wSum, 1e-5), center.a));
}

float hash21(vec2 p) {
    p = fract(p * vec2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return fract(p.x * p.y);
}

vec3 evalSharpAbstract(vec2 uv) {
    vec3 k = evalKuwahara4(uv);
    vec2 px = 1.0 / max(uViewportSize, vec2(1.0));
    vec3 n = texture(uBase, clamp(uv + vec2(0.0,  px.y), vec2(0.0), vec2(1.0))).rgb;
    vec3 s = texture(uBase, clamp(uv + vec2(0.0, -px.y), vec2(0.0), vec2(1.0))).rgb;
    vec3 e = texture(uBase, clamp(uv + vec2( px.x, 0.0), vec2(0.0), vec2(1.0))).rgb;
    vec3 w = texture(uBase, clamp(uv + vec2(-px.x, 0.0), vec2(0.0), vec2(1.0))).rgb;
    vec3 lap = (4.0 * texture(uBase, uv).rgb - (n + s + e + w));
    return clamp(k + lap * 0.45, 0.0, 1.0);
}

vec3 evalCartoonSoft(vec2 uv) {
    vec4 sm = texture(uWav1, uv);
    vec3 coarse = texture(uWav2, uv).rgb;
    vec3 sharp = clamp(sm.rgb + (sm.rgb - coarse) * 0.5, 0.0, 1.0);
    const float levels = 6.0;
    vec3 quant = floor(sharp * levels + 0.5) / levels;
    return overChecker(vec4(clamp(quant, 0.0, 1.0), sm.a));
}

vec3 evalCartoonHard(vec2 uv) {
    vec4 sm = texture(uWav0, uv);
    vec3 coarse = texture(uWav2, uv).rgb;
    vec3 sharp = clamp(sm.rgb + (sm.rgb - coarse) * 1.4, 0.0, 1.0);
    const float levels = 9.0;
    vec3 quant = floor(sharp * levels + 0.5) / levels;
    return overChecker(vec4(clamp(quant, 0.0, 1.0), sm.a));
}

vec3 evalCutout(vec2 uv) {
    vec4 sm = texture(uWav2, uv);
    const float levels = 4.0;
    vec3 quant = floor(sm.rgb * levels + 0.5) / levels;
    return overChecker(vec4(clamp(quant, 0.0, 1.0), sm.a));
}

vec3 evalVectorPainting(vec2 uv) {
    vec3 k = evalKuwahara4(uv);
    float y = dot(k, vec3(0.2126, 0.7152, 0.0722));
    vec3 boosted = mix(vec3(y), k, 1.22);
    return clamp((boosted - 0.5) * 1.08 + 0.5, 0.0, 1.0);
}

vec3 evalRetinex(vec2 uv) {
    vec4 base = texture(uBase, uv);
    vec3 b = max(base.rgb, vec3(1e-3));
    vec3 l1 = max(texture(uWav1, uv).rgb, vec3(1e-3));
    vec3 l2 = max(texture(uWav2, uv).rgb, vec3(1e-3));
    vec3 l3 = max(texture(uWav3, uv).rgb, vec3(1e-3));
    vec3 msr = (log(b) - log(l1) + log(b) - log(l2) + log(b) - log(l3)) * (1.0 / 3.0);
    vec3 outRgb = clamp(0.5 + msr * 0.45, 0.0, 1.0);
    return overChecker(vec4(outRgb, base.a));
}

vec3 evalPopShadows(vec2 uv) {
    vec4 base = texture(uBase, uv);
    vec3 low = texture(uWav3, uv).rgb;
    float yBase = dot(base.rgb, vec3(0.2126, 0.7152, 0.0722));
    float yLow  = dot(low,      vec3(0.2126, 0.7152, 0.0722));
    float shadowMask = pow(clamp(1.0 - yLow, 0.0, 1.0), 1.8);
    float yNew = clamp(yBase + shadowMask * 0.28 + (yBase - yLow) * shadowMask * 0.55, 0.0, 1.0);
    vec3 outRgb = (yBase > 1e-4) ? clamp(base.rgb * (yNew / yBase), 0.0, 1.0) : vec3(yNew);
    return overChecker(vec4(outRgb, base.a));
}

vec3 evalEqualizeHsv(vec2 uv) {
    vec4 base = texture(uBase, uv);
    vec3 c = base.rgb;
    // Balanced S-curve + slight chroma lift
    vec3 curved = clamp((c - 0.5) * 1.18 + 0.5, 0.0, 1.0);
    float y = dot(curved, vec3(0.2126, 0.7152, 0.0722));
    vec3 outRgb = clamp(mix(vec3(y), curved, 1.15), 0.0, 1.0);
    return overChecker(vec4(outRgb, base.a));
}

vec3 evalDeblur(vec2 uv) {
    vec4 base = texture(uBase, uv);
    vec3 sm = texture(uWav0, uv).rgb;
    vec2 px = 1.0 / max(uViewportSize, vec2(1.0));
    vec3 mn = base.rgb;
    vec3 mx = base.rgb;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            vec3 n = texture(uBase, clamp(uv + vec2(float(dx), float(dy)) * px, vec2(0.0), vec2(1.0))).rgb;
            mn = min(mn, n);
            mx = max(mx, n);
        }
    }
    vec3 sharp = base.rgb + (base.rgb - sm) * 1.4;
    vec3 outRgb = clamp(clamp(sharp, mn - 0.05, mx + 0.05), 0.0, 1.0);
    return overChecker(vec4(outRgb, base.a));
}

void main() {
    vec3 rgb = vec3(0.0);

    // Filter mode enum values must match GpuPreviewFilter
    if (uMode == 0 || (uMode >= 19 && uMode <= 22)) {
        // Normal or Distance 1..4 (already scaled in uBase)
        rgb = overChecker(texture(uBase, vTex));
    } else if (uMode == 1) {
        // Lab(L)
        rgb = vec3(labL(texture(uBase, vTex)));
    } else if (uMode == 2) {
        // HSV(S) (inv) (inverted 1 - S, matching 4-split (alt) saturation pane)
        vec3 hsv = rgbToHsv(texture(uBase, vTex).rgb);
        rgb = vec3(clamp(1.0 - hsv.y, 0.0, 1.0));
    } else if (uMode == 3) {
        // HSV(S) (non-inverted S, matching 4-split saturation pane)
        vec3 hsv = rgbToHsv(texture(uBase, vTex).rgb);
        rgb = vec3(clamp(hsv.y, 0.0, 1.0));
    } else if (uMode == 4) {
        // HSV(V)
        vec3 hsv = rgbToHsv(texture(uBase, vTex).rgb);
        rgb = vec3(hsv.z);
    } else if (uMode == 5) {
        // HSV(H)(1)
        vec3 hsv = rgbToHsv(texture(uBase, vTex).rgb);
        rgb = vec3(fract((hsv.x * 1.9225) / 255.0));
    } else if (uMode == 6) {
        // HSV(H)(2)
        vec3 hsv = rgbToHsv(texture(uBase, vTex).rgb);
        rgb = vec3(fract((hsv.x * 2.845) / 255.0));
    } else if (uMode == 7) {
        // HSV(H)(3)
        vec3 hsv = rgbToHsv(texture(uBase, vTex).rgb);
        rgb = vec3(fract((hsv.x * 0.71125) / 255.0));
    } else if (uMode == 8) {
        // HSV(H) color
        vec3 hsv = rgbToHsv(texture(uBase, vTex).rgb);
        rgb = hueColorRgb(hsv.x, hsv.y);
    } else if (uMode == 9) {
        // 2-split (alt) fallback inside a multi-view cell: inverted saturation + normal
        vec2 cellUv = vec2(fract(vTex.x * 2.0), vTex.y);
        rgb = (vTex.x < 0.5)
            ? evalSplitPane(1, true, cellUv)
            : overChecker(texture(uBase, cellUv));
    } else if (uMode == 10 || uMode == 11) {
        // 4-split (10) or 4-split alt (11): 2x2 contact sheet (top-to-bottom)
        bool alt = (uMode == 11);
        float topDownY = 1.0 - vTex.y;
        int col = (vTex.x >= 0.5) ? 1 : 0;
        int row = (topDownY >= 0.5) ? 1 : 0;
        vec2 cellUv = vec2(fract(vTex.x * 2.0), 1.0 - fract(topDownY * 2.0));
        rgb = evalSplitPane(row * 2 + col, alt, cellUv);
    } else if (uMode == 12) {
        // 4-split (alt) + ladder: 3x3 contact sheet
        float topDownY = 1.0 - vTex.y;
        int col = clamp(int(floor(vTex.x * 3.0)), 0, 2);
        int row = clamp(int(floor(topDownY * 3.0)), 0, 2);
        int idx = row * 3 + col;
        vec2 cellUv = vec2(fract(vTex.x * 3.0), 1.0 - fract(topDownY * 3.0));
        if (idx < 4) {
            rgb = evalSplitPane(idx, true, cellUv);
        } else if (idx == 4) {
            rgb = overChecker(texture(uWav3, cellUv));
        } else if (idx == 5) {
            rgb = overChecker(texture(uWav2, cellUv));
        } else if (idx == 6) {
            rgb = overChecker(texture(uWav1, cellUv));
        } else if (idx == 7) {
            rgb = overChecker(texture(uWav0, cellUv));
        } else {
            rgb = vec3(32.0 / 255.0);
        }
    } else if (uMode == 13) {
        // NTSC
        vec3 c = texture(uBase, vTex).rgb;
        rgb = vec3(dot(c, vec3(0.2126, 0.7152, 0.0722)));
    } else if (uMode == 14) {
        // Wavelet ladder - all four (2x2: base, coarse, mid, fine)
        float topDownY = 1.0 - vTex.y;
        int col = (vTex.x >= 0.5) ? 1 : 0;
        int row = (topDownY >= 0.5) ? 1 : 0;
        int idx = row * 2 + col;
        vec2 cellUv = vec2(fract(vTex.x * 2.0), 1.0 - fract(topDownY * 2.0));
        if (idx == 0) rgb = overChecker(texture(uWav3, cellUv));
        else if (idx == 1) rgb = overChecker(texture(uWav2, cellUv));
        else if (idx == 2) rgb = overChecker(texture(uWav1, cellUv));
        else rgb = overChecker(texture(uWav0, cellUv));
    } else if (uMode == 15) {
        rgb = overChecker(texture(uWav3, vTex));
    } else if (uMode == 16) {
        rgb = overChecker(texture(uWav2, vTex));
    } else if (uMode == 17) {
        rgb = overChecker(texture(uWav1, vTex));
    } else if (uMode == 18) {
        rgb = overChecker(texture(uWav0, vTex));
    } else if (uMode == 23) {
        rgb = evalKuwahara4(vTex);
    } else if (uMode == 24) {
        rgb = evalPosterize(vTex);
    } else if (uMode == 25) {
        rgb = evalLocalContrastLce(vTex);
    } else if (uMode == 26) {
        rgb = evalCartoonMid(vTex);
    } else if (uMode == 27) {
        // Distance ladder (2x2 fallback inside multi-view cell)
        float topDownY = 1.0 - vTex.y;
        int col = (vTex.x >= 0.5) ? 1 : 0;
        int row = (topDownY >= 0.5) ? 1 : 0;
        int idx = row * 2 + col;
        vec2 cellUv = vec2(fract(vTex.x * 2.0), 1.0 - fract(topDownY * 2.0));
        if (idx == 0) rgb = overChecker(texture(uBase, cellUv));
        else if (idx == 1) rgb = overChecker(texture(uWav0, cellUv));
        else if (idx == 2) rgb = overChecker(texture(uWav1, cellUv));
        else rgb = overChecker(texture(uWav3, cellUv));
    } else if (uMode == 28) {
        // Detail bands (2x2 fallback inside multi-view cell)
        float topDownY = 1.0 - vTex.y;
        int col = (vTex.x >= 0.5) ? 1 : 0;
        int row = (topDownY >= 0.5) ? 1 : 0;
        int idx = row * 2 + col;
        vec2 cellUv = vec2(fract(vTex.x * 2.0), 1.0 - fract(topDownY * 2.0));
        if (idx == 0) rgb = overChecker(texture(uWav3, cellUv));
        else if (idx == 1) rgb = evalDetailBand(texture(uWav2, cellUv).rgb, texture(uWav3, cellUv).rgb, 3.0);
        else if (idx == 2) rgb = evalDetailBand(texture(uWav1, cellUv).rgb, texture(uWav2, cellUv).rgb, 3.5);
        else rgb = evalDetailBand(texture(uBase, cellUv).rgb, texture(uWav1, cellUv).rgb, 4.0);
    } else if (uMode == 29) {
        rgb = evalDetailBand(texture(uWav2, vTex).rgb, texture(uWav3, vTex).rgb, 3.0);
    } else if (uMode == 30) {
        rgb = evalDetailBand(texture(uWav1, vTex).rgb, texture(uWav2, vTex).rgb, 3.5);
    } else if (uMode == 31) {
        rgb = evalDetailBand(texture(uBase, vTex).rgb, texture(uWav1, vTex).rgb, 4.0);
    } else if (uMode == 32) {
        rgb = overChecker(texture(uWav3, vTex));
    } else if (uMode == 33) {
        // Sharpen [Wavelet 6]
        vec4 b = texture(uBase, vTex);
        vec3 w0 = texture(uWav0, vTex).rgb;
        vec3 w1 = texture(uWav1, vTex).rgb;
        rgb = overChecker(vec4(clamp(b.rgb + (b.rgb - w0) * 0.85 + (w0 - w1) * 0.45, 0.0, 1.0), b.a));
    } else if (uMode == 34) {
        // Local contrast [simple]
        vec4 base = texture(uBase, vTex);
        vec3 mid = texture(uWav2, vTex).rgb;
        float yBase = dot(base.rgb, vec3(0.2126, 0.7152, 0.0722));
        float yMid  = dot(mid,      vec3(0.2126, 0.7152, 0.0722));
        float yNew  = clamp(yBase + (yBase - yMid) * 0.9, 0.0, 1.0);
        vec3 outRgb = (yBase > 1e-4) ? clamp(base.rgb * (yNew / yBase), 0.0, 1.0) : vec3(yNew);
        rgb = overChecker(vec4(outRgb, base.a));
    } else if (uMode == 35) {
        // Sharpen [Multiscale]
        vec4 b = texture(uBase, vTex);
        vec3 w0 = texture(uWav0, vTex).rgb;
        vec3 w1 = texture(uWav1, vTex).rgb;
        vec3 w2 = texture(uWav2, vTex).rgb;
        vec3 outRgb = clamp(b.rgb + (b.rgb - w0) * 0.7 + (w0 - w1) * 0.5 + (w1 - w2) * 0.3, 0.0, 1.0);
        rgb = overChecker(vec4(outRgb, b.a));
    } else if (uMode == 36) {
        // Sharpen [Octave]
        vec4 b = texture(uBase, vTex);
        vec3 w1 = texture(uWav1, vTex).rgb;
        vec3 w2 = texture(uWav2, vTex).rgb;
        vec3 outRgb = clamp(b.rgb + (b.rgb - w1) * 0.9 + (w1 - w2) * 0.5, 0.0, 1.0);
        rgb = overChecker(vec4(outRgb, b.a));
    } else if (uMode == 37) {
        rgb = evalSharpAbstract(vTex);
    } else if (uMode == 38) {
        rgb = evalCartoonSoft(vTex);
    } else if (uMode == 39) {
        rgb = evalCartoonHard(vTex);
    } else if (uMode == 40) {
        rgb = evalCutout(vTex);
    } else if (uMode == 41) {
        rgb = evalVectorPainting(vTex);
    } else if (uMode == 42) {
        // Adjust colors
        vec4 b = texture(uBase, vTex);
        vec3 outRgb = clamp((b.rgb - 0.5) * 1.12 + 0.5 + 0.04, 0.0, 1.0);
        rgb = overChecker(vec4(outRgb, b.a));
    } else if (uMode == 43) {
        // Boost chroma
        vec4 b = texture(uBase, vTex);
        float y = dot(b.rgb, vec3(0.2126, 0.7152, 0.0722));
        rgb = overChecker(vec4(clamp(mix(vec3(y), b.rgb, 1.45), 0.0, 1.0), b.a));
    } else if (uMode == 44) {
        // Channels (R|G|B) fallback inside multi-view cell
        int strip = clamp(int(floor(vTex.x * 3.0)), 0, 2);
        vec2 cellUv = vec2(fract(vTex.x * 3.0), vTex.y);
        vec3 c = texture(uBase, cellUv).rgb;
        rgb = vec3(strip == 0 ? c.r : (strip == 1 ? c.g : c.b));
    } else if (uMode == 45) {
        rgb = evalRetinex(vTex);
    } else if (uMode == 46) {
        rgb = evalEqualizeHsv(vTex);
    } else if (uMode == 47) {
        rgb = evalPopShadows(vTex);
    } else if (uMode == 48) {
        // Blur
        rgb = overChecker(texture(uWav2, vTex));
    } else if (uMode == 49) {
        // Freaky details
        vec4 b = texture(uBase, vTex);
        vec3 w2 = texture(uWav2, vTex).rgb;
        rgb = overChecker(vec4(clamp(b.rgb + (b.rgb - w2) * 1.5, 0.0, 1.0), b.a));
    } else if (uMode == 50) {
        // Mighty details
        vec4 b = texture(uBase, vTex);
        vec3 w1 = texture(uWav1, vTex).rgb;
        vec3 w3 = texture(uWav3, vTex).rgb;
        rgb = overChecker(vec4(clamp(b.rgb + (b.rgb - w1) * 1.0 + (w1 - w3) * 0.7, 0.0, 1.0), b.a));
    } else if (uMode == 51) {
        rgb = evalDeblur(vTex);
    } else if (uMode == 52) {
        // Deform
        vec2 disp = vec2(sin(vTex.y * 22.0 + cos(vTex.x * 17.0)),
                         cos(vTex.x * 22.0 + sin(vTex.y * 17.0))) * 0.015 * max(0.25, uBlurScale);
        rgb = overChecker(texture(uBase, clamp(vTex + disp, vec2(0.0), vec2(1.0))));
    } else if (uMode == 53) {
        // Textured glass
        vec2 cell = floor(vTex * max(uViewportSize, vec2(1.0)) * 0.5);
        vec2 jitter = (vec2(hash21(cell), hash21(cell + 17.3)) - 0.5) * 0.018 * max(0.25, uBlurScale);
        rgb = overChecker(texture(uBase, clamp(vTex + jitter, vec2(0.0), vec2(1.0))));
    } else if (uMode == 54) {
        // Mosaic
        float tiles = max(8.0, 48.0 / max(0.25, uBlurScale));
        vec2 vp = max(uViewportSize, vec2(1.0));
        vec2 grid = vec2(tiles, tiles * (vp.y / vp.x));
        vec2 mUv = (floor(vTex * grid) + 0.5) / grid;
        rgb = overChecker(texture(uBase, clamp(mUv, vec2(0.0), vec2(1.0))));
    } else if (uMode == 55) {
        rgb = evalMorph(vTex, 2, false, 0);
    } else if (uMode == 56) {
        rgb = evalMorph(vTex, 2, false, 1);
    } else if (uMode == 57) {
        rgb = evalMorph(vTex, 3, true, 2);
    } else if (uMode == 58) {
        rgb = evalMorph(vTex, 4, true, 0);
    } else if (uMode == 59) {
        rgb = evalPdeFlow(vTex);
    } else if (uMode == 60) {
        rgb = evalMedian(vTex, 14.0);
    } else if (uMode == 61) {
        rgb = evalMedian(vTex, 10.0);
    } else if (uMode == 62) {
        rgb = evalMedian(vTex, 5.0);
    } else if (uMode == 996) {
        rgb = vec3(texture(uBase, vTex).r);
    } else if (uMode == 997) {
        rgb = vec3(texture(uBase, vTex).g);
    } else if (uMode == 998) {
        rgb = vec3(texture(uBase, vTex).b);
    } else if (uMode == 999) {
        // Raw HSV(H) greyscale ramp (used by 4-split pane 2)
        vec3 hsv = rgbToHsv(texture(uBase, vTex).rgb);
        rgb = vec3(clamp(hsv.x / 360.0, 0.0, 1.0));
    }

    if (uGreyscale != 0) {
        float l = dot(rgb, vec3(0.2126, 0.7152, 0.0722));
        rgb = vec3(l);
    }

    fragColor = vec4(rgb, 1.0);
}
)GLSL";

struct FilterEntry {
    GpuPreviewFilter id;
    const char *name;
};

constexpr FilterEntry kFilters[] = {
    { GpuPreviewFilter::Normal,             "Normal" },
    { GpuPreviewFilter::LabL,               "Lab(L)" },
    { GpuPreviewFilter::HsvSInv,            "HSV(S) (inv)" },
    { GpuPreviewFilter::HsvS,               "HSV(S)" },
    { GpuPreviewFilter::HsvV,               "HSV(V)" },
    { GpuPreviewFilter::HsvH1,              "HSV(H)(1)" },
    { GpuPreviewFilter::HsvH2,              "HSV(H)(2)" },
    { GpuPreviewFilter::HsvH3,              "HSV(H)(3)" },
    { GpuPreviewFilter::HsvHColor,          "HSV(H)" },
    { GpuPreviewFilter::TwoSplitAlt,        "2-split (alt)" },
    { GpuPreviewFilter::FourSplit,          "4-split" },
    { GpuPreviewFilter::FourSplitAlt,       "4-split (alt)" },
    { GpuPreviewFilter::FourSplitAltLadder, "4-split (alt) + ladder" },
    { GpuPreviewFilter::Ntsc,               "NTSC" },
    { GpuPreviewFilter::WaveletSheet,       "Wavelet ladder - all four" },
    { GpuPreviewFilter::WaveletBase,        "Wavelet 1 - base only" },
    { GpuPreviewFilter::WaveletCoarse,      "Wavelet 2 - plus coarse" },
    { GpuPreviewFilter::WaveletMid,         "Wavelet 3 - plus mid" },
    { GpuPreviewFilter::WaveletFine,        "Wavelet 4 - plus fine" },
    { GpuPreviewFilter::Distance1,          "Distance 1 - a step back" },
    { GpuPreviewFilter::Distance2,          "Distance 2 - across the room" },
    { GpuPreviewFilter::Distance3,          "Distance 3 - phone" },
    { GpuPreviewFilter::Distance4,          "Distance 4 - thumbnail" },
    { GpuPreviewFilter::Kuwahara4,           "Kuwahara 4" },
    { GpuPreviewFilter::Posterize,           "Posterize" },
    { GpuPreviewFilter::LocalContrastLce,    "Local contrast [LCE]" },
    { GpuPreviewFilter::CartoonMid,          "Cartoon (mid)" },
    { GpuPreviewFilter::DistanceLadder,      "Distance ladder" },
    { GpuPreviewFilter::DetailBands,         "Detail bands" },
    { GpuPreviewFilter::DetailBandCoarse,    "Detail band - coarse" },
    { GpuPreviewFilter::DetailBandMid,       "Detail band - mid" },
    { GpuPreviewFilter::DetailBandFine,      "Detail band - fine" },
    { GpuPreviewFilter::SquintBase,          "Squint (base)" },
    { GpuPreviewFilter::SharpenWavelet6,     "Sharpen [Wavelet 6]" },
    { GpuPreviewFilter::LocalContrastSimple, "Local contrast [simple]" },
    { GpuPreviewFilter::SharpenMultiscale,   "Sharpen [Multiscale]" },
    { GpuPreviewFilter::SharpenOctave,       "Sharpen [Octave]" },
    { GpuPreviewFilter::SharpAbstract,       "Sharp abstract" },
    { GpuPreviewFilter::CartoonSoft,         "Cartoon (soft)" },
    { GpuPreviewFilter::CartoonHard,         "Cartoon (hard)" },
    { GpuPreviewFilter::Cutout,              "Cutout" },
    { GpuPreviewFilter::VectorPainting,      "Vector painting" },
    { GpuPreviewFilter::AdjustColors,        "Adjust colors" },
    { GpuPreviewFilter::BoostChroma,         "Boost chroma" },
    { GpuPreviewFilter::ChannelsRGB,         "Channels (R|G|B)" },
    { GpuPreviewFilter::Retinex,             "Retinex" },
    { GpuPreviewFilter::EqualizeHsv,         "Equalize HSV" },
    { GpuPreviewFilter::PopShadows,          "Pop shadows" },
    { GpuPreviewFilter::Blur,                "Blur" },
    { GpuPreviewFilter::FreakyDetails,       "Freaky details" },
    { GpuPreviewFilter::MightyDetails,       "Mighty details" },
    { GpuPreviewFilter::Deblur,              "Deblur" },
    { GpuPreviewFilter::Deform,              "Deform" },
    { GpuPreviewFilter::TexturedGlass,       "Textured glass" },
    { GpuPreviewFilter::Mosaic,              "Mosaic" },
    { GpuPreviewFilter::Erode5,              "Erode 5" },
    { GpuPreviewFilter::ErodeCirc3,          "Erode circ 3" },
    { GpuPreviewFilter::DilateOct7,          "Dilate oct 7" },
    { GpuPreviewFilter::Dilate10,            "Dilate 10" },
    { GpuPreviewFilter::PdeFlow,             "PDE flow" },
    { GpuPreviewFilter::Median25,            "Median 25" },
    { GpuPreviewFilter::Median20,            "Median 20" },
    { GpuPreviewFilter::Median10,            "Median 10" },
};

} // namespace

QString GpuPreviewGLWidget::filterName(GpuPreviewFilter f)
{
    for (const auto &e : kFilters) {
        if (e.id == f) {
            return QString::fromLatin1(e.name);
        }
    }
    return QStringLiteral("Normal");
}

GpuPreviewFilter GpuPreviewGLWidget::filterFromName(const QString &name)
{
    for (const auto &e : kFilters) {
        if (name == QLatin1String(e.name)) {
            return e.id;
        }
    }
    return GpuPreviewFilter::Normal;
}

namespace {

inline bool isIgnoredPreviewNode(const KisNodeSP &node)
{
    return node && node->name().contains(QStringLiteral("[ignore]"), Qt::CaseInsensitive);
}

bool hasVisibleIgnoredNode(const KisNodeSP &node)
{
    if (!node || !node->visible()) return false;
    if (isIgnoredPreviewNode(node)) return true;
    for (KisNodeSP child = node->firstChild(); child; child = child->nextSibling()) {
        if (hasVisibleIgnoredNode(child)) return true;
    }
    return false;
}

bool groupHasChildWithChannelFlags(const KisGroupLayer *group)
{
    for (KisNodeSP c = group->firstChild(); c; c = c->nextSibling()) {
        if (auto *cl = dynamic_cast<KisLayer *>(c.data())) {
            if (!cl->channelFlags().isEmpty()) return true;
        }
    }
    return false;
}

void compositeNodeWorker(KisNodeSP node, KisPaintDeviceSP dst,
                         const QRect &rect, int time)
{
    if (!node || !node->visible() || isIgnoredPreviewNode(node)) return;
    if (KisGpuMergeHook::isGpuStrokeActive()) return;

    KisLayer *layer = dynamic_cast<KisLayer *>(node.data());
    if (!layer) return;

    if (auto *group = dynamic_cast<KisGroupLayer *>(layer)) {
        // Fast & exact path for non-root groups without visible [ignore]
        // descendants when rendering the current frame (preserves group masks,
        // layer styles, clipping, etc.).
        if (time < 0 && group->parent() != nullptr && !group->passThroughMode()
            && !hasVisibleIgnoredNode(node)) {
            KisPaintDeviceSP srcDev = group->projection();
            if (srcDev) {
                KisPainter painter(dst);
                painter.setOpacityU8(group->opacity());
                painter.setCompositeOpId(group->compositeOpId());
                painter.setChannelFlags(group->channelFlags());
                painter.bitBlt(rect.topLeft(), srcDev, rect);
            }
            return;
        }

        const bool needsTemp = (group->parent() != nullptr) &&
                               !group->passThroughMode() &&
                               (group->opacity() < OPACITY_OPAQUE_U8 ||
                                group->compositeOpId() != COMPOSITE_OVER ||
                                !group->channelFlags().isEmpty() ||
                                groupHasChildWithChannelFlags(group));
        KisPaintDeviceSP target = needsTemp
                                      ? KisPaintDeviceSP(new KisPaintDevice(dst->colorSpace()))
                                      : dst;
        KisNodeSP child = group->firstChild();
        while (child) {
            compositeNodeWorker(child, target, rect, time);
            if (KisGpuMergeHook::isGpuStrokeActive()) return;
            child = child->nextSibling();
        }
        if (needsTemp) {
            KisPainter p(dst);
            p.setOpacityU8(group->opacity());
            p.setCompositeOpId(group->compositeOpId());
            p.setChannelFlags(group->channelFlags());
            p.bitBlt(rect.topLeft(), target, rect);
        }
        return;
    }

    KisPaintDeviceSP srcDev;
    if (time >= 0 && layer->isAnimated()) {
        if (auto *rkc = dynamic_cast<KisRasterKeyframeChannel *>(
                layer->getKeyframeChannel(KisKeyframeChannel::Raster.id(), false))) {
            KisRasterKeyframeSP kf = rkc->activeKeyframeAt<KisRasterKeyframe>(time);
            if (!kf) return;
            srcDev = new KisPaintDevice(layer->paintDevice()->colorSpace());
            kf->writeFrameToDevice(srcDev);
        }
    }
    if (!srcDev) {
        srcDev = layer->projection();
    }
    if (!srcDev) return;

    KisPainter painter(dst);
    painter.setOpacityU8(layer->opacity());
    painter.setCompositeOpId(layer->compositeOpId());
    painter.setChannelFlags(layer->channelFlags());
    painter.bitBlt(rect.topLeft(), srcDev, rect);
}

// True premultiplied area-averaging (box filter) downsampler for KisPaintDevice.
// Eliminates nearest-neighbor aliasing from KisPaintDevice::createThumbnailDevice()
// while aborting immediately if a brush stroke starts.
KisPaintDeviceSP createAreaAveragedDevice(KisPaintDeviceSP srcDev,
                                          const QRect &srcRect,
                                          int dstW,
                                          int dstH,
                                          bool &outAborted)
{
    outAborted = false;
    if (!srcDev || srcRect.isEmpty() || dstW <= 0 || dstH <= 0) {
        return {};
    }
    const KoColorSpace *cs = srcDev->colorSpace();
    if (!cs) return {};

    const bool isRgbA = (cs->colorModelId() == RGBAColorModelID);
    const bool isU8   = isRgbA && (cs->colorDepthId() == Integer8BitsColorDepthID) && (cs->pixelSize() == 4);
    const bool isU16  = isRgbA && (cs->colorDepthId() == Integer16BitsColorDepthID) && (cs->pixelSize() == 8);
    const bool isF32  = isRgbA && (cs->colorDepthId() == Float32BitsColorDepthID) && (cs->pixelSize() == 16);
    if (!isU8 && !isU16 && !isF32) {
        return {};
    }

    const int srcX0 = srcRect.x();
    const int srcY0 = srcRect.y();
    const int srcW  = srcRect.width();
    const int srcH  = srcRect.height();
    const int pxSz  = int(cs->pixelSize());

    QVector<int> xStarts(dstW), xEnds(dstW);
    for (int dx = 0; dx < dstW; ++dx) {
        int x0 = int((int64_t(dx) * srcW) / dstW);
        int x1 = int((int64_t(dx + 1) * srcW) / dstW);
        if (x1 <= x0) x1 = std::min(srcW, x0 + 1);
        xStarts[dx] = x0;
        xEnds[dx] = x1;
    }

    std::vector<quint8> outBuf(size_t(dstW) * size_t(dstH) * size_t(pxSz));
    std::atomic<bool> aborted{false};

    auto processStrip = [&](int dy0, int dy1) {
        std::vector<quint8> rowBuf(size_t(srcW) * size_t(pxSz));
        std::vector<uint64_t> accI;
        std::vector<double> accF;
        if (isF32) accF.resize(size_t(dstW) * 4);
        else accI.resize(size_t(dstW) * 4);

        for (int dy = dy0; dy < dy1; ++dy) {
            if (aborted.load(std::memory_order_relaxed) || KisGpuMergeHook::isGpuStrokeActive()) {
                aborted.store(true, std::memory_order_relaxed);
                return;
            }
            int y0 = int((int64_t(dy) * srcH) / dstH);
            int y1 = int((int64_t(dy + 1) * srcH) / dstH);
            if (y1 <= y0) y1 = std::min(srcH, y0 + 1);
            const int rowCount = y1 - y0;

            if (isU8) {
                std::fill(accI.begin(), accI.end(), 0ULL);
                for (int sy = y0; sy < y1; ++sy) {
                    srcDev->readBytes(rowBuf.data(), srcX0, srcY0 + sy, srcW, 1);
                    const quint8 *row = rowBuf.data();
                    for (int dx = 0; dx < dstW; ++dx) {
                        uint64_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
                        const int xe = xEnds[dx];
                        for (int sx = xStarts[dx]; sx < xe; ++sx) {
                            const quint8 *p = row + size_t(sx) * 4;
                            const uint64_t a = p[3];
                            s0 += uint64_t(p[0]) * a;
                            s1 += uint64_t(p[1]) * a;
                            s2 += uint64_t(p[2]) * a;
                            s3 += a;
                        }
                        uint64_t *dstAcc = accI.data() + size_t(dx) * 4;
                        dstAcc[0] += s0; dstAcc[1] += s1; dstAcc[2] += s2; dstAcc[3] += s3;
                    }
                }
                quint8 *dstRow = outBuf.data() + size_t(dy) * size_t(dstW) * 4;
                for (int dx = 0; dx < dstW; ++dx) {
                    const uint64_t nPx = uint64_t(xEnds[dx] - xStarts[dx]) * uint64_t(rowCount);
                    const uint64_t *a = accI.data() + size_t(dx) * 4;
                    quint8 *out = dstRow + size_t(dx) * 4;
                    if (a[3] > 0) {
                        out[0] = quint8(std::min<uint64_t>(255, (a[0] + a[3] / 2) / a[3]));
                        out[1] = quint8(std::min<uint64_t>(255, (a[1] + a[3] / 2) / a[3]));
                        out[2] = quint8(std::min<uint64_t>(255, (a[2] + a[3] / 2) / a[3]));
                        out[3] = quint8(std::min<uint64_t>(255, (a[3] + nPx / 2) / nPx));
                    } else {
                        out[0] = out[1] = out[2] = out[3] = 0;
                    }
                }
            } else if (isU16) {
                std::fill(accI.begin(), accI.end(), 0ULL);
                for (int sy = y0; sy < y1; ++sy) {
                    srcDev->readBytes(rowBuf.data(), srcX0, srcY0 + sy, srcW, 1);
                    const auto *row = reinterpret_cast<const quint16 *>(rowBuf.data());
                    for (int dx = 0; dx < dstW; ++dx) {
                        uint64_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
                        const int xe = xEnds[dx];
                        for (int sx = xStarts[dx]; sx < xe; ++sx) {
                            const quint16 *p = row + size_t(sx) * 4;
                            const uint64_t a = p[3];
                            s0 += uint64_t(p[0]) * a;
                            s1 += uint64_t(p[1]) * a;
                            s2 += uint64_t(p[2]) * a;
                            s3 += a;
                        }
                        uint64_t *dstAcc = accI.data() + size_t(dx) * 4;
                        dstAcc[0] += s0; dstAcc[1] += s1; dstAcc[2] += s2; dstAcc[3] += s3;
                    }
                }
                auto *dstRow = reinterpret_cast<quint16 *>(outBuf.data() + size_t(dy) * size_t(dstW) * 8);
                for (int dx = 0; dx < dstW; ++dx) {
                    const uint64_t nPx = uint64_t(xEnds[dx] - xStarts[dx]) * uint64_t(rowCount);
                    const uint64_t *a = accI.data() + size_t(dx) * 4;
                    quint16 *out = dstRow + size_t(dx) * 4;
                    if (a[3] > 0) {
                        out[0] = quint16(std::min<uint64_t>(65535, (a[0] + a[3] / 2) / a[3]));
                        out[1] = quint16(std::min<uint64_t>(65535, (a[1] + a[3] / 2) / a[3]));
                        out[2] = quint16(std::min<uint64_t>(65535, (a[2] + a[3] / 2) / a[3]));
                        out[3] = quint16(std::min<uint64_t>(65535, (a[3] + nPx / 2) / nPx));
                    } else {
                        out[0] = out[1] = out[2] = out[3] = 0;
                    }
                }
            } else {
                std::fill(accF.begin(), accF.end(), 0.0);
                for (int sy = y0; sy < y1; ++sy) {
                    srcDev->readBytes(rowBuf.data(), srcX0, srcY0 + sy, srcW, 1);
                    const auto *row = reinterpret_cast<const float *>(rowBuf.data());
                    for (int dx = 0; dx < dstW; ++dx) {
                        double s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0;
                        const int xe = xEnds[dx];
                        for (int sx = xStarts[dx]; sx < xe; ++sx) {
                            const float *p = row + size_t(sx) * 4;
                            const double a = std::max(0.0, double(p[3]));
                            s0 += double(p[0]) * a;
                            s1 += double(p[1]) * a;
                            s2 += double(p[2]) * a;
                            s3 += a;
                        }
                        double *dstAcc = accF.data() + size_t(dx) * 4;
                        dstAcc[0] += s0; dstAcc[1] += s1; dstAcc[2] += s2; dstAcc[3] += s3;
                    }
                }
                auto *dstRow = reinterpret_cast<float *>(outBuf.data() + size_t(dy) * size_t(dstW) * 16);
                for (int dx = 0; dx < dstW; ++dx) {
                    const double nPx = double(xEnds[dx] - xStarts[dx]) * double(rowCount);
                    const double *a = accF.data() + size_t(dx) * 4;
                    float *out = dstRow + size_t(dx) * 4;
                    if (a[3] > 1e-9) {
                        out[0] = float(a[0] / a[3]);
                        out[1] = float(a[1] / a[3]);
                        out[2] = float(a[2] / a[3]);
                        out[3] = float(a[3] / nPx);
                    } else {
                        out[0] = out[1] = out[2] = out[3] = 0.0f;
                    }
                }
            }
        }
    };

    if (dstH >= 64 && int64_t(srcW) * int64_t(srcH) >= 262144) {
        const int stripH = std::max(16, (dstH + 15) / 16);
        std::atomic<int> nextY{0};
        QMutex doneMutex;
        QWaitCondition doneCond;
        int running = 0;

        auto workLoop = [&]() {
            for (;;) {
                const int y0 = nextY.fetch_add(stripH, std::memory_order_relaxed);
                if (y0 >= dstH || aborted.load(std::memory_order_relaxed)) break;
                processStrip(y0, std::min(dstH, y0 + stripH));
            }
        };

        class AreaWorker : public QRunnable
        {
        public:
            std::function<void()> fn;
            QMutex *mtx;
            QWaitCondition *cond;
            int *cnt;
            void run() override
            {
                fn();
                QMutexLocker l(mtx);
                if (--(*cnt) == 0) cond->wakeAll();
            }
        };

        QThreadPool *pool = QThreadPool::globalInstance();
        const int maxHelpers = std::min(5, std::max(0, pool->maxThreadCount() / 2));
        for (int i = 0; i < maxHelpers; ++i) {
            auto *w = new AreaWorker();
            w->fn = workLoop;
            w->mtx = &doneMutex;
            w->cond = &doneCond;
            w->cnt = &running;
            w->setAutoDelete(true);
            {
                QMutexLocker l(&doneMutex);
                ++running;
            }
            if (!pool->tryStart(w)) {
                delete w;
                QMutexLocker l(&doneMutex);
                --running;
                break;
            }
        }
        workLoop();
        QMutexLocker l(&doneMutex);
        while (running > 0) doneCond.wait(&doneMutex);
    } else {
        processStrip(0, dstH);
    }

    if (aborted.load(std::memory_order_relaxed)) {
        outAborted = true;
        return {};
    }

    KisPaintDeviceSP thumb = new KisPaintDevice(cs);
    thumb->writeBytes(outBuf.data(), 0, 0, dstW, dstH);
    return thumb;
}

QImage convertDeviceToSmoothQImage(KisPaintDeviceSP dev,
                                   const QRect &rect,
                                   int maxW,
                                   int maxH,
                                   const KoColorProfile *profile,
                                   KoColorConversionTransformation::Intent ci,
                                   KoColorConversionTransformation::ConversionFlags cf,
                                   bool &outAborted)
{
    outAborted = false;
    if (!dev || rect.isEmpty()) return {};
    const bool needDownsample = (rect.width() > maxW || rect.height() > maxH);
    if (!needDownsample) {
        return dev->convertToQImage(profile, rect.x(), rect.y(), rect.width(), rect.height(), ci, cf);
    }

    QSize thumbSz = rect.size().scaled(maxW, maxH, Qt::KeepAspectRatio);
    thumbSz.setWidth(qMax(1, thumbSz.width()));
    thumbSz.setHeight(qMax(1, thumbSz.height()));

    KisPaintDeviceSP aaThumb = createAreaAveragedDevice(dev, rect, thumbSz.width(), thumbSz.height(), outAborted);
    if (outAborted) return {};
    if (aaThumb) {
        return aaThumb->convertToQImage(profile, 0, 0, thumbSz.width(), thumbSz.height(), ci, cf);
    }

    QSize overSz = rect.size().scaled(qMin(rect.width(), thumbSz.width() * 2),
                                      qMin(rect.height(), thumbSz.height() * 2),
                                      Qt::KeepAspectRatio);
    overSz.setWidth(qMax(1, overSz.width()));
    overSz.setHeight(qMax(1, overSz.height()));
    KisPaintDeviceSP overThumb = dev->createThumbnailDevice(overSz.width(), overSz.height(), rect);
    if (!overThumb) return {};
    QImage qimg = overThumb->convertToQImage(profile, 0, 0, overSz.width(), overSz.height(), ci, cf);
    if (!qimg.isNull() && (qimg.width() > thumbSz.width() || qimg.height() > thumbSz.height())) {
        qimg = qimg.scaled(thumbSz, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }
    return qimg;
}

} // namespace

// ---------------------------------------------------------------------------
// GpuPreviewWorker (dedicated low-priority background thread + shared cache)
// ---------------------------------------------------------------------------

namespace {

struct SharedSoftProofCache {
    QMutex mutex;
    const void *imagePtr = nullptr;
    quint64 imageRev = 0;
    QRect aligned;
    const KoColorProfile *profile = nullptr;
    int intent = 0;
    int conversionFlags = 0;
    bool hasIgnored = false;
    int minTargetW = 0;
    int minTargetH = 0;
    QImage image;

    QHash<const void *, quint64> imageRevisions;
    QHash<quintptr, quint64> latestWidgetGen;
};

SharedSoftProofCache &sharedPreviewCache()
{
    static SharedSoftProofCache s_cache;
    return s_cache;
}

// Cooperative round-robin scheduler: wakes quickly (24ms) after strokes end,
// processes at most 1 dirty preview docker per 16ms frame, and yields immediately
// while a brush stroke or mouse drag on canvas is active.
class GpuPreviewScheduler : public QObject
{
public:
    static GpuPreviewScheduler *instance()
    {
        static GpuPreviewScheduler s_sched;
        return &s_sched;
    }

    void enqueue(GpuPreviewGLWidget *w)
    {
        if (!w) return;
        if (!m_queue.contains(w)) {
            m_queue.append(w);
        }
        if (!m_tick.isActive()) {
            m_tick.start(16);
        }
    }

    void remove(GpuPreviewGLWidget *w)
    {
        m_queue.removeAll(w);
        if (m_queue.isEmpty()) {
            m_tick.stop();
        }
    }

private:
    GpuPreviewScheduler()
    {
        m_tick.setSingleShot(false);
        connect(&m_tick, &QTimer::timeout, this, &GpuPreviewScheduler::onTick);
    }

    void onTick()
    {
        if (m_queue.isEmpty()) {
            m_tick.stop();
            return;
        }
        // Yield completely while user is painting on the main canvas
        if (KisGpuMergeHook::isGpuStrokeActive()) {
            return;
        }
        if (QApplication::mouseButtons() != Qt::NoButton) {
            return;
        }
        // Service at most 1 visible preview docker per frame so 4 open dockers
        // never stack their GL passes into a single GUI frame.
        while (!m_queue.isEmpty()) {
            QPointer<GpuPreviewGLWidget> w = m_queue.takeFirst();
            if (w && w->isVisible()) {
                w->update();
                break;
            }
        }
        if (m_queue.isEmpty()) {
            m_tick.stop();
        }
    }

    QVector<QPointer<GpuPreviewGLWidget>> m_queue;
    QTimer m_tick;
};

} // namespace

GpuPreviewWorker::GpuPreviewWorker(QObject *parent)
    : QObject(parent)
{
}

void GpuPreviewWorker::registerLatestGeneration(quintptr widgetId, quint64 generation)
{
    auto &c = sharedPreviewCache();
    QMutexLocker lock(&c.mutex);
    c.latestWidgetGen.insert(widgetId, generation);
}

void GpuPreviewWorker::notifyImageModified(const void *imagePtr)
{
    if (!imagePtr) return;
    auto &c = sharedPreviewCache();
    QMutexLocker lock(&c.mutex);
    c.imageRevisions[imagePtr] = c.imageRevisions.value(imagePtr, 0) + 1;
}

GpuPreviewWorker *GpuPreviewWorker::instance()
{
    static GpuPreviewWorker *s_worker = nullptr;
    static QThread *s_thread = nullptr;
    if (!s_worker) {
        qRegisterMetaType<GpuPreviewHistogramData>("GpuPreviewHistogramData");
        qRegisterMetaType<KisImageWSP>("KisImageWSP");
        s_thread = new QThread();
        s_thread->setObjectName(QStringLiteral("GpuPreviewWorker"));
        s_worker = new GpuPreviewWorker();
        s_worker->moveToThread(s_thread);
        QObject::connect(s_thread, &QThread::finished, s_worker, &QObject::deleteLater);
        if (QCoreApplication *app = QCoreApplication::instance()) {
            QObject::connect(app, &QCoreApplication::aboutToQuit, [t = s_thread]() {
                t->quit();
                t->wait(1000);
            });
        }
        s_thread->start(QThread::LowPriority);
    }
    return s_worker;
}

void GpuPreviewWorker::captureSoftProof(quintptr widgetId,
                                        quint64 generation,
                                        KisImageWSP image,
                                        QRectF viewRect,
                                        QRect aligned,
                                        bool mirrored,
                                        int targetW,
                                        int targetH,
                                        const KoColorProfile *profile,
                                        int intent,
                                        int conversionFlags)
{
    KisImageSP img = image.toStrongRef();
    if (!img || !img->projection() || aligned.isEmpty()) return;

    // Drop superseded jobs immediately without locking KisImage
    quint64 currentRev = 0;
    {
        auto &c = sharedPreviewCache();
        QMutexLocker lock(&c.mutex);
        if (c.latestWidgetGen.value(widgetId, 0) != generation) {
            return;
        }
        currentRev = c.imageRevisions.value(img.data(), 0);
        const bool ignoredNow = img->root() && hasVisibleIgnoredNode(img->root());
        if (!c.image.isNull()
            && c.imagePtr == img.data()
            && c.imageRev == currentRev
            && c.aligned == aligned
            && c.profile == profile
            && c.intent == intent
            && c.conversionFlags == conversionFlags
            && c.hasIgnored == ignoredNow
            && c.minTargetW >= targetW
            && c.minTargetH >= targetH) {
            QImage cached = c.image;
            lock.unlock();
            Q_EMIT softProofReady(widgetId, generation, cached, viewRect, aligned, mirrored);
            return;
        }
    }

    // Drawing always takes priority: yield immediately if a stroke is active or
    // the image is busy (never block the main canvas or wait on a barrier).
    if (KisGpuMergeHook::isGpuStrokeActive() || !img->isIdle()) {
        Q_EMIT jobDeferred(widgetId, generation);
        return;
    }
    if (!img->tryBarrierLock(true)) {
        Q_EMIT jobDeferred(widgetId, generation);
        return;
    }

    const int maxW = qBound(64, targetW, 3072);
    const int maxH = qBound(64, targetH, 3072);
    const bool needDownsample = (aligned.width() > maxW || aligned.height() > maxH);
    const auto ci = static_cast<KoColorConversionTransformation::Intent>(intent);
    const auto cf = static_cast<KoColorConversionTransformation::ConversionFlags>(conversionFlags);

    QImage qimg;
    KisPaintDeviceSP lockFreeDev;
    QRect lockFreeRect;
    bool lockFreeNeedsSmoothDownscale = false;
    bool aborted = false;
    const bool hasIgnored = img->root() && hasVisibleIgnoredNode(img->root());
    if (hasIgnored) {
        KisPaintDeviceSP composite = new KisPaintDevice(img->colorSpace());
        composite->setDefaultPixel(img->defaultProjectionColor());
        compositeNodeWorker(img->root(), composite, aligned, /*time=*/-1);
        aborted = KisGpuMergeHook::isGpuStrokeActive();
        if (!aborted) {
            // composite is worker-owned -> area-average & ICC convert outside KisImage lock!
            lockFreeDev = composite;
            lockFreeRect = aligned;
            lockFreeNeedsSmoothDownscale = needDownsample;
        }
    } else if (needDownsample) {
        // True premultiplied area-average downsampling under brief read lock (aborts on stroke),
        // then run ICC color conversion completely lock-free!
        QSize thumbSz = aligned.size().scaled(maxW, maxH, Qt::KeepAspectRatio);
        thumbSz.setWidth(qMax(1, thumbSz.width()));
        thumbSz.setHeight(qMax(1, thumbSz.height()));
        lockFreeDev = createAreaAveragedDevice(img->projection(), aligned,
                                               thumbSz.width(), thumbSz.height(), aborted);
        if (lockFreeDev) {
            lockFreeRect = QRect(0, 0, thumbSz.width(), thumbSz.height());
        } else if (!aborted) {
            QSize overSz = aligned.size().scaled(qMin(aligned.width(), thumbSz.width() * 2),
                                                 qMin(aligned.height(), thumbSz.height() * 2),
                                                 Qt::KeepAspectRatio);
            overSz.setWidth(qMax(1, overSz.width()));
            overSz.setHeight(qMax(1, overSz.height()));
            lockFreeDev = img->projection()->createThumbnailDevice(overSz.width(), overSz.height(), aligned);
            lockFreeRect = QRect(0, 0, overSz.width(), overSz.height());
            lockFreeNeedsSmoothDownscale = true;
        }
    } else {
        qimg = img->projection()->convertToQImage(
            profile,
            aligned.x(), aligned.y(),
            aligned.width(), aligned.height(),
            ci, cf);
    }
    img->unlock();

    if (aborted || KisGpuMergeHook::isGpuStrokeActive()) {
        Q_EMIT jobDeferred(widgetId, generation);
        return;
    }

    if (lockFreeDev && !lockFreeRect.isEmpty()) {
        if (hasIgnored && lockFreeNeedsSmoothDownscale) {
            qimg = convertDeviceToSmoothQImage(lockFreeDev, lockFreeRect, maxW, maxH,
                                               profile, ci, cf, aborted);
        } else {
            qimg = lockFreeDev->convertToQImage(
                profile,
                lockFreeRect.x(), lockFreeRect.y(),
                lockFreeRect.width(), lockFreeRect.height(),
                ci, cf);
            if (lockFreeNeedsSmoothDownscale && !qimg.isNull()
                && (qimg.width() > maxW || qimg.height() > maxH)) {
                qimg = qimg.scaled(maxW, maxH, Qt::KeepAspectRatio, Qt::SmoothTransformation);
            }
        }
    }

    if (aborted || KisGpuMergeHook::isGpuStrokeActive()) {
        Q_EMIT jobDeferred(widgetId, generation);
        return;
    }
    if (qimg.isNull()) return;

    if (qimg.format() != QImage::Format_ARGB32 && qimg.format() != QImage::Format_RGB32) {
        qimg = qimg.convertToFormat(QImage::Format_ARGB32);
    }

    // Store in shared snapshot cache so sibling preview dockers reuse it instantly
    {
        auto &c = sharedPreviewCache();
        QMutexLocker lock(&c.mutex);
        c.imagePtr = img.data();
        c.imageRev = currentRev;
        c.aligned = aligned;
        c.profile = profile;
        c.intent = intent;
        c.conversionFlags = conversionFlags;
        c.hasIgnored = hasIgnored;
        c.minTargetW = maxW;
        c.minTargetH = maxH;
        c.image = qimg;
    }

    Q_EMIT softProofReady(widgetId, generation, qimg, viewRect, aligned, mirrored);
}

void GpuPreviewWorker::renderAnimFrame(quintptr widgetId,
                                       quint64 generation,
                                       KisImageWSP image,
                                       int frame,
                                       QRectF viewRect,
                                       QRect aligned,
                                       bool mirrored,
                                       int targetW,
                                       int targetH,
                                       const KoColorProfile *profile,
                                       int intent,
                                       int conversionFlags)
{
    KisImageSP img = image.toStrongRef();
    if (!img || !img->root() || aligned.isEmpty()) return;

    if (KisGpuMergeHook::isGpuStrokeActive() || !img->isIdle()) {
        Q_EMIT jobDeferred(widgetId, generation);
        return;
    }
    if (!img->tryBarrierLock(true)) {
        Q_EMIT jobDeferred(widgetId, generation);
        return;
    }

    KisPaintDeviceSP composite = new KisPaintDevice(img->colorSpace());
    composite->setDefaultPixel(img->defaultProjectionColor());
    compositeNodeWorker(img->root(), composite, aligned, frame);
    bool aborted = KisGpuMergeHook::isGpuStrokeActive();
    // Unlock KisImage BEFORE area-averaging & ICC conversion so animation
    // frames never stall brush handling.
    img->unlock();

    if (aborted || KisGpuMergeHook::isGpuStrokeActive()) {
        Q_EMIT jobDeferred(widgetId, generation);
        return;
    }

    const int maxW = qBound(64, targetW, 3072);
    const int maxH = qBound(64, targetH, 3072);
    const auto ci = static_cast<KoColorConversionTransformation::Intent>(intent);
    const auto cf = static_cast<KoColorConversionTransformation::ConversionFlags>(conversionFlags);
    QImage qimg = convertDeviceToSmoothQImage(composite, aligned, maxW, maxH,
                                              profile, ci, cf, aborted);

    if (aborted || KisGpuMergeHook::isGpuStrokeActive()) {
        Q_EMIT jobDeferred(widgetId, generation);
        return;
    }
    if (qimg.isNull()) return;

    if (qimg.format() != QImage::Format_ARGB32 && qimg.format() != QImage::Format_RGB32) {
        qimg = qimg.convertToFormat(QImage::Format_ARGB32);
    }

    Q_EMIT animFrameReady(widgetId, generation, frame, qimg, viewRect, aligned, mirrored);
}

void GpuPreviewWorker::computeHistogram(quintptr widgetId,
                                        quint64 generation,
                                        QByteArray rgbaPixels,
                                        int pixelCount)
{
    if (pixelCount <= 0 || rgbaPixels.size() < pixelCount * 4) return;
    if (KisGpuMergeHook::isGpuStrokeActive()) return;

    const auto *pixels = reinterpret_cast<const quint8 *>(rgbaPixels.constData());
    GpuPreviewHistogramData data;
    float maxV = 1.0f, maxS = 1.0f, maxH = 1.0f;
    constexpr int B = GpuPreviewHistogramData::Bins;

    for (int i = 0; i < pixelCount; ++i) {
        const float r = pixels[i * 4 + 0] * (1.0f / 255.0f);
        const float g = pixels[i * 4 + 1] * (1.0f / 255.0f);
        const float b = pixels[i * 4 + 2] * (1.0f / 255.0f);
        const float a = pixels[i * 4 + 3] * (1.0f / 255.0f);
        if (a < 0.05f) continue;

        const float maxv = std::max({r, g, b});
        const float minv = std::min({r, g, b});
        const float delta = maxv - minv;
        const float s = (maxv > 1e-6f) ? (delta / maxv) : 0.0f;

        const int vb = std::clamp(int(maxv * (B - 1) + 0.5f), 0, B - 1);
        const int sb = std::clamp(int(s * (B - 1) + 0.5f), 0, B - 1);
        data.v[vb] += 1.0f;
        data.s[sb] += 1.0f;
        maxV = std::max(maxV, data.v[vb]);
        maxS = std::max(maxS, data.s[sb]);

        if (s >= 0.05f && delta > 1e-6f) {
            float h = 0.0f;
            if (maxv == r) h = std::fmod((g - b) / delta, 6.0f);
            else if (maxv == g) h = (b - r) / delta + 2.0f;
            else h = (r - g) / delta + 4.0f;
            if (h < 0.0f) h += 6.0f;
            const int hb = std::clamp(int((h / 6.0f) * B), 0, B - 1);
            data.h[hb] += 1.0f;
            maxH = std::max(maxH, data.h[hb]);
        }
    }

    for (int i = 0; i < B; ++i) {
        data.v[i] /= maxV;
        data.s[i] /= maxS;
        data.h[i] /= maxH;
    }
    data.valid = true;
    Q_EMIT histogramReady(widgetId, generation, data);
}

// ---------------------------------------------------------------------------
// GpuPreviewGLWidget
// ---------------------------------------------------------------------------

GpuPreviewGLWidget::GpuPreviewGLWidget(QWidget *parent, int slot)
    : QOpenGLWidget(parent)
    , m_slot(qMax(1, slot))
    // Snappy 24ms POSTPONE settle: zero updates during rapid strokes, near-instant
    // refresh on pen-up; GpuPreviewScheduler spreads slots 1..4 across frames (1/frame).
    , m_updateCompressor(24, KisSignalCompressor::POSTPONE)
    , m_viewChangeCompressor(28, KisSignalCompressor::POSTPONE)
{
    setMinimumSize(80, 80);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    setContextMenuPolicy(Qt::PreventContextMenu);
    setMouseTracking(true);
    setProperty("gumdrops_hoverpan_ignore", true);

    m_busyDeferTimer.setSingleShot(true);
    m_busyDeferTimer.setInterval(20);
    connect(&m_busyDeferTimer, &QTimer::timeout,
            this, &GpuPreviewGLWidget::slotBusyRetry);

    m_refineTimer.setSingleShot(true);
    m_refineTimer.setInterval(55);
    connect(&m_refineTimer, &QTimer::timeout,
            this, &GpuPreviewGLWidget::slotRefineTimeout);

    m_hoverPanReleaseTimer.setSingleShot(true);
    m_hoverPanReleaseTimer.setInterval(55);
    connect(&m_hoverPanReleaseTimer, &QTimer::timeout,
            this, &GpuPreviewGLWidget::slotStopHoverPan);

    m_histPollTimer.setSingleShot(false);
    m_histPollTimer.setInterval(20);
    connect(&m_histPollTimer, &QTimer::timeout,
            this, &GpuPreviewGLWidget::slotPollHistogramPbo);

    connect(&m_updateCompressor, &KisSignalCompressor::timeout,
            this, &GpuPreviewGLWidget::slotTriggerUpdate);
    connect(&m_viewChangeCompressor, &KisSignalCompressor::timeout,
            this, &GpuPreviewGLWidget::slotTriggerUpdate);
    connect(&m_animTimer, &QTimer::timeout,
            this, &GpuPreviewGLWidget::slotAnimTick);

    GpuPreviewWorker *worker = GpuPreviewWorker::instance();
    connect(worker, &GpuPreviewWorker::softProofReady,
            this, &GpuPreviewGLWidget::slotSoftProofReady, Qt::QueuedConnection);
    connect(worker, &GpuPreviewWorker::animFrameReady,
            this, &GpuPreviewGLWidget::slotAnimFrameReady, Qt::QueuedConnection);
    connect(worker, &GpuPreviewWorker::jobDeferred,
            this, &GpuPreviewGLWidget::slotWorkerJobDeferred, Qt::QueuedConnection);
    connect(worker, &GpuPreviewWorker::histogramReady,
            this, &GpuPreviewGLWidget::slotHistogramReady, Qt::QueuedConnection);

    if (qApp) {
        qApp->installEventFilter(this);
    }
}

GpuPreviewGLWidget::~GpuPreviewGLWidget()
{
    GpuPreviewScheduler::instance()->remove(this);
    if (qApp) {
        qApp->removeEventFilter(this);
    }
    m_refineTimer.stop();
    m_hoverPanReleaseTimer.stop();
    m_animTimer.stop();
    m_busyDeferTimer.stop();
    m_histPollTimer.stop();
    if (m_glInitialized && context()) {
        makeCurrent();
        m_baseFbo.reset();
        m_aaFbo.reset();
        m_cachedOutputFbo.reset();
        m_wavSrcFbo.reset();
        m_wavTmpFbo.reset();
        for (auto &fbo : m_wavFbo) {
            fbo.reset();
        }
        m_histFbo.reset();
        m_tileProgram.reset();
        m_aaProgram.reset();
        m_filterProgram.reset();
        m_waveletProgram.reset();
        if (m_tileSampler != 0) {
            glDeleteSamplers(1, &m_tileSampler);
            m_tileSampler = 0;
        }
        if (m_asyncSampler != 0) {
            glDeleteSamplers(1, &m_asyncSampler);
            m_asyncSampler = 0;
        }
        if (m_animTex != 0) {
            glDeleteTextures(1, &m_animTex);
            m_animTex = 0;
        }
        if (m_histFence != nullptr) {
            glDeleteSync(m_histFence);
            m_histFence = nullptr;
        }
        if (m_histPbo != 0) {
            glDeleteBuffers(1, &m_histPbo);
            m_histPbo = 0;
        }
        m_vbo.destroy();
        m_vao.destroy();
        doneCurrent();
    }
}

bool GpuPreviewGLWidget::isPreviewInteracting() const
{
    return m_hoverPanning
           || m_dragMode == DragMode::Pan
           || m_dragMode == DragMode::Zoom
           || m_dragMode == DragMode::Rotate;
}

bool GpuPreviewGLWidget::isCanvasBusy() const
{
    if (KisGpuMergeHook::isGpuStrokeActive()) {
        return true;
    }
    if (!isPreviewInteracting() && QApplication::mouseButtons() != Qt::NoButton) {
        return true;
    }
    if (!m_canvas) {
        return false;
    }
    if (KisImageWSP img = m_canvas->image()) {
        if (!img->isIdle()) {
            return true;
        }
    }
    if (auto *glCanvas = dynamic_cast<KisOpenGLCanvas2 *>(m_canvas->canvasWidget())) {
        if (glCanvas->isBusy()) {
            return true;
        }
    }
    return false;
}

void GpuPreviewGLWidget::triggerInteractiveRepaint()
{
    m_contentDirty = true;
    m_baseDirty = true;
    m_waveletDirty = true;
    m_histogramDirty = true;
    // Schedule post-settle async resolution refinement (e.g. after zooming in
    // on a document with [ignore] layers or soft-proofing) while keeping full
    // GPU anti-aliasing active on every interactive pan/zoom/rotate frame!
    m_refineTimer.start();
    if (isVisible()) {
        update();
    }
}

void GpuPreviewGLWidget::slotRefineTimeout()
{
    // Re-evaluate async resolution / histogram once zoom/pan/rotate settles
    m_contentDirty = true;
    if (isVisible()) {
        GpuPreviewScheduler::instance()->enqueue(this);
    }
}

void GpuPreviewGLWidget::setViewManager(KisViewManager *viewManager)
{
    m_viewManager = viewManager;
}

void GpuPreviewGLWidget::markDirtyAndSchedule(bool asyncSourceDirty)
{
    m_contentDirty = true;
    if (asyncSourceDirty) {
        m_baseDirty = true;
        m_waveletDirty = true;
        m_histogramDirty = true;
        m_asyncSourceDirty = true;
        ++m_sourceGen;
    }
    if (!isVisible()) {
        return;
    }
    if (isCanvasBusy()) {
        if (!m_busyDeferTimer.isActive()) {
            m_busyDeferTimer.start();
        }
        return;
    }
    update();
}

void GpuPreviewGLWidget::setCanvas(KisCanvas2 *canvas)
{
    if (m_canvas == canvas) {
        return;
    }
    if (m_canvas) {
        if (m_canvas->image()) {
            m_canvas->image()->disconnect(this);
        }
        if (m_canvas->canvasController() && m_canvas->canvasController()->proxyObject) {
            m_canvas->canvasController()->proxyObject->disconnect(this);
        }
        if (m_canvas->displayColorConverter()) {
            m_canvas->displayColorConverter()->disconnect(this);
        }
    }

    m_canvas = canvas;
    m_asyncImage = QImage();
    m_asyncAnimFrame = -1;
    m_asyncTexDirty = true;
    m_inFlightGen = 0;
    m_inFlightTargetW = 0;
    m_inFlightTargetH = 0;

    if (m_animPlaying) {
        setAnimationPlaying(false);
    }

    if (m_canvas) {
        if (m_canvas->image()) {
            connect(m_canvas->image().data(), SIGNAL(sigImageUpdated(QRect)),
                    this, SLOT(slotImageUpdated(QRect)), Qt::UniqueConnection);
            connect(m_canvas->image().data(), SIGNAL(sigNodeChanged(KisNodeSP)),
                    this, SLOT(slotNodeChanged()), Qt::UniqueConnection);
            connect(m_canvas->image().data(), SIGNAL(sigLayersChangedAsync()),
                    this, SLOT(slotNodeChanged()), Qt::UniqueConnection);
        }
        if (m_canvas->canvasController() && m_canvas->canvasController()->proxyObject) {
            connect(m_canvas->canvasController()->proxyObject, SIGNAL(canvasStateChanged()),
                    this, SLOT(slotCanvasStateChanged()), Qt::UniqueConnection);
        }
        if (m_canvas->displayColorConverter()) {
            connect(m_canvas->displayColorConverter(), SIGNAL(displayConfigurationChanged()),
                    this, SLOT(slotCanvasStateChanged()), Qt::UniqueConnection);
        }

        // Restore per-document lock state if any
        const QString key = currentDocumentKey();
        const bool hasLock = !key.isEmpty() && m_lockedViews.contains(key);
        if (m_locked != hasLock) {
            m_locked = hasLock;
            Q_EMIT lockChanged(m_locked);
        }
    }

    updatePlayableState();
    requestRefresh();
}

void GpuPreviewGLWidget::setFilter(GpuPreviewFilter filter)
{
    if (m_filter == filter && m_gridLayout == GpuPreviewGridLayout::Single) return;
    m_filter = filter;
    m_gridLayout = GpuPreviewGridLayout::Single;
    markDirtyAndSchedule(/*asyncSourceDirty=*/false);
}

void GpuPreviewGLWidget::gridDimensions(GpuPreviewGridLayout layout, int &cols, int &rows)
{
    switch (layout) {
    case GpuPreviewGridLayout::Cols2x1: cols = 2; rows = 1; break;
    case GpuPreviewGridLayout::Cols1x2: cols = 1; rows = 2; break;
    case GpuPreviewGridLayout::Cols2x2: cols = 2; rows = 2; break;
    case GpuPreviewGridLayout::Cols3x2: cols = 3; rows = 2; break;
    case GpuPreviewGridLayout::Cols3x3: cols = 3; rows = 3; break;
    case GpuPreviewGridLayout::Single:
    default:                            cols = 1; rows = 1; break;
    }
}

void GpuPreviewGLWidget::setGridLayout(GpuPreviewGridLayout layout)
{
    if (m_gridLayout == layout) return;
    m_gridLayout = layout;
    markDirtyAndSchedule(/*asyncSourceDirty=*/false);
}

void GpuPreviewGLWidget::setPaneFilter(int index, GpuPreviewFilter filter)
{
    if (index < 0 || index >= MaxPanes) return;
    if (m_paneFilters[index] == filter) return;
    m_paneFilters[index] = filter;
    if (m_gridLayout != GpuPreviewGridLayout::Single) {
        markDirtyAndSchedule(/*asyncSourceDirty=*/false);
    }
}

GpuPreviewFilter GpuPreviewGLWidget::paneFilter(int index) const
{
    if (index < 0 || index >= MaxPanes) return GpuPreviewFilter::Normal;
    return m_paneFilters[index];
}

void GpuPreviewGLWidget::setWaveletBlurScale(float scale)
{
    const float clamped = qBound(0.25f, scale, 3.0f);
    if (std::abs(m_waveletBlurScale - clamped) < 1e-4f) return;
    m_waveletBlurScale = clamped;
    m_waveletDirty = true;
    markDirtyAndSchedule(/*asyncSourceDirty=*/false);
}

void GpuPreviewGLWidget::setRespectCrop(bool respect)
{
    if (m_respectCrop == respect) return;
    m_respectCrop = respect;
    markDirtyAndSchedule(/*asyncSourceDirty=*/true);
}

void GpuPreviewGLWidget::setGreyscale(bool grey)
{
    if (m_greyscale == grey) return;
    m_greyscale = grey;
    markDirtyAndSchedule(/*asyncSourceDirty=*/false);
}

void GpuPreviewGLWidget::setAntiAliasing(bool enabled)
{
    if (m_antiAliasing == enabled) return;
    m_antiAliasing = enabled;
    m_baseDirty = true;
    m_waveletDirty = true;
    m_histogramDirty = true;
    markDirtyAndSchedule(/*asyncSourceDirty=*/false);
}

void GpuPreviewGLWidget::setFlipOverride(bool flip)
{
    if (m_flipOverride == flip) return;
    m_flipOverride = flip;
    m_userPan.setX(-m_userPan.x());
    Q_EMIT flipChanged(m_flipOverride);
    triggerInteractiveRepaint();
}

void GpuPreviewGLWidget::toggleFlipOverride()
{
    setFlipOverride(!m_flipOverride);
}

void GpuPreviewGLWidget::setRotationDegrees(float deg)
{
    deg = std::fmod(deg, 360.0f);
    if (deg < 0.0f) deg += 360.0f;
    if (std::abs(m_userRotationDeg - deg) < 1e-3f) return;
    m_userRotationDeg = deg;
    triggerInteractiveRepaint();
}

void GpuPreviewGLWidget::rotateByDegrees(float deltaDeg)
{
    if (std::abs(deltaDeg) < 1e-4f) return;
    const double rad = double(deltaDeg) * (M_PI / 180.0);
    const double c = std::cos(rad);
    const double s = std::sin(rad);
    const QPointF p = m_userPan;
    m_userPan = QPointF(p.x() * c - p.y() * s, p.x() * s + p.y() * c);
    setRotationDegrees(m_userRotationDeg + deltaDeg);
}

void GpuPreviewGLWidget::setUserZoom(float zoom)
{
    const float clamped = std::clamp(zoom, 0.25f, 16.0f);
    if (std::abs(m_userZoom - clamped) < 1e-4f) return;
    m_userZoom = clamped;
    triggerInteractiveRepaint();
}

QPointF GpuPreviewGLWidget::cellCenterOffset(const QPointF &widgetLocalPos) const
{
    int gridCols = 1, gridRows = 1;
    gridDimensions(m_gridLayout, gridCols, gridRows);
    const bool multiPane = (gridCols > 1 || gridRows > 1);
    const bool twoSplitSingle = (!multiPane && m_filter == GpuPreviewFilter::TwoSplitAlt);
    int cols = gridCols;
    int rows = gridRows;
    if (twoSplitSingle) {
        if (width() >= height()) {
            cols = 2; rows = 1;
        } else {
            cols = 1; rows = 2;
        }
    }
    if (cols <= 1 && rows <= 1) {
        return widgetLocalPos - QPointF(width() * 0.5, height() * 0.5);
    }
    const double gap = 2.0;
    const double cellW = std::max(1.0, (double(width()) - gap * (cols - 1)) / cols);
    const double cellH = std::max(1.0, (double(height()) - gap * (rows - 1)) / rows);
    const int c = std::clamp(int(widgetLocalPos.x() / (cellW + gap)), 0, cols - 1);
    const int r = std::clamp(int(widgetLocalPos.y() / (cellH + gap)), 0, rows - 1);
    const double cx = c * (cellW + gap) + cellW * 0.5;
    const double cy = r * (cellH + gap) + cellH * 0.5;
    return widgetLocalPos - QPointF(cx, cy);
}

void GpuPreviewGLWidget::zoomByFactor(float factor, const QPointF &widgetLocalPos)
{
    if (factor <= 0.0f) return;
    const float oldZoom = m_userZoom;
    const float newZoom = std::clamp(oldZoom * factor, 0.25f, 16.0f);
    if (std::abs(newZoom - oldZoom) < 1e-4f) return;
    const double ratio = double(newZoom) / double(oldZoom);
    const QPointF anchor = cellCenterOffset(widgetLocalPos);
    m_userPan = anchor * (1.0 - ratio) + m_userPan * ratio;
    m_userZoom = newZoom;
    triggerInteractiveRepaint();
}

void GpuPreviewGLWidget::panBy(const QPointF &deltaLogicalPx)
{
    if (deltaLogicalPx.isNull()) return;
    m_userPan += deltaLogicalPx;
    triggerInteractiveRepaint();
}

void GpuPreviewGLWidget::resetView()
{
    const bool changed = m_flipOverride
                         || std::abs(m_userRotationDeg) > 1e-3f
                         || std::abs(m_userZoom - 1.0f) > 1e-4f
                         || !m_userPan.isNull();
    m_flipOverride = false;
    m_userRotationDeg = 0.0f;
    m_userZoom = 1.0f;
    m_userPan = QPointF();
    if (changed) {
        Q_EMIT flipChanged(false);
        triggerInteractiveRepaint();
    }
}

void GpuPreviewGLWidget::setLocked(bool locked)
{
    if (m_locked == locked) return;
    const QString key = currentDocumentKey();
    if (locked && m_canvas && !key.isEmpty()) {
        bool mirrored = false;
        QRectF rect = computeViewImageRect(mirrored);
        if (!rect.isEmpty()) {
            const bool isNew = !m_lockedViews.contains(key);
            m_lockedViews.insert(key, GpuPreviewLockState{rect, mirrored});
            if (isNew && m_canvas && m_canvas->imageView() && m_canvas->imageView()->document()) {
                QObject *docObj = m_canvas->imageView()->document();
                connect(docObj, &QObject::destroyed, this, [this, key]() {
                    m_lockedViews.remove(key);
                });
            }
        }
    } else if (!locked && !key.isEmpty()) {
        m_lockedViews.remove(key);
    }
    m_locked = locked;
    Q_EMIT lockChanged(m_locked);
    requestRefresh();
}

void GpuPreviewGLWidget::toggleLock()
{
    setLocked(!m_locked);
}

void GpuPreviewGLWidget::setHistogramEnabled(bool enabled)
{
    if (m_histogramEnabled == enabled) return;
    m_histogramEnabled = enabled;
    if (enabled) {
        m_histogramDirty = true;
    }
    markDirtyAndSchedule(/*asyncSourceDirty=*/false);
}

void GpuPreviewGLWidget::requestRefresh()
{
    markDirtyAndSchedule(/*asyncSourceDirty=*/true);
}

void GpuPreviewGLWidget::slotImageUpdated(const QRect &/*rc*/)
{
    if (m_canvas && m_canvas->image()) {
        GpuPreviewWorker::notifyImageModified(m_canvas->image().data());
    }
    // Never touch GL or trigger repaints directly on image updates: postpone
    // until drawing stops so the main canvas thread keeps 100% priority.
    if (isVisible()) {
        m_contentDirty = true;
        m_baseDirty = true;
        m_waveletDirty = true;
        m_histogramDirty = true;
        m_asyncSourceDirty = true;
        ++m_sourceGen;
        m_updateCompressor.start();
    }
}

void GpuPreviewGLWidget::slotNodeChanged()
{
    if (m_canvas && m_canvas->image()) {
        GpuPreviewWorker::notifyImageModified(m_canvas->image().data());
    }
    if (isVisible()) {
        m_contentDirty = true;
        m_baseDirty = true;
        m_waveletDirty = true;
        m_histogramDirty = true;
        m_asyncSourceDirty = true;
        ++m_sourceGen;
        m_updateCompressor.start();
    }
}

void GpuPreviewGLWidget::slotCanvasStateChanged()
{
    if (isVisible() && !m_locked) {
        m_contentDirty = true;
        m_baseDirty = true;
        m_waveletDirty = true;
        m_histogramDirty = true;
        m_asyncSourceDirty = true;
        ++m_sourceGen;
        m_viewChangeCompressor.start();
    }
}

void GpuPreviewGLWidget::slotTriggerUpdate()
{
    if (!isVisible()) {
        return;
    }
    if (isCanvasBusy()) {
        if (!m_busyDeferTimer.isActive()) {
            m_busyDeferTimer.start();
        }
        return;
    }
    updatePlayableState();
    m_contentDirty = true;
    GpuPreviewScheduler::instance()->enqueue(this);
}

void GpuPreviewGLWidget::slotBusyRetry()
{
    if (!isVisible() || !m_contentDirty) {
        return;
    }
    if (isCanvasBusy()) {
        m_busyDeferTimer.start();
        return;
    }
    updatePlayableState();
    GpuPreviewScheduler::instance()->enqueue(this);
}

void GpuPreviewGLWidget::showEvent(QShowEvent *event)
{
    QOpenGLWidget::showEvent(event);
    updatePlayableState();
    requestRefresh();
}

bool GpuPreviewGLWidget::isCursorOverWidget() const
{
    if (!isVisible() || !isEnabled()) return false;
    if (QApplication::activePopupWidget() || QApplication::activeModalWidget()) return false;
    const QPoint gp = QCursor::pos();
    const QPoint lp = mapFromGlobal(gp);
    if (!rect().contains(lp)) return false;
    QWidget *w = QApplication::widgetAt(gp);
    return w == this || isAncestorOf(w);
}

bool GpuPreviewGLWidget::isTextInputFocused() const
{
    QWidget *focus = QApplication::focusWidget();
    if (!focus) return false;
    return qobject_cast<QLineEdit *>(focus) != nullptr
           || qobject_cast<QTextEdit *>(focus) != nullptr
           || qobject_cast<QPlainTextEdit *>(focus) != nullptr
           || qobject_cast<QAbstractSpinBox *>(focus) != nullptr;
}

bool GpuPreviewGLWidget::matchesHoverPanKey(int key) const
{
    if (!m_viewManager || !m_viewManager->actionCollection() || key == 0) return false;
    QAction *act = m_viewManager->actionCollection()->action(QStringLiteral("hover_pan"));
    if (!act) return false;
    for (const QKeySequence &seq : act->shortcuts()) {
        if (seq.count() == 1 && seq[0].key() == key) {
            return true;
        }
    }
    return false;
}

bool GpuPreviewGLWidget::matchesActionShortcut(const QKeyEvent *ke, const QString &actionName) const
{
    if (!ke || !m_viewManager || !m_viewManager->actionCollection()) return false;
    QAction *act = m_viewManager->actionCollection()->action(actionName);
    if (!act) return false;
    const Qt::KeyboardModifiers cleanMods =
        ke->modifiers() & (Qt::ShiftModifier | Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier);
    const QKeySequence pressed(QKeyCombination(cleanMods, Qt::Key(ke->key())));
    for (const QKeySequence &seq : act->shortcuts()) {
        if (seq.count() == 1 && seq.matches(pressed) == QKeySequence::ExactMatch) {
            return true;
        }
    }
    return false;
}

void GpuPreviewGLWidget::slotStopHoverPan()
{
    m_hoverPanReleaseTimer.stop();
    if (!m_hoverPanning) return;
    m_hoverPanning = false;
    m_hoverZooming = false;
    m_hoverCtrlHeld = false;
    m_hoverShiftHeld = false;
    if (m_histogramEnabled) {
        triggerInteractiveRepaint();
    }
}

void GpuPreviewGLWidget::handleHoverPanMove(const QPointF &cur)
{
    if (!m_hoverPanning) return;

    if (m_hoverCtrlHeld) {
        if (!m_hoverZooming) {
            m_hoverZooming = true;
            m_hoverZoomStartY = cur.y();
            m_hoverZoomStartLevel = m_userZoom;
            m_hoverZoomAnchor = cellCenterOffset(mapFromGlobal(cur.toPoint()));
            m_hoverLastGlobal = cur;
            return;
        }
        if (std::abs(cur.y() - m_hoverLastGlobal.y()) > 0.01) {
            const qreal totalDelta = m_hoverZoomStartY - cur.y();
            const float newZoom = std::clamp(
                float(m_hoverZoomStartLevel * std::pow(2.0, totalDelta * 0.007)),
                0.25f, 16.0f);
            if (std::abs(newZoom - m_userZoom) > 1e-4f) {
                const double ratio = double(newZoom) / double(m_userZoom);
                m_userPan = m_hoverZoomAnchor * (1.0 - ratio) + m_userPan * ratio;
                m_userZoom = newZoom;
                triggerInteractiveRepaint();
            }
        }
        m_hoverLastGlobal = cur;
        return;
    }

    if (m_hoverZooming) {
        m_hoverZooming = false;
    }

    if (m_hoverShiftHeld) {
        const QPointF delta = cur - m_hoverLastGlobal;
        if (delta.manhattanLength() > 0.01) {
            const QPointF center(mapToGlobal(rect().center()));
            const QPointF v0 = m_hoverLastGlobal - center;
            const QPointF v1 = cur - center;
            double deltaDeg = 0.0;
            if (std::hypot(v0.x(), v0.y()) > 12.0 && std::hypot(v1.x(), v1.y()) > 12.0) {
                double d = (std::atan2(v1.y(), v1.x()) - std::atan2(v0.y(), v0.x())) * (180.0 / M_PI);
                while (d > 180.0) d -= 360.0;
                while (d < -180.0) d += 360.0;
                deltaDeg = d;
            } else {
                deltaDeg = delta.x() * 0.4;
            }
            if (std::abs(deltaDeg) > 0.01) {
                rotateByDegrees(float(deltaDeg));
            }
        }
        m_hoverLastGlobal = cur;
        return;
    }

    const QPointF delta = cur - m_hoverLastGlobal;
    m_hoverLastGlobal = cur;
    if (delta.manhattanLength() >= 0.01) {
        panBy(delta);
    }
}

bool GpuPreviewGLWidget::eventFilter(QObject * /*obj*/, QEvent *event)
{
    const QEvent::Type t = event->type();

    if (m_hoverPanning && (t == QEvent::MouseMove || t == QEvent::TabletMove || t == QEvent::HoverMove)) {
        if (t == QEvent::MouseMove || t == QEvent::TabletMove) {
            handleHoverPanMove(static_cast<QSinglePointEvent *>(event)->globalPosition());
        } else {
            handleHoverPanMove(QPointF(QCursor::pos()));
        }
        return true;
    }

    if (t == QEvent::WindowDeactivate || t == QEvent::FocusOut) {
        if (m_hoverPanning) slotStopHoverPan();
        m_spaceHeld = false;
        return false;
    }

    if (t != QEvent::KeyPress && t != QEvent::KeyRelease && t != QEvent::ShortcutOverride) {
        return false;
    }

    auto *ke = static_cast<QKeyEvent *>(event);

    // Track modifier transitions while hover-panning this preview
    if (m_hoverPanning && (ke->key() == Qt::Key_Control || ke->key() == Qt::Key_Shift)) {
        if (t == QEvent::KeyPress || t == QEvent::ShortcutOverride) {
            m_hoverPanReleaseTimer.stop();
            if (!ke->isAutoRepeat()) {
                if (ke->key() == Qt::Key_Control) m_hoverCtrlHeld = true;
                if (ke->key() == Qt::Key_Shift) m_hoverShiftHeld = true;
            }
        } else if (t == QEvent::KeyRelease && !ke->isAutoRepeat()) {
            if (ke->key() == Qt::Key_Control) {
                m_hoverCtrlHeld = false;
                m_hoverZooming = false;
            }
            if (ke->key() == Qt::Key_Shift) {
                m_hoverShiftHeld = false;
            }
        }
        return false;
    }

    // Track hover_pan release even if cursor briefly left the preview
    if (m_hoverPanning && matchesHoverPanKey(ke->key())) {
        if (t == QEvent::KeyRelease) {
            m_hoverPanReleaseTimer.start();
            return false; // Let KisInputManager see KeyRelease
        }
        if (t == QEvent::ShortcutOverride || t == QEvent::KeyPress) {
            m_hoverPanReleaseTimer.stop();
            if (t == QEvent::ShortcutOverride) event->accept();
            return true;
        }
    }

    if (ke->key() == Qt::Key_Space && t == QEvent::KeyRelease && !ke->isAutoRepeat()) {
        m_spaceHeld = false;
        return false;
    }

    if (!isCursorOverWidget() || isTextInputFocused()) {
        return false;
    }

    // Space + drag support on this preview
    if (ke->key() == Qt::Key_Space && (t == QEvent::ShortcutOverride || t == QEvent::KeyPress)) {
        m_spaceHeld = true;
        if (t == QEvent::ShortcutOverride) event->accept();
        return true;
    }

    // HoverPan (D / Ctrl+D / Shift+D) over this preview
    if ((t == QEvent::ShortcutOverride || t == QEvent::KeyPress) && matchesHoverPanKey(ke->key())) {
        m_hoverPanReleaseTimer.stop();
        if (!m_hoverPanning) {
            m_hoverPanning = true;
            m_hoverZooming = false;
            const Qt::KeyboardModifiers mods = QApplication::keyboardModifiers();
            m_hoverCtrlHeld = bool(mods & Qt::ControlModifier);
            m_hoverShiftHeld = bool(mods & Qt::ShiftModifier);
            m_hoverLastGlobal = QPointF(QCursor::pos());
        }
        if (t == QEvent::ShortcutOverride) event->accept();
        return true;
    }

    // Canvas mirror / rotate / zoom / reset shortcuts applied to THIS preview window
    if (t == QEvent::ShortcutOverride || t == QEvent::KeyPress) {
        auto handleAction = [&](auto fn, bool allowAutoRepeat) -> bool {
            if (t == QEvent::ShortcutOverride) {
                event->accept();
                if (allowAutoRepeat || !ke->isAutoRepeat()) {
                    fn();
                }
            }
            return true;
        };

        if (matchesActionShortcut(ke, QStringLiteral("mirror_canvas"))
            || matchesActionShortcut(ke, QStringLiteral("mirror_canvas_around_cursor"))
            || matchesActionShortcut(ke, QStringLiteral("mirror_canvas_around_canvas"))) {
            return handleAction([this]() { toggleFlipOverride(); }, false);
        }
        if (matchesActionShortcut(ke, QStringLiteral("rotate_canvas_right"))) {
            return handleAction([this]() { rotateByDegrees(15.0f); }, true);
        }
        if (matchesActionShortcut(ke, QStringLiteral("rotate_canvas_left"))) {
            return handleAction([this]() { rotateByDegrees(-15.0f); }, true);
        }
        if (matchesActionShortcut(ke, QStringLiteral("reset_canvas_rotation"))) {
            return handleAction([this]() { setRotationDegrees(0.0f); }, false);
        }
        if (matchesActionShortcut(ke, QStringLiteral("view_zoom_in"))) {
            return handleAction([this]() {
                zoomByFactor(1.25f, QPointF(mapFromGlobal(QCursor::pos())));
            }, true);
        }
        if (matchesActionShortcut(ke, QStringLiteral("view_zoom_out"))) {
            return handleAction([this]() {
                zoomByFactor(1.0f / 1.25f, QPointF(mapFromGlobal(QCursor::pos())));
            }, true);
        }
        if (matchesActionShortcut(ke, QStringLiteral("zoom_to_100pct"))
            || matchesActionShortcut(ke, QStringLiteral("zoom_to_fit"))
            || matchesActionShortcut(ke, QStringLiteral("reset_display"))) {
            return handleAction([this]() { resetView(); }, false);
        }
    }

    return false;
}

void GpuPreviewGLWidget::wheelEvent(QWheelEvent *event)
{
    double steps = 0.0;
    if (!event->angleDelta().isNull()) {
        steps = double(event->angleDelta().y()) / 120.0;
    } else if (!event->pixelDelta().isNull()) {
        steps = double(event->pixelDelta().y()) / 60.0;
    }
    if (std::abs(steps) > 1e-4) {
        if (event->modifiers() & Qt::ShiftModifier) {
            rotateByDegrees(float(steps * 15.0));
        } else {
            const float factor = float(std::pow(1.15, steps));
            zoomByFactor(factor, event->position());
        }
    }
    event->accept();
}

void GpuPreviewGLWidget::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::RightButton) {
        resetView();
        event->accept();
        return;
    }
    if (event->button() == Qt::MiddleButton) {
        const Qt::KeyboardModifiers mods = event->modifiers();
        m_dragStartPos = event->position();
        m_dragLastPos = event->position();
        m_dragZoomStart = m_userZoom;
        m_dragZoomAnchor = cellCenterOffset(event->position());
        if (mods & Qt::ControlModifier) {
            m_dragMode = DragMode::Zoom;
        } else if (mods & Qt::ShiftModifier) {
            m_dragMode = DragMode::Rotate;
        } else {
            m_dragMode = DragMode::Pan;
        }
        event->accept();
        return;
    }
    if (event->button() == Qt::LeftButton) {
        m_dragStartPos = event->position();
        m_dragLastPos = event->position();
        m_dragZoomStart = m_userZoom;
        m_dragZoomAnchor = cellCenterOffset(event->position());
        if (m_spaceHeld) {
            const Qt::KeyboardModifiers mods = event->modifiers();
            if (mods & Qt::ControlModifier) {
                m_dragMode = DragMode::Zoom;
            } else if (mods & Qt::ShiftModifier) {
                m_dragMode = DragMode::Rotate;
            } else {
                m_dragMode = DragMode::Pan;
            }
        } else {
            m_dragMode = DragMode::LeftPending;
        }
        event->accept();
        return;
    }
    QOpenGLWidget::mousePressEvent(event);
}

void GpuPreviewGLWidget::mouseMoveEvent(QMouseEvent *event)
{
    if (m_dragMode == DragMode::LeftPending) {
        if ((event->position() - m_dragStartPos).manhattanLength() >= 4.0) {
            m_dragMode = DragMode::Pan;
            m_dragLastPos = event->position();
        }
        event->accept();
        return;
    }

    if (m_dragMode == DragMode::Pan) {
        const QPointF delta = event->position() - m_dragLastPos;
        m_dragLastPos = event->position();
        panBy(delta);
        event->accept();
        return;
    }

    if (m_dragMode == DragMode::Zoom) {
        const qreal totalDelta = m_dragStartPos.y() - event->position().y();
        const float newZoom = std::clamp(
            float(m_dragZoomStart * std::pow(2.0, totalDelta * 0.007)),
            0.25f, 16.0f);
        if (std::abs(newZoom - m_userZoom) > 1e-4f) {
            const double ratio = double(newZoom) / double(m_userZoom);
            m_userPan = m_dragZoomAnchor * (1.0 - ratio) + m_userPan * ratio;
            m_userZoom = newZoom;
            triggerInteractiveRepaint();
        }
        m_dragLastPos = event->position();
        event->accept();
        return;
    }

    if (m_dragMode == DragMode::Rotate) {
        const QPointF center(width() * 0.5, height() * 0.5);
        const QPointF v0 = m_dragLastPos - center;
        const QPointF v1 = event->position() - center;
        double deltaDeg = 0.0;
        if (std::hypot(v0.x(), v0.y()) > 12.0 && std::hypot(v1.x(), v1.y()) > 12.0) {
            double d = (std::atan2(v1.y(), v1.x()) - std::atan2(v0.y(), v0.x())) * (180.0 / M_PI);
            while (d > 180.0) d -= 360.0;
            while (d < -180.0) d += 360.0;
            deltaDeg = d;
        } else {
            deltaDeg = (event->position().x() - m_dragLastPos.x()) * 0.4;
        }
        m_dragLastPos = event->position();
        if (std::abs(deltaDeg) > 0.01) {
            rotateByDegrees(float(deltaDeg));
        }
        event->accept();
        return;
    }

    QOpenGLWidget::mouseMoveEvent(event);
}

void GpuPreviewGLWidget::mouseReleaseEvent(QMouseEvent *event)
{
    if (m_dragMode == DragMode::LeftPending && event->button() == Qt::LeftButton) {
        m_dragMode = DragMode::None;
        if (canPlayAnimation() || m_animPlaying) {
            toggleAnimationPlayback();
        } else {
            requestRefresh();
        }
        event->accept();
        return;
    }
    if (m_dragMode != DragMode::None) {
        m_dragMode = DragMode::None;
        if (m_histogramEnabled) {
            triggerInteractiveRepaint();
        }
        event->accept();
        return;
    }
    QOpenGLWidget::mouseReleaseEvent(event);
}

namespace {

bool hasAnimatedNodeRecursive(KisNodeSP node)
{
    if (!node || !node->visible() || isIgnoredPreviewNode(node)) return false;
    if (node->isAnimated()) return true;
    KisNodeSP child = node->firstChild();
    while (child) {
        if (hasAnimatedNodeRecursive(child)) return true;
        child = child->nextSibling();
    }
    return false;
}

void maxKeyframeRecursive(KisNodeSP node, int &maxFrame)
{
    if (!node || !node->visible() || isIgnoredPreviewNode(node)) return;
    if (KisKeyframeChannel *ch = node->getKeyframeChannel(KisKeyframeChannel::Raster.id(), false)) {
        const QSet<int> times = ch->allKeyframeTimes();
        for (int t : times) {
            if (t > maxFrame) maxFrame = t;
        }
    }
    KisNodeSP child = node->firstChild();
    while (child) {
        maxKeyframeRecursive(child, maxFrame);
        child = child->nextSibling();
    }
}

} // namespace

bool GpuPreviewGLWidget::animFrameRange(int &outStart, int &outEnd) const
{
    outStart = 0;
    outEnd = 0;
    if (!m_canvas || !m_canvas->image() || !m_canvas->image()->animationInterface()) {
        return false;
    }
    KisImage *img = m_canvas->image().data();
    KisImageAnimationInterface *anim = img->animationInterface();
    if (!hasAnimatedNodeRecursive(img->root())) {
        return false;
    }
    const KisTimeSpan active = anim->activePlaybackRange();
    if (active.isValid() && !active.isInfinite() && active.end() > active.start()) {
        outStart = active.start();
        outEnd = active.end();
        return true;
    }
    const KisTimeSpan doc = anim->documentPlaybackRange();
    if (doc.isValid() && !doc.isInfinite() && doc.end() > doc.start()) {
        outStart = doc.start();
        outEnd = doc.end();
        return true;
    }
    int maxKey = 0;
    maxKeyframeRecursive(img->root(), maxKey);
    if (maxKey > 0) {
        outStart = 0;
        outEnd = maxKey;
        return true;
    }
    return false;
}

bool GpuPreviewGLWidget::canPlayAnimation() const
{
    int s = 0, e = 0;
    return animFrameRange(s, e) && (e > s);
}

void GpuPreviewGLWidget::updatePlayableState()
{
    const bool playable = canPlayAnimation();
    if (playable != m_lastPlayable) {
        m_lastPlayable = playable;
        Q_EMIT playableChanged(playable);
    }
}

void GpuPreviewGLWidget::setAnimationPlaying(bool playing)
{
    if (playing) {
        int start = 0, end = 0;
        if (!animFrameRange(start, end) || end <= start) {
            return;
        }
        KisImageAnimationInterface *anim = m_canvas->image()->animationInterface();
        const int fps = std::max(1, anim->framerate());
        if (!m_animPlaying) {
            const int cur = anim->currentUITime();
            m_animFrame = (cur >= start && cur <= end) ? cur : start;
        }
        m_animPlaying = true;
        m_animTimer.start(std::max(16, int(std::round(1000.0 / double(fps)))));
        Q_EMIT playingChanged(true);
        markDirtyAndSchedule(/*asyncSourceDirty=*/true);
    } else {
        if (!m_animPlaying && !m_animTimer.isActive()) {
            return;
        }
        m_animTimer.stop();
        m_animPlaying = false;
        Q_EMIT playingChanged(false);
        markDirtyAndSchedule(/*asyncSourceDirty=*/true);
    }
}

void GpuPreviewGLWidget::toggleAnimationPlayback()
{
    setAnimationPlaying(!m_animPlaying);
}

void GpuPreviewGLWidget::slotAnimTick()
{
    if (!m_animPlaying || !isVisible()) {
        if (m_animPlaying && !isVisible()) {
            setAnimationPlaying(false);
        }
        return;
    }
    // Pause animation frame work while the user is actively drawing on canvas.
    if (isCanvasBusy()) {
        return;
    }
    int start = 0, end = 0;
    if (!animFrameRange(start, end) || end <= start) {
        setAnimationPlaying(false);
        return;
    }
    if (m_animFrame < start || m_animFrame >= end) {
        m_animFrame = start;
    } else {
        ++m_animFrame;
    }
    const int fps = std::max(1, m_canvas->image()->animationInterface()->framerate());
    const int desiredMs = std::max(16, int(std::round(1000.0 / double(fps))));
    if (m_animTimer.interval() != desiredMs) {
        m_animTimer.setInterval(desiredMs);
    }
    markDirtyAndSchedule(/*asyncSourceDirty=*/true);
}

void GpuPreviewGLWidget::dispatchSoftProofJob(const QRectF &viewRect, const QRect &aligned,
                                              bool mirrored, int fboW, int fboH)
{
    if (!m_canvas || !m_canvas->image() || aligned.isEmpty()) return;
    if (m_inFlightGen == m_sourceGen) return;
    m_inFlightGen = m_sourceGen;
    m_inFlightTargetW = fboW;
    m_inFlightTargetH = fboH;
    GpuPreviewWorker::registerLatestGeneration(reinterpret_cast<quintptr>(this), m_sourceGen);

    const KoColorProfile *profile = nullptr;
    auto intent = KoColorConversionTransformation::internalRenderingIntent();
    auto flags = KoColorConversionTransformation::internalConversionFlags();
    if (m_canvas->displayColorConverter()) {
        const KisDisplayConfig cfg = m_canvas->displayColorConverter()->displayConfig();
        profile = cfg.profile;
        intent = cfg.intent;
        flags = cfg.conversionFlags;
    }

    QMetaObject::invokeMethod(
        GpuPreviewWorker::instance(),
        "captureSoftProof",
        Qt::QueuedConnection,
        Q_ARG(quintptr, reinterpret_cast<quintptr>(this)),
        Q_ARG(quint64, m_sourceGen),
        Q_ARG(KisImageWSP, m_canvas->image()),
        Q_ARG(QRectF, viewRect),
        Q_ARG(QRect, aligned),
        Q_ARG(bool, mirrored),
        Q_ARG(int, fboW),
        Q_ARG(int, fboH),
        Q_ARG(const KoColorProfile *, profile),
        Q_ARG(int, int(intent)),
        Q_ARG(int, int(flags)));
}

void GpuPreviewGLWidget::dispatchAnimFrameJob(int frame, const QRectF &viewRect, const QRect &aligned,
                                              bool mirrored, int fboW, int fboH)
{
    if (!m_canvas || !m_canvas->image() || aligned.isEmpty()) return;
    if (m_inFlightGen == m_sourceGen) return;
    m_inFlightGen = m_sourceGen;
    m_inFlightTargetW = fboW;
    m_inFlightTargetH = fboH;
    GpuPreviewWorker::registerLatestGeneration(reinterpret_cast<quintptr>(this), m_sourceGen);

    const KoColorProfile *profile = nullptr;
    auto intent = KoColorConversionTransformation::internalRenderingIntent();
    auto flags = KoColorConversionTransformation::internalConversionFlags();
    if (m_canvas->displayColorConverter()) {
        const KisDisplayConfig cfg = m_canvas->displayColorConverter()->displayConfig();
        profile = cfg.profile;
        intent = cfg.intent;
        flags = cfg.conversionFlags;
    }

    QMetaObject::invokeMethod(
        GpuPreviewWorker::instance(),
        "renderAnimFrame",
        Qt::QueuedConnection,
        Q_ARG(quintptr, reinterpret_cast<quintptr>(this)),
        Q_ARG(quint64, m_sourceGen),
        Q_ARG(KisImageWSP, m_canvas->image()),
        Q_ARG(int, frame),
        Q_ARG(QRectF, viewRect),
        Q_ARG(QRect, aligned),
        Q_ARG(bool, mirrored),
        Q_ARG(int, fboW),
        Q_ARG(int, fboH),
        Q_ARG(const KoColorProfile *, profile),
        Q_ARG(int, int(intent)),
        Q_ARG(int, int(flags)));
}

void GpuPreviewGLWidget::slotSoftProofReady(quintptr widgetId, quint64 generation,
                                            QImage image, QRectF viewRect,
                                            QRect aligned, bool mirrored)
{
    if (widgetId != reinterpret_cast<quintptr>(this)) return;
    if (generation != m_sourceGen) return;
    m_inFlightGen = 0;
    m_inFlightTargetW = 0;
    m_inFlightTargetH = 0;
    m_asyncImage = std::move(image);
    m_asyncViewRect = viewRect;
    m_asyncAligned = aligned;
    m_asyncMirrored = mirrored;
    m_asyncAnimFrame = -1;
    m_asyncTexDirty = true;
    m_asyncSourceDirty = false;
    m_baseDirty = true;
    m_waveletDirty = true;
    m_histogramDirty = true;
    m_contentDirty = true;
    if (!isVisible()) return;
    if (isCanvasBusy()) {
        if (!m_busyDeferTimer.isActive()) m_busyDeferTimer.start();
        return;
    }
    update();
}

void GpuPreviewGLWidget::slotAnimFrameReady(quintptr widgetId, quint64 generation,
                                            int frame, QImage image, QRectF viewRect,
                                            QRect aligned, bool mirrored)
{
    if (widgetId != reinterpret_cast<quintptr>(this)) return;
    if (generation != m_sourceGen) return;
    m_asyncImage = std::move(image);
    m_asyncViewRect = viewRect;
    m_asyncAligned = aligned;
    m_asyncMirrored = mirrored;
    m_asyncAnimFrame = frame;
    m_asyncTexDirty = true;
    m_asyncSourceDirty = false;
    m_baseDirty = true;
    m_waveletDirty = true;
    m_histogramDirty = true;
    m_contentDirty = true;
    if (!isVisible()) return;
    if (isCanvasBusy()) {
        if (!m_busyDeferTimer.isActive()) m_busyDeferTimer.start();
        return;
    }
    update();
}

void GpuPreviewGLWidget::slotWorkerJobDeferred(quintptr widgetId, quint64 generation)
{
    if (widgetId != reinterpret_cast<quintptr>(this)) return;
    if (m_inFlightGen == generation) {
        m_inFlightGen = 0;
        m_inFlightTargetW = 0;
        m_inFlightTargetH = 0;
    }
    if (isVisible() && !m_busyDeferTimer.isActive()) {
        m_busyDeferTimer.start();
    }
}

void GpuPreviewGLWidget::slotHistogramReady(quintptr widgetId, quint64 generation,
                                            GpuPreviewHistogramData data)
{
    if (widgetId != reinterpret_cast<quintptr>(this)) return;
    if (generation != m_histGen) return;
    Q_EMIT histogramUpdated(data);
}

QString GpuPreviewGLWidget::currentDocumentKey() const
{
    if (!m_canvas || !m_canvas->imageView() || !m_canvas->imageView()->document()) {
        return {};
    }
    const QString path = m_canvas->imageView()->document()->path();
    if (!path.isEmpty()) {
        return path;
    }
    return QString::number(reinterpret_cast<quintptr>(m_canvas->imageView()->document()));
}

namespace {

void collectPreviewCropBounds(KisNodeSP node, bool ignoredAncestor, QRect &unionRect)
{
    if (!node) return;
    const QString name = node->name();
    const bool ignored = ignoredAncestor || name.contains(QStringLiteral("[ignore]"), Qt::CaseInsensitive);
    if (!ignored && name.contains(QStringLiteral("[crop]"), Qt::CaseInsensitive)) {
        const QRect b = node->exactBounds();
        if (!b.isEmpty()) {
            unionRect = unionRect.isEmpty() ? b : unionRect.united(b);
        }
    }
    for (KisNodeSP child = node->firstChild(); child; child = child->nextSibling()) {
        collectPreviewCropBounds(child, ignored, unionRect);
    }
}

QRectF resolvePreviewFrameBounds(KisImageSP image)
{
    if (!image) return {};
    const QRect full = image->bounds();
    if (full.isEmpty()) return {};
    QRect crop;
    collectPreviewCropBounds(image->root(), false, crop);
    crop = crop.intersected(full);
    if (!crop.isEmpty() && crop != full) {
        return QRectF(crop);
    }
    return QRectF(full);
}

} // namespace

QRectF GpuPreviewGLWidget::computeViewImageRect(bool &outMirrored) const
{
    outMirrored = false;
    if (!m_canvas || !m_canvas->image()) {
        return {};
    }

    const QRectF imgBounds = m_respectCrop
                                 ? resolvePreviewFrameBounds(m_canvas->image())
                                 : QRectF(m_canvas->image()->bounds());
    if (imgBounds.isEmpty()) {
        return {};
    }

    if (m_locked) {
        const QString key = currentDocumentKey();
        auto it = m_lockedViews.constFind(key);
        if (it != m_lockedViews.constEnd() && !it->imageRect.isEmpty()) {
            outMirrored = it->mirrored;
            return it->imageRect.intersected(imgBounds);
        }
    }

    outMirrored = m_canvas->xAxisMirrored();
    QWidget *cw = m_canvas->canvasWidget();
    if (!cw || !m_canvas->coordinatesConverter()) {
        return imgBounds;
    }

    const QRectF widgetRect(cw->rect());
    const QRectF visibleInImg = m_canvas->coordinatesConverter()->widgetToImage(widgetRect);
    QRectF clipped = visibleInImg.intersected(imgBounds);
    if (clipped.width() < 2.0 || clipped.height() < 2.0) {
        return imgBounds;
    }
    return clipped;
}

float GpuPreviewGLWidget::distanceScaleForFilter() const
{
    switch (m_filter) {
    case GpuPreviewFilter::Distance1: return 0.60f;
    case GpuPreviewFilter::Distance2: return 0.36f;
    case GpuPreviewFilter::Distance3: return 0.22f;
    case GpuPreviewFilter::Distance4: return 0.13f;
    default: return 1.0f;
    }
}

bool GpuPreviewGLWidget::singleFilterNeedsWavelet(GpuPreviewFilter f)
{
    switch (f) {
    case GpuPreviewFilter::FourSplitAltLadder:
    case GpuPreviewFilter::WaveletSheet:
    case GpuPreviewFilter::WaveletBase:
    case GpuPreviewFilter::WaveletCoarse:
    case GpuPreviewFilter::WaveletMid:
    case GpuPreviewFilter::WaveletFine:
    case GpuPreviewFilter::Posterize:
    case GpuPreviewFilter::LocalContrastLce:
    case GpuPreviewFilter::CartoonMid:
    case GpuPreviewFilter::DistanceLadder:
    case GpuPreviewFilter::DetailBands:
    case GpuPreviewFilter::DetailBandCoarse:
    case GpuPreviewFilter::DetailBandMid:
    case GpuPreviewFilter::DetailBandFine:
    case GpuPreviewFilter::SquintBase:
    case GpuPreviewFilter::SharpenWavelet6:
    case GpuPreviewFilter::LocalContrastSimple:
    case GpuPreviewFilter::SharpenMultiscale:
    case GpuPreviewFilter::SharpenOctave:
    case GpuPreviewFilter::CartoonSoft:
    case GpuPreviewFilter::CartoonHard:
    case GpuPreviewFilter::Cutout:
    case GpuPreviewFilter::Retinex:
    case GpuPreviewFilter::PopShadows:
    case GpuPreviewFilter::Blur:
    case GpuPreviewFilter::FreakyDetails:
    case GpuPreviewFilter::MightyDetails:
    case GpuPreviewFilter::Deblur:
        return true;
    default:
        return false;
    }
}

bool GpuPreviewGLWidget::filterNeedsWavelet() const
{
    if (m_gridLayout == GpuPreviewGridLayout::Single) {
        return singleFilterNeedsWavelet(m_filter);
    }
    int cols = 1, rows = 1;
    gridDimensions(m_gridLayout, cols, rows);
    const int count = qMin(MaxPanes, cols * rows);
    for (int i = 0; i < count; ++i) {
        if (singleFilterNeedsWavelet(m_paneFilters[i])) {
            return true;
        }
    }
    return false;
}

void GpuPreviewGLWidget::initializeGL()
{
    initializeOpenGLFunctions();
    m_glInitialized = true;

    m_vao.create();
    m_vao.bind();
    m_vbo.create();
    m_vbo.bind();
    m_vbo.setUsagePattern(QOpenGLBuffer::StreamDraw);
    m_vbo.allocate(6 * 4 * sizeof(float));

    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          reinterpret_cast<void *>(2 * sizeof(float)));

    m_vbo.release();
    m_vao.release();

    // Dedicated sampler object for reading shared KisTextureTiles:
    // overrides MIN_FILTER to GL_LINEAR (sampling level 0 without mutating
    // Krita's shared texture parameters), preventing black incomplete-mipmap
    // tiles and stale blurry LOD planes.
    glGenSamplers(1, &m_tileSampler);
    glSamplerParameteri(m_tileSampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glSamplerParameteri(m_tileSampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glSamplerParameteri(m_tileSampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(m_tileSampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    // Trilinear mipmap sampler for our own m_animTex (soft-proofing / [ignore] / anim)
    glGenSamplers(1, &m_asyncSampler);
    glSamplerParameteri(m_asyncSampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glSamplerParameteri(m_asyncSampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glSamplerParameteri(m_asyncSampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(m_asyncSampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    buildShaders();
}

void GpuPreviewGLWidget::buildShaders()
{
    m_tileProgram = std::make_unique<QOpenGLShaderProgram>();
    m_tileProgram->addShaderFromSourceCode(QOpenGLShader::Vertex, kTileVertSrc);
    m_tileProgram->addShaderFromSourceCode(QOpenGLShader::Fragment, kTileFragSrc);
    if (!m_tileProgram->link()) {
        qWarning() << "[GpuPreview] tile shader link failed:" << m_tileProgram->log();
    }

    m_aaProgram = std::make_unique<QOpenGLShaderProgram>();
    m_aaProgram->addShaderFromSourceCode(QOpenGLShader::Vertex, kWaveletVertSrc);
    m_aaProgram->addShaderFromSourceCode(QOpenGLShader::Fragment, kAntiAliasFragSrc);
    if (!m_aaProgram->link()) {
        qWarning() << "[GpuPreview] anti-aliasing shader link failed:" << m_aaProgram->log();
    }

    m_waveletProgram = std::make_unique<QOpenGLShaderProgram>();
    m_waveletProgram->addShaderFromSourceCode(QOpenGLShader::Vertex, kWaveletVertSrc);
    m_waveletProgram->addShaderFromSourceCode(QOpenGLShader::Fragment, kWaveletFragSrc);
    if (!m_waveletProgram->link()) {
        qWarning() << "[GpuPreview] wavelet shader link failed:" << m_waveletProgram->log();
    }

    m_filterProgram = std::make_unique<QOpenGLShaderProgram>();
    m_filterProgram->addShaderFromSourceCode(QOpenGLShader::Vertex, kFilterVertSrc);
    m_filterProgram->addShaderFromSourceCode(QOpenGLShader::Fragment, kFilterFragSrc);
    if (!m_filterProgram->link()) {
        qWarning() << "[GpuPreview] filter shader link failed:" << m_filterProgram->log();
    }
}

void GpuPreviewGLWidget::ensureFbo(std::unique_ptr<QOpenGLFramebufferObject> &fbo, int w, int h,
                                   GLenum internalFormat)
{
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (fbo && fbo->width() == w && fbo->height() == h
        && fbo->format().internalTextureFormat() == internalFormat) {
        return;
    }
    QOpenGLFramebufferObjectFormat fmt;
    fmt.setInternalTextureFormat(internalFormat);
    fmt.setTextureTarget(GL_TEXTURE_2D);
    fbo = std::make_unique<QOpenGLFramebufferObject>(QSize(w, h), fmt);
}

void GpuPreviewGLWidget::drawQuad(float x0, float y0, float x1, float y1,
                                  float u0, float v0, float u1, float v1)
{
    const float verts[24] = {
        x0, y0, u0, v0,
        x1, y0, u1, v0,
        x1, y1, u1, v1,
        x0, y0, u0, v0,
        x1, y1, u1, v1,
        x0, y1, u0, v1,
    };
    m_vbo.bind();
    m_vbo.write(0, verts, sizeof(verts));
    m_vbo.release();
    glDrawArrays(GL_TRIANGLES, 0, 6);
}

bool GpuPreviewGLWidget::isCompositeFilter(GpuPreviewFilter f)
{
    switch (f) {
    case GpuPreviewFilter::TwoSplitAlt:
    case GpuPreviewFilter::FourSplit:
    case GpuPreviewFilter::FourSplitAlt:
    case GpuPreviewFilter::FourSplitAltLadder:
    case GpuPreviewFilter::WaveletSheet:
    case GpuPreviewFilter::DistanceLadder:
    case GpuPreviewFilter::DetailBands:
    case GpuPreviewFilter::ChannelsRGB:
        return true;
    default:
        return false;
    }
}

QMatrix4x4 GpuPreviewGLWidget::buildViewMvp(const QRectF &viewRect, bool mirrored,
                                            double cellLogicalW, double cellLogicalH) const
{
    const double fitScale = std::min(cellLogicalW / std::max(1.0, viewRect.width()),
                                     cellLogicalH / std::max(1.0, viewRect.height()));
    const double totalScale = fitScale * double(m_userZoom);
    const QPointF vc = viewRect.center();

    // Map cell-center logical pixels (+x right, +y down) -> OpenGL NDC (+x right, +y up)
    QMatrix4x4 ndc;
    ndc.ortho(float(-cellLogicalW * 0.5), float(cellLogicalW * 0.5),
              float(cellLogicalH * 0.5),  float(-cellLogicalH * 0.5),
              -1.0f, 1.0f);

    QMatrix4x4 xform;
    xform.translate(float(m_userPan.x()), float(m_userPan.y()), 0.0f);
    if (mirrored) {
        xform.scale(-1.0f, 1.0f, 1.0f);
    }
    if (std::abs(m_userRotationDeg) > 1e-4f) {
        xform.rotate(m_userRotationDeg, 0.0f, 0.0f, 1.0f);
    }
    xform.scale(float(totalScale), float(totalScale), 1.0f);
    xform.translate(float(-vc.x()), float(-vc.y()), 0.0f);

    return ndc * xform;
}

void GpuPreviewGLWidget::drawTransformedViewQuad(const QMatrix4x4 &mvp, const QRectF &viewRect)
{
    const QVector4D c0 = mvp * QVector4D(float(viewRect.left()),  float(viewRect.top()),    0.0f, 1.0f);
    const QVector4D c1 = mvp * QVector4D(float(viewRect.right()), float(viewRect.top()),    0.0f, 1.0f);
    const QVector4D c2 = mvp * QVector4D(float(viewRect.right()), float(viewRect.bottom()), 0.0f, 1.0f);
    const QVector4D c3 = mvp * QVector4D(float(viewRect.left()),  float(viewRect.bottom()), 0.0f, 1.0f);

    const float verts[24] = {
        c0.x(), c0.y(), c0.x() * 0.5f + 0.5f, c0.y() * 0.5f + 0.5f,
        c1.x(), c1.y(), c1.x() * 0.5f + 0.5f, c1.y() * 0.5f + 0.5f,
        c2.x(), c2.y(), c2.x() * 0.5f + 0.5f, c2.y() * 0.5f + 0.5f,
        c0.x(), c0.y(), c0.x() * 0.5f + 0.5f, c0.y() * 0.5f + 0.5f,
        c2.x(), c2.y(), c2.x() * 0.5f + 0.5f, c2.y() * 0.5f + 0.5f,
        c3.x(), c3.y(), c3.x() * 0.5f + 0.5f, c3.y() * 0.5f + 0.5f,
    };
    m_vbo.bind();
    m_vbo.write(0, verts, sizeof(verts));
    m_vbo.release();
    glDrawArrays(GL_TRIANGLES, 0, 6);
}

void GpuPreviewGLWidget::uploadAsyncImageToBaseFbo(const QImage &qimg, const QMatrix4x4 &mvp,
                                                   const QRect &aligned,
                                                   int fboW, int fboH)
{
    ensureFbo(m_baseFbo, fboW, fboH);
    m_baseFbo->bind();
    glViewport(0, 0, fboW, fboH);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_BLEND);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    if (qimg.isNull() || aligned.isEmpty()) {
        m_baseFbo->release();
        return;
    }

    if (m_animTex == 0) {
        glGenTextures(1, &m_animTex);
        m_animTexW = 0;
        m_animTexH = 0;
        m_asyncTexDirty = true;
    }

    m_tileProgram->bind();
    m_tileProgram->setUniformValue("uMvp", mvp);
    m_tileProgram->setUniformValue("uTex", 0);
    m_tileProgram->setUniformValue("uAntiAlias", m_antiAliasing ? 1 : 0);
    m_tileProgram->setUniformValue("uHasMipmaps", m_antiAliasing ? 1 : 0);
    m_tileProgram->setUniformValue("uUvBounds", QVector4D(0.0f, 0.0f, 1.0f, 1.0f));

    glActiveTexture(GL_TEXTURE0);
    glBindSampler(0, m_antiAliasing ? m_asyncSampler : m_tileSampler);
    glBindTexture(GL_TEXTURE_2D, m_animTex);
    if (m_asyncTexDirty) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        if (m_animTexW == qimg.width() && m_animTexH == qimg.height()) {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, qimg.width(), qimg.height(),
                            GL_BGRA, GL_UNSIGNED_BYTE, qimg.constBits());
        } else {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, qimg.width(), qimg.height(), 0,
                         GL_BGRA, GL_UNSIGNED_BYTE, qimg.constBits());
            m_animTexW = qimg.width();
            m_animTexH = qimg.height();
        }
        glGenerateMipmap(GL_TEXTURE_2D);
        m_asyncTexDirty = false;
    }

    m_vao.bind();
    drawQuad(float(aligned.left()), float(aligned.top()),
             float(aligned.right() + 1), float(aligned.bottom() + 1),
             0.0f, 0.0f, 1.0f, 1.0f);
    m_vao.release();

    glBindTexture(GL_TEXTURE_2D, 0);
    glBindSampler(0, 0);
    m_tileProgram->release();
    m_baseFbo->release();
}

void GpuPreviewGLWidget::renderTilesToBaseFbo(const QRectF &viewRect, const QMatrix4x4 &mvp,
                                              int fboW, int fboH)
{
    ensureFbo(m_baseFbo, fboW, fboH);
    m_baseFbo->bind();
    glViewport(0, 0, fboW, fboH);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_BLEND);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    auto *glCanvas = dynamic_cast<KisOpenGLCanvas2 *>(m_canvas->canvasWidget());
    if (!glCanvas) {
        m_baseFbo->release();
        return;
    }
    KisOpenGLImageTexturesSP textures = glCanvas->openGLImageTextures();
    if (!textures) {
        m_baseFbo->release();
        return;
    }

    const QRect imgBounds = textures->storedImageBounds();
    const QRect aligned = viewRect.toAlignedRect().intersected(imgBounds);
    if (aligned.isEmpty()) {
        m_baseFbo->release();
        return;
    }

    m_tileProgram->bind();
    m_tileProgram->setUniformValue("uMvp", mvp);
    m_tileProgram->setUniformValue("uTex", 0);
    m_tileProgram->setUniformValue("uAntiAlias", m_antiAliasing ? 1 : 0);
    m_tileProgram->setUniformValue("uHasMipmaps", 0);

    const int firstCol = qMax(0, textures->xToCol(aligned.left()));
    const int lastCol  = textures->xToCol(aligned.right());
    const int firstRow = qMax(0, textures->yToRow(aligned.top()));
    const int lastRow  = textures->yToRow(aligned.bottom());

    glActiveTexture(GL_TEXTURE0);
    glBindSampler(0, m_tileSampler);
    m_vao.bind();

    for (int col = firstCol; col <= lastCol; ++col) {
        for (int row = firstRow; row <= lastRow; ++row) {
            KisTextureTile *tile = textures->getTextureTileCR(col, row);
            if (!tile || tile->textureId() == 0) continue;

            const QRectF ir(tile->tileRectInImagePixels());
            const QRectF tr = tile->tileRectInTexturePixels();

            const float uMin = float(std::min(tr.left(), tr.right()));
            const float uMax = float(std::max(tr.left(), tr.right()));
            const float vMin = float(std::min(tr.top(), tr.bottom()));
            const float vMax = float(std::max(tr.top(), tr.bottom()));
            m_tileProgram->setUniformValue("uUvBounds", QVector4D(uMin, vMin, uMax, vMax));

            glBindTexture(GL_TEXTURE_2D, tile->textureId());
            drawQuad(float(ir.left()), float(ir.top()),
                     float(ir.right()), float(ir.bottom()),
                     float(tr.left()), float(tr.top()),
                     float(tr.right()), float(tr.bottom()));
        }
    }

    glBindTexture(GL_TEXTURE_2D, 0);
    glBindSampler(0, 0);
    m_vao.release();
    m_tileProgram->release();
    m_baseFbo->release();
}

void GpuPreviewGLWidget::runAntiAliasPass(std::unique_ptr<QOpenGLFramebufferObject> &targetFbo,
                                          int w, int h)
{
    if (!m_aaProgram || !m_aaProgram->isLinked() || !targetFbo || !targetFbo->isValid()) {
        return;
    }

    ensureFbo(m_aaFbo, w, h);
    m_aaFbo->bind();
    glViewport(0, 0, w, h);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_BLEND);

    m_aaProgram->bind();
    m_aaProgram->setUniformValue("uTex", 0);
    m_aaProgram->setUniformValue("uTexelSize",
                                 QVector2D(1.0f / float(qMax(1, w)),
                                           1.0f / float(qMax(1, h))));

    glActiveTexture(GL_TEXTURE0);
    glBindSampler(0, 0);
    glBindTexture(GL_TEXTURE_2D, targetFbo->texture());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    m_vao.bind();
    drawQuad(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
    m_vao.release();

    glBindTexture(GL_TEXTURE_2D, 0);
    m_aaProgram->release();
    m_aaFbo->release();

    std::swap(targetFbo, m_aaFbo);
}

void GpuPreviewGLWidget::runWaveletPasses(int fboW, int fboH)
{
    // Scale-invariant perceptual viewing-distance ladder:
    // Stepping back physically from a painting loses detail in proportion to
    // the painting's size (angular resolution), not a fixed preview pixel radius.
    // Each rung steps back by ~2.1x in viewing distance (1 perceptual octave):
    //   m_wavFbo[0] (fine   / 1 step back):         sigma = 0.35% of refDim
    //   m_wavFbo[1] (mid    / across the studio):   sigma = 0.75% of refDim
    //   m_wavFbo[2] (coarse / across the room):     sigma = 1.60% of refDim
    //   m_wavFbo[3] (base   / far gallery / thumb): sigma = 3.20% of refDim
    // On a ~360-400 px preview this lands at ~1.3, 2.8, 6.0, 12.0 px (aligned
    // with the original `@wavelet 5` 1.0/2.2/4.6/9.2 px ladder, instead of the
    // 74 px over-blur that wiped out major compositional shapes).
    //
    // Each separable 5-tap B3-spline pass (1, 4, 6, 4, 1)/16 at step d adds
    // variance d^2. Using GL_LINEAR and capping d <= max(1, 1.5 * curSigma)
    // (starting at d <= 1.0 on the sharp base) guarantees zero à-trous ringing
    // at every preview docker size.
    const int wavW = fboW;
    const int wavH = fboH;
    const float refDim = std::max(64.0f, std::sqrt(float(wavW) * float(wavH))) * m_waveletBlurScale;
    static constexpr float kRungFrac[4] = { 0.0035f, 0.0075f, 0.0160f, 0.0320f };

    ensureFbo(m_wavSrcFbo, wavW, wavH, GL_RGBA16F);
    ensureFbo(m_wavTmpFbo, wavW, wavH, GL_RGBA16F);
    for (auto &fbo : m_wavFbo) {
        ensureFbo(fbo, wavW, wavH, GL_RGBA16F);
    }

    m_waveletProgram->bind();
    m_waveletProgram->setUniformValue("uTex", 0);
    m_vao.bind();
    glActiveTexture(GL_TEXTURE0);
    glBindSampler(0, 0);
    glViewport(0, 0, wavW, wavH);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_BLEND);

    GLuint srcTex = m_baseFbo->texture();
    float curVar = 0.0f;

    auto runSeparablePass = [&](float d, QOpenGLFramebufferObject *dstFbo) {
        // X pass -> m_wavTmpFbo
        m_wavTmpFbo->bind();
        glBindTexture(GL_TEXTURE_2D, srcTex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        m_waveletProgram->setUniformValue("uStep", QVector2D(d / float(wavW), 0.0f));
        drawQuad(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
        m_wavTmpFbo->release();

        // Y pass -> dstFbo
        dstFbo->bind();
        glBindTexture(GL_TEXTURE_2D, m_wavTmpFbo->texture());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        m_waveletProgram->setUniformValue("uStep", QVector2D(0.0f, d / float(wavH)));
        drawQuad(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
        dstFbo->release();

        srcTex = dstFbo->texture();
        curVar += d * d;
    };

    for (int rung = 0; rung < 4; ++rung) {
        const float targetSigma = std::max(0.5f, refDim * kRungFrac[rung]);
        const float targetVar = targetSigma * targetSigma;

        int guard = 0;
        bool written = false;
        while ((!written || curVar < targetVar - 1e-3f) && guard < 16) {
            ++guard;
            const float remVar = std::max(0.0f, targetVar - curVar);
            const float needD = std::sqrt(remVar);
            const float maxSafeD = (curVar <= 1e-6f)
                                       ? 1.0f
                                       : std::max(1.0f, 1.5f * std::sqrt(curVar));
            const bool isFinal = (needD <= maxSafeD + 1e-4f) || (guard == 16);
            const float d = isFinal ? needD : maxSafeD;
            QOpenGLFramebufferObject *dstFbo = isFinal ? m_wavFbo[rung].get() : m_wavSrcFbo.get();
            runSeparablePass(d, dstFbo);
            written = isFinal;
        }
    }

    glBindTexture(GL_TEXTURE_2D, 0);
    m_vao.release();
    m_waveletProgram->release();
}

void GpuPreviewGLWidget::startAsyncHistogramReadback()
{
    if (!m_histogramEnabled || !m_baseFbo) {
        return;
    }

    constexpr int kHistSize = 64;
    constexpr int kBufBytes = kHistSize * kHistSize * 4;
    ensureFbo(m_histFbo, kHistSize, kHistSize);

    if (m_histPbo == 0) {
        glGenBuffers(1, &m_histPbo);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, m_histPbo);
        glBufferData(GL_PIXEL_PACK_BUFFER, kBufBytes, nullptr, GL_STREAM_READ);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    }
    if (m_histFence != nullptr) {
        glDeleteSync(m_histFence);
        m_histFence = nullptr;
    }

    // Non-blocking GPU->PBO readback: never stalls the main canvas pipeline.
    glBindFramebuffer(GL_READ_FRAMEBUFFER, m_baseFbo->handle());
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, m_histFbo->handle());
    glBlitFramebuffer(0, 0, m_baseFbo->width(), m_baseFbo->height(),
                      0, 0, kHistSize, kHistSize,
                      GL_COLOR_BUFFER_BIT, GL_LINEAR);

    glBindFramebuffer(GL_READ_FRAMEBUFFER, m_histFbo->handle());
    glBindBuffer(GL_PIXEL_PACK_BUFFER, m_histPbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    glReadPixels(0, 0, kHistSize, kHistSize, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, defaultFramebufferObject());

    m_histFence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    ++m_histGen;
    if (!m_histPollTimer.isActive()) {
        m_histPollTimer.start();
    }
}

void GpuPreviewGLWidget::slotPollHistogramPbo()
{
    if (!m_glInitialized || m_histFence == nullptr || m_histPbo == 0) {
        m_histPollTimer.stop();
        return;
    }
    // Never touch GL context while drawing is active.
    if (isCanvasBusy()) {
        return;
    }
    if (!context()) {
        m_histPollTimer.stop();
        return;
    }

    makeCurrent();
    const GLenum status = glClientWaitSync(m_histFence, 0, 0);
    if (status == GL_TIMEOUT_EXPIRED) {
        doneCurrent();
        return;
    }
    glDeleteSync(m_histFence);
    m_histFence = nullptr;
    m_histPollTimer.stop();

    QByteArray pixels;
    if (status == GL_ALREADY_SIGNALED || status == GL_CONDITION_SATISFIED) {
        constexpr int kHistSize = 64;
        constexpr int kBufBytes = kHistSize * kHistSize * 4;
        glBindBuffer(GL_PIXEL_PACK_BUFFER, m_histPbo);
        const void *ptr = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, kBufBytes, GL_MAP_READ_BIT);
        if (ptr) {
            pixels.resize(kBufBytes);
            std::memcpy(pixels.data(), ptr, size_t(kBufBytes));
            glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    }
    doneCurrent();

    if (!pixels.isEmpty()) {
        QMetaObject::invokeMethod(
            GpuPreviewWorker::instance(),
            "computeHistogram",
            Qt::QueuedConnection,
            Q_ARG(quintptr, reinterpret_cast<quintptr>(this)),
            Q_ARG(quint64, m_histGen),
            Q_ARG(QByteArray, pixels),
            Q_ARG(int, 64 * 64));
    }
}

void GpuPreviewGLWidget::blitCachedOutput(int vpW, int vpH)
{
    glBindFramebuffer(GL_FRAMEBUFFER, defaultFramebufferObject());
    glViewport(0, 0, vpW, vpH);
    glClearColor(0.14f, 0.14f, 0.14f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    if (m_cachedOutputFbo && m_cachedOutputFbo->isValid()) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, m_cachedOutputFbo->handle());
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, defaultFramebufferObject());
        glBlitFramebuffer(0, 0, m_cachedOutputFbo->width(), m_cachedOutputFbo->height(),
                          0, 0, vpW, vpH,
                          GL_COLOR_BUFFER_BIT, GL_LINEAR);
        glBindFramebuffer(GL_FRAMEBUFFER, defaultFramebufferObject());
    }
}

void GpuPreviewGLWidget::resizeGL(int /*w*/, int /*h*/)
{
    m_contentDirty = true;
    m_baseDirty = true;
    m_waveletDirty = true;
    m_refineTimer.start();
}

void GpuPreviewGLWidget::paintGL()
{
    const qreal dpr = devicePixelRatioF();
    const int vpW = qMax(1, int(std::round(width() * dpr)));
    const int vpH = qMax(1, int(std::round(height() * dpr)));

    if (!m_canvas || !m_canvas->image() || !m_tileProgram || !m_filterProgram) {
        glBindFramebuffer(GL_FRAMEBUFFER, defaultFramebufferObject());
        glViewport(0, 0, vpW, vpH);
        glClearColor(0.14f, 0.14f, 0.14f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        return;
    }

    // Drawing priority: if the canvas is busy OR nothing changed since our
    // cached preview render, just blit the cached FBO in <0.02 ms and bail!
    const bool sizeMismatch = (!m_cachedOutputFbo || m_cachedOutputFbo->width() != vpW
                               || m_cachedOutputFbo->height() != vpH);
    if (isCanvasBusy() || (!m_contentDirty && !sizeMismatch)) {
        blitCachedOutput(vpW, vpH);
        if ((m_contentDirty || sizeMismatch) && !m_busyDeferTimer.isActive()) {
            m_busyDeferTimer.start();
        }
        return;
    }

    bool canvasMirrored = false;
    const QRectF viewRect = computeViewImageRect(canvasMirrored);
    if (viewRect.isEmpty()) {
        blitCachedOutput(vpW, vpH);
        return;
    }
    const bool effectiveMirror = canvasMirrored ^ m_flipOverride;

    int gridCols = 1, gridRows = 1;
    gridDimensions(m_gridLayout, gridCols, gridRows);
    const bool multiPane = (gridCols > 1 || gridRows > 1);
    const bool twoSplitSingle = (!multiPane && m_filter == GpuPreviewFilter::TwoSplitAlt);
    int twoSplitCols = 1, twoSplitRows = 1;
    if (twoSplitSingle) {
        if (vpW >= vpH) {
            twoSplitCols = 2; twoSplitRows = 1;
        } else {
            twoSplitCols = 1; twoSplitRows = 2;
        }
    }
    const bool tiledLayout = multiPane || twoSplitSingle;
    const int layoutCols = multiPane ? gridCols : twoSplitCols;
    const int layoutRows = multiPane ? gridRows : twoSplitRows;
    const int cellGap = tiledLayout ? qMax(2, int(std::round(2.0 * dpr))) : 0;

    int cellW = vpW, cellH = vpH, gridX = 0, gridY = 0;
    int fboW = 1, fboH = 1;
    if (tiledLayout) {
        const int availW = qMax(1, vpW - cellGap * (layoutCols - 1));
        const int availH = qMax(1, vpH - cellGap * (layoutRows - 1));
        cellW = qMax(1, availW / layoutCols);
        cellH = qMax(1, availH / layoutRows);
        const int totalW = layoutCols * cellW + cellGap * (layoutCols - 1);
        const int totalH = layoutRows * cellH + cellGap * (layoutRows - 1);
        gridX = (vpW - totalW) / 2;
        gridY = (vpH - totalH) / 2;
        fboW = cellW;
        fboH = cellH;
    } else {
        const float distScale = distanceScaleForFilter();
        fboW = qMax(1, int(std::round(cellW * distScale)));
        fboH = qMax(1, int(std::round(cellH * distScale)));
    }

    const double cellLogicalW = double(cellW) / std::max(0.5, dpr);
    const double cellLogicalH = double(cellH) / std::max(0.5, dpr);
    const QMatrix4x4 viewMvp = buildViewMvp(viewRect, effectiveMirror, cellLogicalW, cellLogicalH);

    auto *glCanvas = dynamic_cast<KisOpenGLCanvas2 *>(m_canvas->canvasWidget());
    KisOpenGLImageTexturesSP textures = glCanvas ? glCanvas->openGLImageTextures() : KisOpenGLImageTexturesSP();
    const bool hasIgnoredLayers = hasVisibleIgnoredNode(m_canvas->image()->root());
    const bool needSoftProofWorker = (!m_animPlaying && textures && textures->softProofingActive());
    const bool needAsyncSource = m_animPlaying || needSoftProofWorker || hasIgnoredLayers;

    const bool effectiveAA = m_antiAliasing;
    const bool baseValid = !m_baseDirty
                           && m_baseFbo && m_baseFbo->isValid()
                           && m_cachedBaseW == fboW
                           && m_cachedBaseH == fboH
                           && m_cachedBaseAA == effectiveAA
                           && m_cachedBaseAsync == needAsyncSource
                           && m_cachedMirror == effectiveMirror
                           && m_cachedViewRect == viewRect
                           && std::abs(m_cachedZoom - m_userZoom) < 1e-4f
                           && std::abs(m_cachedRotationDeg - m_userRotationDeg) < 1e-3f
                           && (m_cachedPan - m_userPan).manhattanLength() < 1e-3;

    if (needAsyncSource) {
        const QRect imgBounds = m_canvas->image()->bounds();
        const QRect aligned = viewRect.toAlignedRect().intersected(imgBounds);
        const bool frameStale = m_animPlaying && (m_asyncAnimFrame != m_animFrame);

        // Compute desired async capture dimensions taking BOTH current FBO size
        // AND user zoom into account so zooming in or enlarging the docker gets
        // crisp, anti-aliased detail instead of upscaling a tiny thumbnail.
        const float zoomFactor = std::max(1.0f, m_userZoom);
        const int desiredAsyncW = qMin(aligned.width(),
                                       qBound(64, int(std::ceil(fboW * zoomFactor * 2.0f)), 3072));
        const int desiredAsyncH = qMin(aligned.height(),
                                       qBound(64, int(std::ceil(fboH * zoomFactor * 2.0f)), 3072));
        const QSize expectedAsyncSz =
            (aligned.width() > desiredAsyncW || aligned.height() > desiredAsyncH)
                ? aligned.size().scaled(desiredAsyncW, desiredAsyncH, Qt::KeepAspectRatio)
                : aligned.size();
        const bool asyncUnderRes =
            !m_asyncImage.isNull()
            && !m_animPlaying
            && (m_asyncImage.width() + 12 < expectedAsyncSz.width()
                || m_asyncImage.height() + 12 < expectedAsyncSz.height());

        if (m_asyncSourceDirty || m_asyncImage.isNull() || frameStale) {
            // Dispatch heavy CPU capture/compositing to low-priority worker thread
            // and immediately show our cached output with zero stall.
            if (m_animPlaying) {
                dispatchAnimFrameJob(m_animFrame, viewRect, aligned, effectiveMirror,
                                     desiredAsyncW, desiredAsyncH);
            } else {
                dispatchSoftProofJob(viewRect, aligned, effectiveMirror,
                                     desiredAsyncW, desiredAsyncH);
            }
            blitCachedOutput(vpW, vpH);
            return;
        }
        // If zoomed in or resized larger than our current async snapshot, keep
        // rendering smoothly with the existing mipmapped texture while refining
        // resolution in the background once interaction settles!
        const bool refineAlreadyInFlight = (m_inFlightGen == m_sourceGen)
                                           && (m_inFlightTargetW >= desiredAsyncW)
                                           && (m_inFlightTargetH >= desiredAsyncH);
        if (asyncUnderRes && !refineAlreadyInFlight && !isPreviewInteracting() && !m_refineTimer.isActive()) {
            ++m_sourceGen;
            dispatchSoftProofJob(viewRect, aligned, effectiveMirror,
                                 desiredAsyncW, desiredAsyncH);
        }
        if (!baseValid) {
            const QMatrix4x4 asyncMvp = buildViewMvp(m_asyncViewRect, effectiveMirror, cellLogicalW, cellLogicalH);
            uploadAsyncImageToBaseFbo(m_asyncImage, asyncMvp, m_asyncAligned, fboW, fboH);
        }
    } else if (!baseValid) {
        // Fast zero-copy path: gather shared KisTextureTiles -> m_baseFbo (with adaptive AA!)
        renderTilesToBaseFbo(viewRect, viewMvp, fboW, fboH);
    }

    if (!baseValid) {
        // Generate hardware mipmaps on m_baseFbo so composite split-panes
        // (4-split, 3x3 ladder, ChannelsRGB, etc.) trilinearly filter cleanly
        // at their true sub-viewport dimensions!
        if (effectiveAA && m_baseFbo && m_baseFbo->isValid()) {
            glActiveTexture(GL_TEXTURE0);
            glBindSampler(0, 0);
            glBindTexture(GL_TEXTURE_2D, m_baseFbo->texture());
            glGenerateMipmap(GL_TEXTURE_2D);
            glBindTexture(GL_TEXTURE_2D, 0);
        }
        m_baseDirty = false;
        m_cachedBaseW = fboW;
        m_cachedBaseH = fboH;
        m_cachedBaseAA = effectiveAA;
        m_cachedBaseAsync = needAsyncSource;
        m_cachedMirror = effectiveMirror;
        m_cachedViewRect = viewRect;
        m_cachedZoom = m_userZoom;
        m_cachedRotationDeg = m_userRotationDeg;
        m_cachedPan = m_userPan;
        m_waveletDirty = true;
        m_histogramDirty = true;
    }

    // Optional wavelet passes on GPU — reused across filter/greyscale/pane switches!
    if (filterNeedsWavelet()) {
        const bool wavValid = !m_waveletDirty
                              && m_wavFbo[0] && m_wavFbo[0]->isValid()
                              && m_wavFbo[3] && m_wavFbo[3]->isValid()
                              && m_cachedWavW == fboW
                              && m_cachedWavH == fboH
                              && std::abs(m_cachedWavScale - m_waveletBlurScale) < 1e-4f;
        if (!wavValid) {
            runWaveletPasses(fboW, fboH);
            if (effectiveAA) {
                glActiveTexture(GL_TEXTURE0);
                glBindSampler(0, 0);
                for (int i = 0; i < 4; ++i) {
                    if (m_wavFbo[i] && m_wavFbo[i]->isValid()) {
                        glBindTexture(GL_TEXTURE_2D, m_wavFbo[i]->texture());
                        glGenerateMipmap(GL_TEXTURE_2D);
                    }
                }
                glBindTexture(GL_TEXTURE_2D, 0);
            }
            m_waveletDirty = false;
            m_cachedWavW = fboW;
            m_cachedWavH = fboH;
            m_cachedWavScale = m_waveletBlurScale;
        }
    }

    // Optional non-blocking async PBO histogram (skip while actively dragging or if base unchanged)
    if (m_histogramEnabled && m_histogramDirty && !isPreviewInteracting()) {
        startAsyncHistogramReadback();
        m_histogramDirty = false;
    }

    // Pass 2: render filtered output into m_cachedOutputFbo, then blit to screen
    ensureFbo(m_cachedOutputFbo, vpW, vpH);
    m_cachedOutputFbo->bind();
    glViewport(0, 0, vpW, vpH);
    glClearColor(0.14f, 0.14f, 0.14f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_BLEND);

    m_filterProgram->bind();
    m_filterProgram->setUniformValue("uBase", 0);
    m_filterProgram->setUniformValue("uWav0", 1);
    m_filterProgram->setUniformValue("uWav1", 2);
    m_filterProgram->setUniformValue("uWav2", 3);
    m_filterProgram->setUniformValue("uWav3", 4);
    m_filterProgram->setUniformValue("uGreyscale", m_greyscale ? 1 : 0);
    m_filterProgram->setUniformValue("uViewportSize", QVector2D(float(cellW), float(cellH)));
    m_filterProgram->setUniformValue("uBlurScale", m_waveletBlurScale);

    const GLenum minFilter = effectiveAA ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR;
    auto bindTex2D = [&](GLenum unit, GLuint texId) {
        glActiveTexture(unit);
        glBindSampler(unit - GL_TEXTURE0, 0);
        glBindTexture(GL_TEXTURE_2D, texId);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, minFilter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    };

    // Always bind valid textures to all 5 sampler units so the driver never sees
    // an unbound sampler on m_filterProgram.
    bindTex2D(GL_TEXTURE0, m_baseFbo->texture());
    for (int i = 0; i < 4; ++i) {
        const GLuint tex = (filterNeedsWavelet() && m_wavFbo[i] && m_wavFbo[i]->isValid())
                               ? m_wavFbo[i]->texture()
                               : m_baseFbo->texture();
        bindTex2D(GL_TEXTURE1 + i, tex);
    }

    const QRectF quadViewRect = needAsyncSource ? m_asyncViewRect : viewRect;
    const QMatrix4x4 quadMvp = needAsyncSource
                                   ? buildViewMvp(m_asyncViewRect, effectiveMirror, cellLogicalW, cellLogicalH)
                                   : viewMvp;

    m_vao.bind();
    if (multiPane) {
        int idx = 0;
        for (int r = 0; r < gridRows; ++r) {
            for (int c = 0; c < gridCols; ++c, ++idx) {
                const int cx = gridX + c * (cellW + cellGap);
                const int cy = gridY + (gridRows - 1 - r) * (cellH + cellGap);
                const GpuPreviewFilter pf = paneFilter(idx);
                glViewport(cx, cy, cellW, cellH);
                m_filterProgram->setUniformValue("uMode", int(pf));
                if (isCompositeFilter(pf)) {
                    drawQuad(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
                } else {
                    drawTransformedViewQuad(quadMvp, quadViewRect);
                }
            }
        }
    } else if (twoSplitSingle) {
        const GpuPreviewFilter panes[2] = {
            GpuPreviewFilter::HsvSInv,
            GpuPreviewFilter::Normal,
        };
        int idx = 0;
        for (int r = 0; r < twoSplitRows; ++r) {
            for (int c = 0; c < twoSplitCols; ++c, ++idx) {
                const int cx = gridX + c * (cellW + cellGap);
                const int cy = gridY + (twoSplitRows - 1 - r) * (cellH + cellGap);
                glViewport(cx, cy, cellW, cellH);
                m_filterProgram->setUniformValue("uMode", int(panes[idx]));
                drawTransformedViewQuad(quadMvp, quadViewRect);
            }
        }
    } else if (m_filter == GpuPreviewFilter::FourSplit || m_filter == GpuPreviewFilter::FourSplitAlt) {
        const bool alt = (m_filter == GpuPreviewFilter::FourSplitAlt);
        const int halfW = qMax(1, cellW / 2);
        const int halfH = qMax(1, cellH / 2);
        const int rightW = qMax(1, cellW - halfW);
        const int topH = qMax(1, cellH - halfH);
        const int modes[4] = {
            int(GpuPreviewFilter::LabL),
            int(alt ? GpuPreviewFilter::HsvSInv : GpuPreviewFilter::HsvS),
            alt ? int(GpuPreviewFilter::Normal) : 999,
            int(GpuPreviewFilter::HsvHColor),
        };
        glViewport(0, halfH, halfW, topH);
        m_filterProgram->setUniformValue("uMode", modes[0]);
        drawTransformedViewQuad(quadMvp, quadViewRect);

        glViewport(halfW, halfH, rightW, topH);
        m_filterProgram->setUniformValue("uMode", modes[1]);
        drawTransformedViewQuad(quadMvp, quadViewRect);

        glViewport(0, 0, halfW, halfH);
        m_filterProgram->setUniformValue("uMode", modes[2]);
        drawTransformedViewQuad(quadMvp, quadViewRect);

        glViewport(halfW, 0, rightW, halfH);
        m_filterProgram->setUniformValue("uMode", modes[3]);
        drawTransformedViewQuad(quadMvp, quadViewRect);
    } else if (m_filter == GpuPreviewFilter::DistanceLadder) {
        const int halfW = qMax(1, cellW / 2);
        const int halfH = qMax(1, cellH / 2);
        const int rightW = qMax(1, cellW - halfW);
        const int topH = qMax(1, cellH - halfH);

        m_filterProgram->setUniformValue("uMode", 0);
        glViewport(0, halfH, halfW, topH);
        bindTex2D(GL_TEXTURE0, m_baseFbo->texture());
        drawTransformedViewQuad(quadMvp, quadViewRect);

        glViewport(halfW, halfH, rightW, topH);
        bindTex2D(GL_TEXTURE0, m_wavFbo[0]->texture());
        drawTransformedViewQuad(quadMvp, quadViewRect);

        glViewport(0, 0, halfW, halfH);
        bindTex2D(GL_TEXTURE0, m_wavFbo[1]->texture());
        drawTransformedViewQuad(quadMvp, quadViewRect);

        glViewport(halfW, 0, rightW, halfH);
        bindTex2D(GL_TEXTURE0, m_wavFbo[3]->texture());
        drawTransformedViewQuad(quadMvp, quadViewRect);
    } else if (m_filter == GpuPreviewFilter::DetailBands) {
        const int halfW = qMax(1, cellW / 2);
        const int halfH = qMax(1, cellH / 2);
        const int rightW = qMax(1, cellW - halfW);
        const int topH = qMax(1, cellH - halfH);

        glViewport(0, halfH, halfW, topH);
        m_filterProgram->setUniformValue("uMode", int(GpuPreviewFilter::SquintBase));
        drawTransformedViewQuad(quadMvp, quadViewRect);

        glViewport(halfW, halfH, rightW, topH);
        m_filterProgram->setUniformValue("uMode", int(GpuPreviewFilter::DetailBandCoarse));
        drawTransformedViewQuad(quadMvp, quadViewRect);

        glViewport(0, 0, halfW, halfH);
        m_filterProgram->setUniformValue("uMode", int(GpuPreviewFilter::DetailBandMid));
        drawTransformedViewQuad(quadMvp, quadViewRect);

        glViewport(halfW, 0, rightW, halfH);
        m_filterProgram->setUniformValue("uMode", int(GpuPreviewFilter::DetailBandFine));
        drawTransformedViewQuad(quadMvp, quadViewRect);
    } else if (m_filter == GpuPreviewFilter::ChannelsRGB) {
        const int w0 = qMax(1, cellW / 3);
        const int w1 = qMax(1, cellW / 3);
        const int w2 = qMax(1, cellW - w0 - w1);
        glViewport(0, 0, w0, cellH);
        m_filterProgram->setUniformValue("uMode", 996);
        drawTransformedViewQuad(quadMvp, quadViewRect);
        glViewport(w0, 0, w1, cellH);
        m_filterProgram->setUniformValue("uMode", 997);
        drawTransformedViewQuad(quadMvp, quadViewRect);
        glViewport(w0 + w1, 0, w2, cellH);
        m_filterProgram->setUniformValue("uMode", 998);
        drawTransformedViewQuad(quadMvp, quadViewRect);
    } else if (m_filter == GpuPreviewFilter::WaveletSheet) {
        // Draw each of the 4 wavelet rungs into its own quadrant
        // (TL=base/wav3, TR=coarse/wav2, BL=mid/wav1, BR=fine/wav0)
        const int halfW = qMax(1, cellW / 2);
        const int halfH = qMax(1, cellH / 2);
        const int rightW = qMax(1, cellW - halfW);
        const int topH = qMax(1, cellH - halfH);

        m_filterProgram->setUniformValue("uMode", 0);
        glViewport(0, halfH, halfW, topH);
        bindTex2D(GL_TEXTURE0, m_wavFbo[3]->texture());
        drawTransformedViewQuad(quadMvp, quadViewRect);

        glViewport(halfW, halfH, rightW, topH);
        bindTex2D(GL_TEXTURE0, m_wavFbo[2]->texture());
        drawTransformedViewQuad(quadMvp, quadViewRect);

        glViewport(0, 0, halfW, halfH);
        bindTex2D(GL_TEXTURE0, m_wavFbo[1]->texture());
        drawTransformedViewQuad(quadMvp, quadViewRect);

        glViewport(halfW, 0, rightW, halfH);
        bindTex2D(GL_TEXTURE0, m_wavFbo[0]->texture());
        drawTransformedViewQuad(quadMvp, quadViewRect);
    } else if (m_filter == GpuPreviewFilter::FourSplitAltLadder) {
        // 3x3 contact sheet:
        // Row 0 (top):    Lab(L) [1], 1-Sat [2], Normal [0]   (from sharp m_baseFbo)
        // Row 1 (mid):    HSV(H) [7], wav3  [0], wav2   [0]
        // Row 2 (bottom): wav1   [0], wav0  [0], dark grey
        const int colW[3] = {
            qMax(1, cellW / 3),
            qMax(1, cellW / 3),
            qMax(1, cellW - 2 * (cellW / 3))
        };
        const int colX[3] = { 0, colW[0], colW[0] + colW[1] };
        const int rowH[3] = {
            qMax(1, cellH - 2 * (cellH / 3)), // top row
            qMax(1, cellH / 3),               // mid row
            qMax(1, cellH / 3)                // bottom row
        };
        const int rowY[3] = {
            rowH[2] + rowH[1], // top row (GL y=0 is bottom)
            rowH[2],           // mid row
            0                  // bottom row
        };
        const int splitModes[4] = {
            int(GpuPreviewFilter::LabL),
            int(GpuPreviewFilter::HsvSInv),
            int(GpuPreviewFilter::Normal),
            int(GpuPreviewFilter::HsvHColor),
        };
        bindTex2D(GL_TEXTURE0, m_baseFbo->texture());
        for (int idx = 0; idx < 4; ++idx) {
            const int r = idx / 3;
            const int c = idx % 3;
            glViewport(colX[c], rowY[r], colW[c], rowH[r]);
            m_filterProgram->setUniformValue("uMode", splitModes[idx]);
            drawTransformedViewQuad(quadMvp, quadViewRect);
        }
        m_filterProgram->setUniformValue("uMode", 0);
        for (int k = 0; k < 4; ++k) {
            const int idx = 4 + k;
            const int r = idx / 3;
            const int c = idx % 3;
            glViewport(colX[c], rowY[r], colW[c], rowH[r]);
            bindTex2D(GL_TEXTURE0, m_wavFbo[3 - k]->texture());
            drawTransformedViewQuad(quadMvp, quadViewRect);
        }
    } else if (m_filter >= GpuPreviewFilter::WaveletBase && m_filter <= GpuPreviewFilter::WaveletFine) {
        const int wavIdx = std::clamp(3 - (int(m_filter) - int(GpuPreviewFilter::WaveletBase)), 0, 3);
        glViewport(0, 0, cellW, cellH);
        m_filterProgram->setUniformValue("uMode", 0);
        bindTex2D(GL_TEXTURE0, m_wavFbo[wavIdx]->texture());
        drawTransformedViewQuad(quadMvp, quadViewRect);
    } else {
        glViewport(0, 0, cellW, cellH);
        m_filterProgram->setUniformValue("uMode", int(m_filter));
        drawTransformedViewQuad(quadMvp, quadViewRect);
    }
    m_vao.release();

    for (int i = 4; i >= 0; --i) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, 0);
    }
    m_filterProgram->release();
    m_cachedOutputFbo->release();

    // Final-dimension FXAA on m_cachedOutputFbo: anti-aliases rotated canvas
    // border edges, zoomed/rotated diagonal strokes, split-pane sub-viewports,
    // Distance 1..4 scaling, and filter-created edges at exact output vpW x vpH!
    if (effectiveAA) {
        runAntiAliasPass(m_cachedOutputFbo, vpW, vpH);
    }

    m_contentDirty = false;
    blitCachedOutput(vpW, vpH);
}
