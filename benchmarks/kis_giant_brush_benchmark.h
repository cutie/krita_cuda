/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_GIANT_BRUSH_BENCHMARK_H
#define KIS_GIANT_BRUSH_BENCHMARK_H

#include <simpletest.h>

class KisGiantBrushBenchmark : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void benchmark4000pxStrokeAndMergeRgba8();
    void benchmark4000pxStrokeAndMergeRgba16();
    void benchmark4000pxCudaGpuRgba8();
    void benchmark4000pxCudaGpuRgba16();
};

#endif // KIS_GIANT_BRUSH_BENCHMARK_H
