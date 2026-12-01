/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_CEL_PARALLEL_H
#define KIS_CEL_PARALLEL_H

#include <QThreadPool>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>

/**
 * Run fn(0) .. fn(n - 1) on the global thread pool and the calling thread.
 *
 * Every participant takes the next index from one counter, the caller too,
 * so the caller finishes the work alone if the pool is busy: nesting
 * (layers, then bands within a layer) can't starve or deadlock. Pool
 * threads instead of a fresh std::thread per piece: a dab no longer pays
 * thread creation for every band of every layer.
 */
inline void celParallelFor(int n, const std::function<void(int)> &fn)
{
    if (n <= 1) {
        if (n == 1) fn(0);
        return;
    }
    struct Shared {
        std::atomic<int> next {0};
        int busy {0};                    // participants inside the loop (under m)
        std::mutex m;
        std::condition_variable done;
    };
    auto shared = std::make_shared<Shared>();
    auto work = [shared, n, &fn]() {
        for (int i; (i = shared->next.fetch_add(1)) < n;) fn(i);
    };
    for (int k = 1; k < n; ++k) {
        QThreadPool::globalInstance()->start([shared, n, work]() {
            if (shared->next.load() >= n) return;          // nothing left: never touch fn
            {
                std::lock_guard<std::mutex> l(shared->m);
                if (shared->next.load() >= n) return;
                ++shared->busy;
            }
            work();
            std::lock_guard<std::mutex> l(shared->m);
            if (--shared->busy == 0) shared->done.notify_all();
        });
    }
    work();
    // the counter is spent: wait for pieces still running elsewhere
    std::unique_lock<std::mutex> l(shared->m);
    shared->done.wait(l, [&]() { return shared->busy == 0; });
}

#endif
