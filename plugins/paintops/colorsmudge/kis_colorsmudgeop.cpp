/*
 *  SPDX-FileCopyrightText: 2011 Silvio Heinrich <plassy@web.de>
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "kis_colorsmudgeop.h"

#include <QRect>

#include <KoColor.h>

#include <kis_brush.h>
#include <kis_image.h>
#include <kis_selection.h>
#include <kis_fixed_paint_device.h>
#include <kis_lod_transform.h>
#include <kis_spacing_information.h>
#include "kis_paintop_plugin_utils.h"

#include "KisInterstrokeData.h"
#include "KisInterstrokeDataFactory.h"

#include "kis_brush_option.h"

#include "KisColorSmudgeInterstrokeData.h"
#include "KisColorSmudgeStrategyLightness.h"
#include "KisColorSmudgeStrategyWithOverlay.h"
#include "KisColorSmudgeStrategyMask.h"
#include "KisColorSmudgeStrategyStamp.h"
#include "KisColorSmudgeStrategyMaskLegacy.h"

#ifdef HAVE_KRITA_CUDA_CANVAS
#include <KisGpuProfiler.h>
#include <KisGpuStrokeSession.h>
#include <KisMirrorProperties.h>
#endif

struct ColorSmudgeInterstrokeDataFactory : public KisInterstrokeDataFactory
{
    bool isCompatible(KisInterstrokeData *data) override {
        KisColorSmudgeInterstrokeData *colorSmudgeData =
            dynamic_cast<KisColorSmudgeInterstrokeData*>(data);

        return colorSmudgeData;
    }

    KisInterstrokeData * create(KisPaintDeviceSP device) override {
        KisColorSmudgeInterstrokeData *data = new KisColorSmudgeInterstrokeData(device);
        return data;
    }
};

KisColorSmudgeOp::KisColorSmudgeOp(const KisPaintOpSettingsSP settings, KisPainter *painter, KisNodeSP node, KisImageSP image)
    : KisBrushBasedPaintOp(settings, painter)
    , m_firstRun(true)
    , m_sizeOption(settings.data())
    , m_ratioOption(settings.data())
    , m_opacityOption(settings.data(), node)
    , m_spacingOption(settings.data())
    , m_rateOption(settings.data())
    , m_rotationOption(settings.data())
    , m_scatterOption(settings.data())
    , m_paintThicknessOption(settings.data())
    , m_gradientOption(settings.data())
    , m_smudgeRateOption(settings.data())
    , m_colorRateOption(settings.data())
    , m_smudgeRadiusOption(settings.data())
{
    Q_UNUSED(node);
    Q_ASSERT(painter);

    m_airbrushData.read(settings.data());
    m_overlayModeData.read(settings.data());

    m_gradient = painter->gradient();

    // useNewEngine should be true if brushApplication is not ALPHAMASK
    KIS_SAFE_ASSERT_RECOVER_NOOP(m_brush->brushApplication() == ALPHAMASK || m_smudgeRateOption.useNewEngine());

    const bool useSmearAlpha = m_smudgeRateOption.smearAlpha();
    const bool useDullingMode = m_smudgeRateOption.mode() == KisSmudgeLengthOptionData::DULLING_MODE;
    const bool useOverlayMode = m_overlayModeData.isChecked;

    m_rotationOption.applyFanCornersInfo(this);

    if (m_brush->brushApplication() == LIGHTNESSMAP) {
        KisPaintThicknessOptionData::ThicknessMode thicknessMode =
            m_paintThicknessOption.isChecked() ?
                m_paintThicknessOption.mode() :
                KisPaintThicknessOptionData::OVERWRITE;

        m_strategy.reset(new KisColorSmudgeStrategyLightness(painter,
                                                             useSmearAlpha,
                                                             useDullingMode,
                                                             thicknessMode));
    } else if (m_smudgeRateOption.useNewEngine() &&
               m_brush->brushApplication() == ALPHAMASK) {
        m_strategy.reset(new KisColorSmudgeStrategyMask(painter,
                                                        image,
                                                        useSmearAlpha,
                                                        useDullingMode,
                                                        useOverlayMode));
    } else if (m_brush->brushApplication() == IMAGESTAMP ||
               m_brush->brushApplication() == GRADIENTMAP) {
        m_strategy.reset(new KisColorSmudgeStrategyStamp(painter,
                                                         image,
                                                         useSmearAlpha,
                                                         useDullingMode,
                                                         useOverlayMode));
    } else {
        m_strategy.reset(new KisColorSmudgeStrategyMaskLegacy(painter,
                                                              image,
                                                              useSmearAlpha,
                                                              useDullingMode,
                                                              useOverlayMode));
    }

    m_strategy->setCrispEdge(m_smudgeRateOption.crispEdge());
    m_strategy->initializePainting();
    m_paintColor = painter->paintColor().convertedTo(m_strategy->preciseColorSpace());

    m_hsvOptions.append(KisHSVOption::createHueOption(settings.data()));
    m_hsvOptions.append(KisHSVOption::createSaturationOption(settings.data()));
    m_hsvOptions.append(KisHSVOption::createValueOption(settings.data()));

    /// color transformation must be created **after** the color
    /// space of m_paintColor has been set up
    Q_FOREACH (KisHSVOption * option, m_hsvOptions) {
        if (option->isChecked() && !m_hsvTransform) {
            m_hsvTransform = m_paintColor.colorSpace()->createColorTransformation("hsv_adjustment", QHash<QString, QVariant>());
        }
    }
}

KisColorSmudgeOp::~KisColorSmudgeOp()
{
    qDeleteAll(m_hsvOptions);
    delete m_hsvTransform;
}

KisSpacingInformation KisColorSmudgeOp::paintAt(const KisPaintInformation& info)
{
    KisBrushSP brush = m_brush;

    // Simple error catching
    if (!painter()->device() || !brush || !brush->canPaintFor(info)) {
        return KisSpacingInformation(1.0);
    }
    if (m_smudgeRateOption.mode() == KisSmudgeLengthOptionData::SMEARING_MODE) {
        /**
        * Disable handling of the subpixel precision. In the smudge op we
        * should read from the aligned areas of the image, so having
        * additional internal offsets, created by the subpixel precision,
        * will worsen the quality (at least because
        * QRectF(m_dstDabRect).center() will not point to the real center
        * of the brush anymore).
        * Of course, this only really matters with smearing_mode (bug:327235),
        * and you only notice the lack of subpixel precision in the dulling methods.
        */
        m_dabCache->disableSubpixelPrecision();
    }

    // get the scaling factor calculated by the size option
    qreal scale = m_sizeOption.apply(info);
    scale *= KisLodTransform::lodToScale(painter()->device());
    qreal rotation = m_rotationOption.apply(info);
    if (checkSizeTooSmall(scale)) return KisSpacingInformation();

    qreal ratio = m_ratioOption.apply(info);

    KisDabShape shape(scale, ratio, rotation);

    QPointF scatteredPos =
        m_scatterOption.apply(info,
                              brush->maskWidth(shape, 0, 0, info),
                              brush->maskHeight(shape, 0, 0, info));

    const qreal smudgeRadiusPortion = m_smudgeRadiusOption.isChecked() ? m_smudgeRadiusOption.computeSizeLikeValue(info) : 0.0;

    KisSpacingInformation spacingInfo =
            effectiveSpacing(scale, rotation,
                             &m_airbrushData, &m_spacingOption, info);

    KIS_SAFE_ASSERT_RECOVER_RETURN_VALUE(m_strategy, spacingInfo);

#ifdef HAVE_KRITA_CUDA_CANVAS
    if (KisGpuStrokeSession *gpu = KisGpuStrokeSession::forTargetDevice(painter()->device().data())) {
        const char *fallbackReason = nullptr;
        if (brush->brushApplication() == GRADIENTMAP) {
            fallbackReason = "gradientmap_tip";
        } else if (m_paintThicknessOption.isChecked()) {
            fallbackReason = "paint_thickness_enabled";
        }

        if (!fallbackReason) {
            const int dstW = std::max(1, brush->maskWidth(shape, 0.0, 0.0, info));
            const int dstH = std::max(1, brush->maskHeight(shape, 0.0, 0.0, info));
            const QRect gpuDabRect(qRound(scatteredPos.x() - dstW * 0.5),
                                   qRound(scatteredPos.y() - dstH * 0.5),
                                   dstW, dstH);
            const QPointF newCenterPos = QRectF(gpuDabRect).center();
            const QPointF prevPos = m_firstRun ? newCenterPos : m_lastPaintPos;
            m_dstDabRect = gpuDabRect;
            m_lastPaintPos = newCenterPos;

            if (m_firstRun) {
                m_firstRun = false;
                return spacingInfo;
            }

            const qreal colorRate = m_colorRateOption.isChecked() ? m_colorRateOption.computeSizeLikeValue(info) : 0.0;
            const qreal smudgeRate = m_smudgeRateOption.isChecked()
                ? m_smudgeRateOption.computeSizeLikeValue(info)
                : m_smudgeRateOption.strengthValue();
            const qreal fpOpacity = m_opacityOption.apply(info);

            KoColor paintColor = m_paintColor;
            m_gradientOption.apply(paintColor, m_gradient, info);
            if (m_hsvTransform) {
                Q_FOREACH (KisHSVOption *option, m_hsvOptions) {
                    option->apply(m_hsvTransform, info);
                }
                m_hsvTransform->transform(paintColor.data(), paintColor.data(), 1);
            }

            const MirrorProperties mp = m_mirrorOption.apply(info);
            const KisDabShape gpuShape = mp.coordinateSystemFlipped
                ? KisDabShape(shape.scale(), shape.ratio(), 2.0 * M_PI - shape.rotation())
                : shape;

            const bool isDulling = (m_smudgeRateOption.mode() == KisSmudgeLengthOptionData::DULLING_MODE);
            const bool crispEdge = m_smudgeRateOption.crispEdge();
            const qreal pullScale = crispEdge ? std::clamp(smudgeRate * fpOpacity, 0.0, 1.0) : 1.0;
            if (crispEdge) {
                if (pullScale <= 1e-4) {
                    m_lastPaintPos = prevPos;
                    return spacingInfo;
                }
                const QPointF scaledDelta = (prevPos - newCenterPos) * pullScale;
                const QPoint intDelta(qRound(scaledDelta.x()), qRound(scaledDelta.y()));
                if (!isDulling && intDelta.isNull()) {
                    m_lastPaintPos = prevPos;
                    return spacingInfo;
                }
            }
            const QVector<QPointF> prevPts = painter()->hasMirroring()
                ? painter()->calculateAllMirroredPoints(prevPos)
                : QVector<QPointF>{prevPos};
            const QVector<QPointF> newPts = painter()->hasMirroring()
                ? painter()->calculateAllMirroredPoints(newCenterPos)
                : QVector<QPointF>{newCenterPos};
            const int nPts = std::min(prevPts.size(), newPts.size());

            // Match KisPainter::Private::calculateMirroredObjects flip order:
            // H&V: (0,0), (H,0), (H,V), (0,V); H only: (0,0), (H,0); V only: (0,0), (0,V)
            const bool symH = painter()->hasHorizontalMirroring();
            const bool symV = painter()->hasVerticalMirroring();

            bool allOk = (nPts > 0);
            QRect totalDirty;
            for (int pi = 0; pi < nPts; ++pi) {
                bool instSymH = false;
                bool instSymV = false;
                if (symH && symV) {
                    instSymH = (pi == 1 || pi == 2);
                    instSymV = (pi == 2 || pi == 3);
                } else if (symH) {
                    instSymH = (pi == 1);
                } else if (symV) {
                    instSymV = (pi == 1);
                }
                const bool flipH = mp.horizontalMirror ^ instSymH;
                const bool flipV = mp.verticalMirror ^ instSymV;
                QPointF effPrevPt = prevPts[pi];
                if (crispEdge) {
                    const QPointF sd = (prevPts[pi] - newPts[pi]) * pullScale;
                    effPrevPt = newPts[pi] + QPointF(qRound(sd.x()), qRound(sd.y()));
                }
                QRect gpuDirty;
                if (gpu->stampColorSmudgeDab(brush,
                                             effPrevPt,
                                             newPts[pi],
                                             gpuShape,
                                             info,
                                             paintColor,
                                             fpOpacity,
                                             smudgeRate,
                                             colorRate,
                                             isDulling,
                                             m_smudgeRateOption.smearAlpha(),
                                             m_overlayModeData.isChecked,
                                             &gpuDirty,
                                             flipH,
                                             flipV,
                                             smudgeRadiusPortion,
                                             crispEdge)) {
                    totalDirty |= gpuDirty;
                } else {
                    allOk = false;
                }
            }
            if (allOk) {
                if (!totalDirty.isEmpty()) {
                    painter()->addDirtyRect(totalDirty);
                }
                return spacingInfo;
            }
            fallbackReason = "stampColorSmudgeDab_failed";
        }
        if (KisGpuProfiler::enabled() && m_firstRun) {
            KisGpuProfiler::log("COLORSMUDGE_CPU_FALLBACK reason=%s", fallbackReason);
        }
    }
#endif

    const qreal paintThickness = m_paintThicknessOption.apply(info);
    m_strategy->updateMask(m_dabCache, info, shape, scatteredPos, &m_dstDabRect, paintThickness);

    QPointF newCenterPos = QRectF(m_dstDabRect).center();
    const QPointF prevCenterPos = m_lastPaintPos;

    if (m_firstRun) {
        m_lastPaintPos = newCenterPos;
        m_firstRun = false;
        return spacingInfo;
    }

    const qreal colorRate = m_colorRateOption.isChecked() ? m_colorRateOption.computeSizeLikeValue(info) : 0.0;
    const qreal smudgeRate = m_smudgeRateOption.isChecked() ? m_smudgeRateOption.computeSizeLikeValue(info) : 1.0;
    const qreal maxSmudgeRate = m_smudgeRateOption.strengthValue();
    const qreal fpOpacity = m_opacityOption.apply(info);

    QPoint srcDelta = (prevCenterPos - newCenterPos).toPoint();
    if (m_smudgeRateOption.crispEdge()) {
        const qreal pullScale = std::clamp(smudgeRate * fpOpacity, 0.0, 1.0);
        if (pullScale <= 1e-4) {
            return spacingInfo;
        }
        const QPointF scaledDelta = (prevCenterPos - newCenterPos) * pullScale;
        srcDelta = QPoint(qRound(scaledDelta.x()), qRound(scaledDelta.y()));
        const bool isDulling = (m_smudgeRateOption.mode() == KisSmudgeLengthOptionData::DULLING_MODE);
        if (!isDulling && srcDelta.isNull()) {
            return spacingInfo;
        }
    }

    QRect srcDabRect = m_dstDabRect.translated(srcDelta);
    m_lastPaintPos = newCenterPos;

    KoColor paintColor = m_paintColor;

    m_gradientOption.apply(paintColor, m_gradient, info);
    if (m_hsvTransform) {
        Q_FOREACH (KisHSVOption *option, m_hsvOptions) {
            option->apply(m_hsvTransform, info);
        }
        m_hsvTransform->transform(paintColor.data(), paintColor.data(), 1);
    }

    const QVector<QRect> dirtyRects =
            m_strategy->paintDab(srcDabRect, m_dstDabRect,
                                 paintColor,
                                 fpOpacity, colorRate,
                                 smudgeRate,
                                 maxSmudgeRate,
                                 paintThickness,
                                 smudgeRadiusPortion);

    painter()->addDirtyRects(dirtyRects);

    return spacingInfo;
}

KisSpacingInformation KisColorSmudgeOp::updateSpacingImpl(const KisPaintInformation &info) const
{
    const qreal scale = m_sizeOption.apply(info) * KisLodTransform::lodToScale(painter()->device());
    const qreal rotation = m_rotationOption.apply(info);
    return effectiveSpacing(scale, rotation, &m_airbrushData, &m_spacingOption, info);
}

KisTimingInformation KisColorSmudgeOp::updateTimingImpl(const KisPaintInformation &info) const
{
    return KisPaintOpPluginUtils::effectiveTiming(&m_airbrushData, &m_rateOption, info);
}

KisInterstrokeDataFactory *KisColorSmudgeOp::createInterstrokeDataFactory(const KisPaintOpSettingsSP settings, KisResourcesInterfaceSP resourcesInterface)
{

    KisBrushOptionProperties brushOption;
    const bool needsInterstrokeData =
        brushOption.brushApplication(settings.data(), resourcesInterface) == LIGHTNESSMAP;

    const bool needsNewEngine = settings->getBool(QString("SmudgeRate") + "UseNewEngine", false);
    KIS_SAFE_ASSERT_RECOVER_NOOP(!needsInterstrokeData || needsNewEngine);

    return needsInterstrokeData ? new ColorSmudgeInterstrokeDataFactory() : 0;
}
