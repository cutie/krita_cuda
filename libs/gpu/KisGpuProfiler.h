/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_GPU_PROFILER_H
#define KIS_GPU_PROFILER_H

#include "kritagpu_export.h"
#include <QElapsedTimer>

class KRITAGPU_EXPORT KisGpuProfiler
{
public:
    static bool enabled();
    static void log(const char *fmt, ...);
};

#endif // KIS_GPU_PROFILER_H
