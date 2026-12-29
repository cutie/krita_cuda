/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_GPU_GMIC_OPS_H
#define KIS_GPU_GMIC_OPS_H

#include "kritagpu_export.h"

#include <QImage>
#include <QRect>
#include <QString>
#include <QVector>

#include <kis_types.h>

struct KRITAGPU_EXPORT KisGpuGmicParamSpec {
    QString label;
    float minVal = 0.0f;
    float maxVal = 100.0f;
    float defaultVal = 0.0f;
    float step = 1.0f;
    int gmicParamIndex = 0; // index into gmic_qt_faves.json defaultParameters
};

struct KRITAGPU_EXPORT KisGpuGmicFilterInfo {
    QString command;
    QString displayName;
    QVector<KisGpuGmicParamSpec> params;
};

class KRITAGPU_EXPORT KisGpuGmicOps
{
public:
    static bool isCudaAvailable();

    // High-speed CUDA + parallel bridge between Krita KisPaintDevice and G'MIC planar float buffer
    static bool convertDeviceToPlanarF32(KisPaintDeviceSP dev,
                                         const QRect &rc,
                                         float *dstPlanar,
                                         int dstWidth,
                                         int dstHeight,
                                         float gmicUnitValue = 255.0f);

    static bool convertPlanarF32ToDevice(const float *srcPlanar,
                                         int srcWidth,
                                         int srcHeight,
                                         int spectrum,
                                         KisPaintDeviceSP dst,
                                         float gmicUnitValue = 255.0f);

    // Native CUDA filter registry (ported from G'MIC favorites)
    static bool isCommandSupported(const QString &command);
    static KisGpuGmicFilterInfo filterInfo(const QString &command);
    static QVector<KisGpuGmicFilterInfo> supportedFilters();

    // Parse saved gmic_qt_faves.json string parameters into our filter parameter vector
    static QVector<float> parseGmicParameters(const QString &command, const QStringList &rawParams);

    // Run a native CUDA filter on a QImage (ARGB32/Format_ARGB32, used for instant live preview)
    static QImage applyFilterToQImage(const QImage &src,
                                      const QString &command,
                                      const QVector<float> &params);

    // Run a native CUDA filter directly on a KisPaintDevice region
    static bool applyFilterToDevice(KisPaintDeviceSP srcDev,
                                    KisPaintDeviceSP dstDev,
                                    const QRect &rc,
                                    const QString &command,
                                    const QVector<float> &params);

    // Run a native CUDA filter in-place on a G'MIC planar float buffer (0..gmicUnitValue)
    static bool applyFilterToPlanarF32(float *planarData,
                                       int width,
                                       int height,
                                       int spectrum,
                                       const QString &command,
                                       const QVector<float> &params,
                                       float gmicUnitValue = 255.0f);
};

#endif // KIS_GPU_GMIC_OPS_H
