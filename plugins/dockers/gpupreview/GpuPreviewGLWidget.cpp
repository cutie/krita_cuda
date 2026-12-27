/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "GpuPreviewGLWidget.h"

#include <QApplication>
#include <QCoreApplication>
#include <QDebug>
#include <QMatrix4x4>
#include <QMouseEvent>
#include <QOpenGLContext>
#include <QThread>
#include <QtMath>
#include <algorithm>
#include <cmath>
#include <cstring>

#include <KoCanvasController.h>
#include <KoColor.h>
#include <KoCompositeOpRegistry.h>
#include <KisDocument.h>
#include <KisGpuMergeHook.h>
#include <KisView.h>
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
out vec4 fragColor;
void main() {
    fragColor = texture(uTex, vTex);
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

// G'MIC `kuwahara 4` port: 4-quadrant min-variance edge-preserving filter (size=4 -> 3x3 quadrants, R=2)
vec3 evalKuwahara4(vec2 uv) {
    vec2 px = 1.0 / max(uViewportSize, vec2(1.0));
    const int R = 2;
    const float N = float((R + 1) * (R + 1));
    vec3 bestMean = texture(uBase, uv).rgb;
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
                vec3 c = texture(uBase, clamp(uv + vec2(float(dx), float(dy)) * px, vec2(0.0), vec2(1.0))).rgb;
                sum += c;
                sum2 += c * c;
            }
        }
        vec3 mean = sum / N;
        vec3 var3 = max(sum2 / N - mean * mean, vec3(0.0));
        float v = var3.r + var3.g + var3.b;
        if (v < bestVar) {
            bestVar = v;
            bestMean = mean;
        }
    }
    return overChecker(vec4(bestMean, texture(uBase, uv).a));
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
    // Unsharp mask on smoothed image (sharpening=200 -> moderate local edge crispness)
    vec3 sharp = clamp(sm.rgb + (sm.rgb - coarse) * 1.0, 0.0, 1.0);
    // 7-level quantization (matching quantization=7, thickness=0, color=0)
    const float levels = 7.0;
    vec3 quant = floor(sharp * levels + 0.5) / levels;
    return overChecker(vec4(clamp(quant, 0.0, 1.0), sm.a));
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
    { GpuPreviewFilter::Kuwahara4,          "Kuwahara 4" },
    { GpuPreviewFilter::Posterize,          "Posterize" },
    { GpuPreviewFilter::LocalContrastLce,   "Local contrast [LCE]" },
    { GpuPreviewFilter::CartoonMid,         "Cartoon (mid)" },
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

} // namespace

// ---------------------------------------------------------------------------
// GpuPreviewWorker (dedicated low-priority background thread)
// ---------------------------------------------------------------------------

GpuPreviewWorker::GpuPreviewWorker(QObject *parent)
    : QObject(parent)
{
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

    QImage qimg;
    bool aborted = false;
    if (img->root() && hasVisibleIgnoredNode(img->root())) {
        KisPaintDeviceSP composite = new KisPaintDevice(img->colorSpace());
        composite->setDefaultPixel(img->defaultProjectionColor());
        compositeNodeWorker(img->root(), composite, aligned, /*time=*/-1);
        aborted = KisGpuMergeHook::isGpuStrokeActive();
        if (!aborted) {
            qimg = composite->convertToQImage(
                profile,
                aligned.x(), aligned.y(),
                aligned.width(), aligned.height(),
                static_cast<KoColorConversionTransformation::Intent>(intent),
                static_cast<KoColorConversionTransformation::ConversionFlags>(conversionFlags));
        }
    } else {
        qimg = img->projection()->convertToQImage(
            profile,
            aligned.x(), aligned.y(),
            aligned.width(), aligned.height(),
            static_cast<KoColorConversionTransformation::Intent>(intent),
            static_cast<KoColorConversionTransformation::ConversionFlags>(conversionFlags));
    }
    img->unlock();

    if (aborted || KisGpuMergeHook::isGpuStrokeActive()) {
        Q_EMIT jobDeferred(widgetId, generation);
        return;
    }
    if (qimg.isNull()) return;

    // Downscale on the worker thread so the GL upload is tiny (~300px, <0.05ms).
    const int maxW = qMax(64, targetW * 2);
    const int maxH = qMax(64, targetH * 2);
    if (qimg.width() > maxW || qimg.height() > maxH) {
        qimg = qimg.scaled(maxW, maxH, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }
    if (qimg.format() != QImage::Format_ARGB32 && qimg.format() != QImage::Format_RGB32) {
        qimg = qimg.convertToFormat(QImage::Format_ARGB32);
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
    const bool aborted = KisGpuMergeHook::isGpuStrokeActive();
    QImage qimg;
    if (!aborted) {
        qimg = composite->convertToQImage(
            profile,
            aligned.x(), aligned.y(),
            aligned.width(), aligned.height(),
            static_cast<KoColorConversionTransformation::Intent>(intent),
            static_cast<KoColorConversionTransformation::ConversionFlags>(conversionFlags));
    }
    img->unlock();

    if (aborted || KisGpuMergeHook::isGpuStrokeActive()) {
        Q_EMIT jobDeferred(widgetId, generation);
        return;
    }
    if (qimg.isNull()) return;

    const int maxW = qMax(64, targetW * 2);
    const int maxH = qMax(64, targetH * 2);
    if (qimg.width() > maxW || qimg.height() > maxH) {
        qimg = qimg.scaled(maxW, maxH, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }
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
    // POSTPONE ensures zero preview updates fire while the user is actively
    // painting; stagger across slots 1..3 so multiple previews never pile up.
    , m_updateCompressor(140 + (qMax(1, slot) - 1) * 35, KisSignalCompressor::POSTPONE)
    , m_viewChangeCompressor(150 + (qMax(1, slot) - 1) * 35, KisSignalCompressor::POSTPONE)
{
    setMinimumSize(80, 80);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    setContextMenuPolicy(Qt::PreventContextMenu);

    m_busyDeferTimer.setSingleShot(true);
    m_busyDeferTimer.setInterval(65);
    connect(&m_busyDeferTimer, &QTimer::timeout,
            this, &GpuPreviewGLWidget::slotBusyRetry);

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
}

GpuPreviewGLWidget::~GpuPreviewGLWidget()
{
    m_animTimer.stop();
    m_busyDeferTimer.stop();
    m_histPollTimer.stop();
    if (m_glInitialized && context()) {
        makeCurrent();
        m_baseFbo.reset();
        m_cachedOutputFbo.reset();
        m_wavSrcFbo.reset();
        m_wavTmpFbo.reset();
        for (auto &fbo : m_wavFbo) {
            fbo.reset();
        }
        m_histFbo.reset();
        m_tileProgram.reset();
        m_filterProgram.reset();
        m_waveletProgram.reset();
        if (m_tileSampler != 0) {
            glDeleteSamplers(1, &m_tileSampler);
            m_tileSampler = 0;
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

bool GpuPreviewGLWidget::isCanvasBusy() const
{
    if (KisGpuMergeHook::isGpuStrokeActive()) {
        return true;
    }
    if (QApplication::mouseButtons() != Qt::NoButton) {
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

void GpuPreviewGLWidget::markDirtyAndSchedule(bool asyncSourceDirty)
{
    m_contentDirty = true;
    if (asyncSourceDirty) {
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
    m_inFlightGen = 0;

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
    if (filterNeedsWavelet()) {
        markDirtyAndSchedule(/*asyncSourceDirty=*/false);
    }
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

void GpuPreviewGLWidget::setFlipOverride(bool flip)
{
    if (m_flipOverride == flip) return;
    m_flipOverride = flip;
    Q_EMIT flipChanged(m_flipOverride);
    markDirtyAndSchedule(/*asyncSourceDirty=*/false);
}

void GpuPreviewGLWidget::toggleFlipOverride()
{
    setFlipOverride(!m_flipOverride);
}

void GpuPreviewGLWidget::setRotationSteps(int steps)
{
    steps = ((steps % 4) + 4) % 4;
    if (m_rotationSteps == steps) return;
    m_rotationSteps = steps;
    Q_EMIT rotationChanged(m_rotationSteps);
    markDirtyAndSchedule(/*asyncSourceDirty=*/false);
}

void GpuPreviewGLWidget::rotateClockwise()
{
    setRotationSteps(m_rotationSteps + 1);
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
    requestRefresh();
}

void GpuPreviewGLWidget::requestRefresh()
{
    markDirtyAndSchedule(/*asyncSourceDirty=*/true);
}

void GpuPreviewGLWidget::slotImageUpdated(const QRect &/*rc*/)
{
    // Never touch GL or trigger repaints directly on image updates: postpone
    // until drawing stops so the main canvas thread keeps 100% priority.
    if (isVisible()) {
        m_contentDirty = true;
        m_asyncSourceDirty = true;
        ++m_sourceGen;
        m_updateCompressor.start();
    }
}

void GpuPreviewGLWidget::slotNodeChanged()
{
    if (isVisible()) {
        m_contentDirty = true;
        m_asyncSourceDirty = true;
        ++m_sourceGen;
        m_updateCompressor.start();
    }
}

void GpuPreviewGLWidget::slotCanvasStateChanged()
{
    if (isVisible() && !m_locked) {
        m_contentDirty = true;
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
    update();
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
    update();
}

void GpuPreviewGLWidget::showEvent(QShowEvent *event)
{
    QOpenGLWidget::showEvent(event);
    updatePlayableState();
    requestRefresh();
}

void GpuPreviewGLWidget::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::RightButton) {
        toggleLock();
        event->accept();
        return;
    }
    if (event->button() == Qt::MiddleButton) {
        rotateClockwise();
        event->accept();
        return;
    }
    if (event->button() == Qt::LeftButton) {
        if (canPlayAnimation() || m_animPlaying) {
            toggleAnimationPlayback();
        } else {
            requestRefresh();
        }
        event->accept();
        return;
    }
    QOpenGLWidget::mousePressEvent(event);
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
    m_asyncImage = std::move(image);
    m_asyncViewRect = viewRect;
    m_asyncAligned = aligned;
    m_asyncMirrored = mirrored;
    m_asyncAnimFrame = -1;
    m_asyncSourceDirty = false;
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
    m_asyncSourceDirty = false;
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

void GpuPreviewGLWidget::uploadAsyncImageToBaseFbo(const QImage &qimg, const QRectF &viewRect,
                                                   const QRect &aligned, bool mirrored,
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
    }

    QMatrix4x4 ortho;
    ortho.ortho(float(viewRect.left()), float(viewRect.right()),
                float(viewRect.bottom()), float(viewRect.top()),
                -1.0f, 1.0f);
    QMatrix4x4 post;
    if (m_rotationSteps != 0) {
        post.rotate(-90.0f * m_rotationSteps, 0.0f, 0.0f, 1.0f);
    }
    if (mirrored) {
        post.scale(-1.0f, 1.0f, 1.0f);
    }
    const QMatrix4x4 mvp = post * ortho;

    m_tileProgram->bind();
    m_tileProgram->setUniformValue("uMvp", mvp);
    m_tileProgram->setUniformValue("uTex", 0);

    glActiveTexture(GL_TEXTURE0);
    glBindSampler(0, m_tileSampler);
    glBindTexture(GL_TEXTURE_2D, m_animTex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, qimg.width(), qimg.height(), 0,
                 GL_BGRA, GL_UNSIGNED_BYTE, qimg.constBits());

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

void GpuPreviewGLWidget::renderTilesToBaseFbo(const QRectF &viewRect, bool mirrored,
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

    // Build MVP: image coords -> [-1,1] NDC, then mirror, then 90-degree rotation
    QMatrix4x4 ortho;
    ortho.ortho(float(viewRect.left()), float(viewRect.right()),
                float(viewRect.bottom()), float(viewRect.top()),
                -1.0f, 1.0f);

    QMatrix4x4 post;
    if (m_rotationSteps != 0) {
        post.rotate(-90.0f * m_rotationSteps, 0.0f, 0.0f, 1.0f);
    }
    if (mirrored) {
        post.scale(-1.0f, 1.0f, 1.0f);
    }
    const QMatrix4x4 mvp = post * ortho;

    m_tileProgram->bind();
    m_tileProgram->setUniformValue("uMvp", mvp);
    m_tileProgram->setUniformValue("uTex", 0);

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

    // Fit viewRect (accounting for 90-degree rotation) into viewport keeping aspect ratio
    const bool swapsAxes = (m_rotationSteps % 2) == 1;
    const double srcW = swapsAxes ? viewRect.height() : viewRect.width();
    const double srcH = swapsAxes ? viewRect.width()  : viewRect.height();

    int gridCols = 1, gridRows = 1;
    gridDimensions(m_gridLayout, gridCols, gridRows);
    const bool multiPane = (gridCols > 1 || gridRows > 1);
    const bool twoSplitSingle = (!multiPane && m_filter == GpuPreviewFilter::TwoSplitAlt);
    int twoSplitCols = 1, twoSplitRows = 1;
    if (twoSplitSingle) {
        const int gap = qMax(2, int(std::round(2.0 * dpr)));
        const double scaleH = std::min(double(qMax(1, vpW - gap)) / (2.0 * srcW), double(vpH) / srcH);
        const double scaleV = std::min(double(vpW) / srcW, double(qMax(1, vpH - gap)) / (2.0 * srcH));
        if (scaleH >= scaleV) {
            twoSplitCols = 2; twoSplitRows = 1;
        } else {
            twoSplitCols = 1; twoSplitRows = 2;
        }
    }
    const bool tiledLayout = multiPane || twoSplitSingle;
    const int layoutCols = multiPane ? gridCols : twoSplitCols;
    const int layoutRows = multiPane ? gridRows : twoSplitRows;
    const int cellGap = tiledLayout ? qMax(2, int(std::round(2.0 * dpr))) : 0;

    int drawW = 1, drawH = 1, drawX = 0, drawY = 0;
    int fboW = 1, fboH = 1;
    if (tiledLayout) {
        const int availW = qMax(1, vpW - cellGap * (layoutCols - 1));
        const int availH = qMax(1, vpH - cellGap * (layoutRows - 1));
        const double cellBoxW = double(availW) / layoutCols;
        const double cellBoxH = double(availH) / layoutRows;
        const double scale = std::min(cellBoxW / srcW, cellBoxH / srcH);
        drawW = qMax(1, int(std::round(srcW * scale)));
        drawH = qMax(1, int(std::round(srcH * scale)));
        const int totalW = layoutCols * drawW + cellGap * (layoutCols - 1);
        const int totalH = layoutRows * drawH + cellGap * (layoutRows - 1);
        drawX = (vpW - totalW) / 2;
        drawY = (vpH - totalH) / 2;
        fboW = drawW;
        fboH = drawH;
    } else {
        const double scale = std::min(double(vpW) / srcW, double(vpH) / srcH);
        drawW = qMax(1, int(std::round(srcW * scale)));
        drawH = qMax(1, int(std::round(srcH * scale)));
        drawX = (vpW - drawW) / 2;
        drawY = (vpH - drawH) / 2;
        const float distScale = distanceScaleForFilter();
        fboW = qMax(1, int(std::round(drawW * distScale)));
        fboH = qMax(1, int(std::round(drawH * distScale)));
    }

    auto *glCanvas = dynamic_cast<KisOpenGLCanvas2 *>(m_canvas->canvasWidget());
    KisOpenGLImageTexturesSP textures = glCanvas ? glCanvas->openGLImageTextures() : KisOpenGLImageTexturesSP();
    const bool hasIgnoredLayers = hasVisibleIgnoredNode(m_canvas->image()->root());
    const bool needSoftProofWorker = (!m_animPlaying && textures && textures->softProofingActive());
    const bool needAsyncSource = m_animPlaying || needSoftProofWorker || hasIgnoredLayers;

    if (needAsyncSource) {
        const QRect imgBounds = m_canvas->image()->bounds();
        const QRect aligned = viewRect.toAlignedRect().intersected(imgBounds);
        const bool frameStale = m_animPlaying && (m_asyncAnimFrame != m_animFrame);
        if (m_asyncSourceDirty || m_asyncImage.isNull() || frameStale) {
            // Dispatch heavy CPU capture/compositing to low-priority worker thread
            // and immediately show our cached output with zero stall.
            if (m_animPlaying) {
                dispatchAnimFrameJob(m_animFrame, viewRect, aligned, effectiveMirror, fboW, fboH);
            } else {
                dispatchSoftProofJob(viewRect, aligned, effectiveMirror, fboW, fboH);
            }
            blitCachedOutput(vpW, vpH);
            return;
        }
        uploadAsyncImageToBaseFbo(m_asyncImage, m_asyncViewRect, m_asyncAligned,
                                  effectiveMirror, fboW, fboH);
    } else {
        // Fast zero-copy path: gather shared KisTextureTiles -> m_baseFbo (only when idle!)
        renderTilesToBaseFbo(viewRect, effectiveMirror, fboW, fboH);
    }

    // Optional wavelet passes on GPU (only when idle!)
    if (filterNeedsWavelet()) {
        runWaveletPasses(fboW, fboH);
    }

    // Optional non-blocking async PBO histogram (CPU binning runs on worker thread)
    if (m_histogramEnabled) {
        startAsyncHistogramReadback();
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

    const GLuint targetFboHandle = m_cachedOutputFbo->handle();
    auto blitFboToDefault = [&](QOpenGLFramebufferObject *src, int dstX, int dstY, int dstW, int dstH) {
        if (!src || !src->isValid()) return;
        glBindFramebuffer(GL_READ_FRAMEBUFFER, src->handle());
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, targetFboHandle);
        glBlitFramebuffer(0, 0, src->width(), src->height(),
                          dstX, dstY, dstX + dstW, dstY + dstH,
                          GL_COLOR_BUFFER_BIT, GL_LINEAR);
        glBindFramebuffer(GL_FRAMEBUFFER, targetFboHandle);
    };

    m_filterProgram->bind();
    m_filterProgram->setUniformValue("uBase", 0);
    m_filterProgram->setUniformValue("uWav0", 1);
    m_filterProgram->setUniformValue("uWav1", 2);
    m_filterProgram->setUniformValue("uWav2", 3);
    m_filterProgram->setUniformValue("uWav3", 4);
    m_filterProgram->setUniformValue("uGreyscale", m_greyscale ? 1 : 0);
    m_filterProgram->setUniformValue("uViewportSize", QVector2D(float(drawW), float(drawH)));

    auto bindTex2D = [&](GLenum unit, GLuint texId) {
        glActiveTexture(unit);
        glBindSampler(unit - GL_TEXTURE0, 0);
        glBindTexture(GL_TEXTURE_2D, texId);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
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

    m_vao.bind();
    if (multiPane) {
        int idx = 0;
        for (int r = 0; r < gridRows; ++r) {
            for (int c = 0; c < gridCols; ++c, ++idx) {
                const int cx = drawX + c * (drawW + cellGap);
                const int cy = drawY + (gridRows - 1 - r) * (drawH + cellGap);
                const GpuPreviewFilter pf = paneFilter(idx);
                glViewport(cx, cy, drawW, drawH);
                m_filterProgram->setUniformValue("uMode", int(pf));
                drawQuad(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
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
                const int cx = drawX + c * (drawW + cellGap);
                const int cy = drawY + (twoSplitRows - 1 - r) * (drawH + cellGap);
                glViewport(cx, cy, drawW, drawH);
                m_filterProgram->setUniformValue("uMode", int(panes[idx]));
                drawQuad(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
            }
        }
    } else if (m_filter == GpuPreviewFilter::WaveletSheet) {
        // Draw each of the 4 wavelet rungs into its own quadrant
        // (TL=base/wav3, TR=coarse/wav2, BL=mid/wav1, BR=fine/wav0)
        const int halfW = qMax(1, drawW / 2);
        const int halfH = qMax(1, drawH / 2);
        const int rightW = qMax(1, drawW - halfW);
        const int topH = qMax(1, drawH - halfH);

        if (!m_greyscale) {
            m_vao.release();
            m_filterProgram->release();
            blitFboToDefault(m_wavFbo[3].get(), drawX,         drawY + halfH, halfW,  topH);
            blitFboToDefault(m_wavFbo[2].get(), drawX + halfW, drawY + halfH, rightW, topH);
            blitFboToDefault(m_wavFbo[1].get(), drawX,         drawY,         halfW,  halfH);
            blitFboToDefault(m_wavFbo[0].get(), drawX + halfW, drawY,         rightW, halfH);
            m_filterProgram->bind();
            m_vao.bind();
        } else {
            m_filterProgram->setUniformValue("uMode", 0);
            glViewport(drawX, drawY + halfH, halfW, topH);
            bindTex2D(GL_TEXTURE0, m_wavFbo[3]->texture());
            drawQuad(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);

            glViewport(drawX + halfW, drawY + halfH, rightW, topH);
            bindTex2D(GL_TEXTURE0, m_wavFbo[2]->texture());
            drawQuad(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);

            glViewport(drawX, drawY, halfW, halfH);
            bindTex2D(GL_TEXTURE0, m_wavFbo[1]->texture());
            drawQuad(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);

            glViewport(drawX + halfW, drawY, rightW, halfH);
            bindTex2D(GL_TEXTURE0, m_wavFbo[0]->texture());
            drawQuad(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
        }
    } else if (m_filter == GpuPreviewFilter::FourSplitAltLadder) {
        // 3x3 contact sheet:
        // Row 0 (top):    Lab(L) [1], 1-Sat [2], Normal [0]   (from sharp m_baseFbo)
        // Row 1 (mid):    HSV(H) [7], wav3  [0], wav2   [0]
        // Row 2 (bottom): wav1   [0], wav0  [0], dark grey
        const int colW[3] = {
            qMax(1, drawW / 3),
            qMax(1, drawW / 3),
            qMax(1, drawW - 2 * (drawW / 3))
        };
        const int colX[3] = { drawX, drawX + colW[0], drawX + colW[0] + colW[1] };
        const int rowH[3] = {
            qMax(1, drawH - 2 * (drawH / 3)), // top row
            qMax(1, drawH / 3),               // mid row
            qMax(1, drawH / 3)                // bottom row
        };
        const int rowY[3] = {
            drawY + rowH[2] + rowH[1], // top row (GL y=0 is bottom)
            drawY + rowH[2],           // mid row
            drawY                      // bottom row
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
            drawQuad(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
        }
        if (!m_greyscale) {
            m_vao.release();
            m_filterProgram->release();
            for (int k = 0; k < 4; ++k) {
                const int idx = 4 + k;
                const int r = idx / 3;
                const int c = idx % 3;
                blitFboToDefault(m_wavFbo[3 - k].get(), colX[c], rowY[r], colW[c], rowH[r]);
            }
            m_filterProgram->bind();
            m_vao.bind();
        } else {
            m_filterProgram->setUniformValue("uMode", 0);
            for (int k = 0; k < 4; ++k) {
                const int idx = 4 + k;
                const int r = idx / 3;
                const int c = idx % 3;
                glViewport(colX[c], rowY[r], colW[c], rowH[r]);
                bindTex2D(GL_TEXTURE0, m_wavFbo[3 - k]->texture());
                drawQuad(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
            }
        }
    } else if (m_filter >= GpuPreviewFilter::WaveletBase && m_filter <= GpuPreviewFilter::WaveletFine) {
        const int wavIdx = std::clamp(3 - (int(m_filter) - int(GpuPreviewFilter::WaveletBase)), 0, 3);
        if (!m_greyscale) {
            m_vao.release();
            m_filterProgram->release();
            blitFboToDefault(m_wavFbo[wavIdx].get(), drawX, drawY, drawW, drawH);
            m_filterProgram->bind();
            m_vao.bind();
        } else {
            glViewport(drawX, drawY, drawW, drawH);
            m_filterProgram->setUniformValue("uMode", 0);
            bindTex2D(GL_TEXTURE0, m_wavFbo[wavIdx]->texture());
            drawQuad(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
        }
    } else {
        glViewport(drawX, drawY, drawW, drawH);
        m_filterProgram->setUniformValue("uMode", int(m_filter));
        drawQuad(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
    }
    m_vao.release();

    for (int i = 4; i >= 0; --i) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, 0);
    }
    m_filterProgram->release();
    m_cachedOutputFbo->release();
    m_contentDirty = false;
    blitCachedOutput(vpW, vpH);
}
