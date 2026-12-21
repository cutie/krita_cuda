/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisGpuProfiler.h"

#include <QDir>
#include <QElapsedTimer>
#include <QMutex>
#include <QMutexLocker>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>

bool KisGpuProfiler::enabled()
{
    static const bool s_enabled = []() {
        const char *v = std::getenv("KRITA_GPU_PROFILE");
        return v && v[0] != '\0' && v[0] != '0';
    }();
    return s_enabled;
}

void KisGpuProfiler::log(const char *fmt, ...)
{
    if (!enabled()) return;

    static QMutex s_mutex;
    static QElapsedTimer s_clock;
    static QElapsedTimer s_flushClock;
    static FILE *s_file = nullptr;

    QMutexLocker lock(&s_mutex);
    if (!s_clock.isValid()) {
        s_clock.start();
        s_flushClock.start();
    }
    if (!s_file) {
        const char *envPath = std::getenv("KRITA_GPU_PROFILE_LOG");
        QByteArray fallbackPath;
        const char *path = envPath;
        if (!path || path[0] == '\0') {
            fallbackPath = QDir::temp().filePath(QStringLiteral("krita_gpu_profile.log")).toLocal8Bit();
            path = fallbackPath.constData();
        }
        s_file = std::fopen(path, "a");
        if (s_file) {
            // Buffer writes (64 KiB) instead of calling fflush() on every dab/present syscall.
            std::setvbuf(s_file, nullptr, _IOFBF, 65536);
            std::atexit([]() {
                if (s_file) {
                    std::fflush(s_file);
                }
            });
            std::fprintf(s_file, "\n=== KRITA_GPU_PROFILE session start ===\n");
            std::fflush(s_file);
        }
    }
    if (!s_file) return;

    const double tMs = s_clock.nsecsElapsed() * 1e-6;
    std::fprintf(s_file, "[%9.2f ms] ", tMs);
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(s_file, fmt, ap);
    va_end(ap);
    std::fputc('\n', s_file);
    if (s_flushClock.elapsed() >= 500) {
        std::fflush(s_file);
        s_flushClock.restart();
    }
}
