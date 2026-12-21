/*
 * SPDX-FileCopyrightText: 2026 Krita Contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef KIS_CSP_PAINTOP_H
#define KIS_CSP_PAINTOP_H

#include "KisCspBrushOptionData.h"

#include <QImage>
#include <QPointF>
#include <QRect>
#include <QVector>

#include <brushengine/kis_paintop.h>
#include <kis_types.h>

class KisCspPaintOp : public KisPaintOp
{
public:
    KisCspPaintOp(const KisPaintOpSettingsSP settings,
                  KisPainter *painter,
                  KisNodeSP node,
                  KisImageSP image);
    ~KisCspPaintOp() override;

    void paintLine(const KisPaintInformation &pi1,
                   const KisPaintInformation &pi2,
                   KisDistanceInformation *currentDistance) override;

    void finishStroke() override;

protected:
    KisSpacingInformation paintAt(const KisPaintInformation &info) override;
    KisSpacingInformation updateSpacingImpl(const KisPaintInformation &info) const override;
    KisTimingInformation updateTimingImpl(const KisPaintInformation &info) const override;

private:
    struct CachedTip {
        int width = 0;
        int height = 0;
        bool isColorful = false;
        // For monochrome: alpha in [0,1] and gray luminance in [0,1]
        // For colorful: straight RGBA in [0,1]
        QVector<float> r;
        QVector<float> g;
        QVector<float> b;
        QVector<float> a;
    };

    void loadBrushTipsFromResource(const KisPaintOpSettingsSP &settings,
                                   const QString &filename,
                                   const QString &md5,
                                   QVector<CachedTip> &outTips);
    void loadTipResources(const KisPaintOpSettingsSP &settings);
    void loadDualTipResources(const KisPaintOpSettingsSP &settings);
    void loadTextureResource(const KisPaintOpSettingsSP &settings);

    double computeRotationRad(const KisPaintInformation &info, int modeMask, double baseDeg, double randScale, double rand01) const;
    double computeGapSpacing(const KisPaintInformation &info, double effectiveSize) const;
    float sampleTexture(double canvasX, double canvasY, double dabLocalX, double dabLocalY, double texDensity) const;
    void sampleCanvasColor(double cx, double cy, double radius, float &outR, float &outG, float &outB, float &outA) const;

    void stampSingleDab(double cx,
                        double cy,
                        double diameter,
                        double ratio,
                        double angleRad,
                        double dabAlpha,
                        double texDensity,
                        const KisPaintInformation &info,
                        float paintR,
                        float paintG,
                        float paintB,
                        float bgR,
                        float bgG,
                        float bgB,
                        int tipIdx,
                        bool flipH,
                        bool flipV);

    void paintRibbonSegment(const KisPaintInformation &pi1, const KisPaintInformation &pi2);
    void recordStrokeAlpha(int x0, int y0, int w, int h, const float *alphaBuf);
    void applyWatercolorEdge();
    void applyEndingTaper();

    int pickNextTipIndex(int tipCount, int orderMode, int &lastIdx, double rand01);
    void computeJitteredColor(float baseR, float baseG, float baseB,
                              double hueJit, double satJit, double lumJit,
                              double r1, double r2, double r3,
                              float &outR, float &outG, float &outB) const;

    KisCspBrushData m_data;
    QVector<CachedTip> m_tips;
    QVector<CachedTip> m_dualTips;

    // Pre-cached paper texture in [0, 1] grayscale
    int m_texW = 0;
    int m_texH = 0;
    QVector<float> m_texGray;

    // Per-stroke state
    double m_strokeDistance = 0.0;
    int m_dabCounter = 0;
    int m_lastTipIdx = -1;
    int m_lastDualTipIdx = -1;
    bool m_hasStrokeStart = false;
    bool m_strokeFinished = false;
    QPointF m_lastPos;
    QPointF m_lastDir = QPointF(1.0, 0.0);
    double m_lastDiameter = 10.0;
    double m_lastDabAlpha = 1.0;
    double m_lastRatio = 1.0;
    double m_lastAngleRad = 0.0;
    double m_lastTexDensity = 0.5;
    bool m_hasLastPaintInfo = false;

    // Per-stroke jittered base color
    float m_strokeFgR = 0.0f;
    float m_strokeFgG = 0.0f;
    float m_strokeFgB = 0.0f;
    float m_strokeBgR = 1.0f;
    float m_strokeBgG = 1.0f;
    float m_strokeBgB = 1.0f;
    bool m_strokeColorInitialized = false;

    // Color mixing carry state
    bool m_carryInitialized = false;
    float m_carryR = 0.0f;
    float m_carryG = 0.0f;
    float m_carryB = 0.0f;
    float m_carryA = 0.0f;

    // Ribbon arc length state
    double m_ribbonArc = 0.0;

    // Watercolor edge accumulated stroke mask
    QRect m_wcBounds;
    QVector<float> m_wcAlpha;
    QVector<float> m_dabAlphaScratch;

    // Deterministic per-stroke PRNG state (xorshift64*)
    quint64 m_rngState = 0x9e3779b97f4a7c15ULL;
    double nextRand01();
};

#endif // KIS_CSP_PAINTOP_H
