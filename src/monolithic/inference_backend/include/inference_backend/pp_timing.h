/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

// LOCAL MEASUREMENT ONLY (PR #1298 evaluation, T1), not for commit. DLS_PP_TIMING=1 enables it.

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace pp_timing {

enum Bucket { CALLBACK, POSTPROC, FACADE, YOLO, TRANSPOSE, SCAN, STORE, FILTER, ATTACH, PUSH, COUNT };
inline const char *const kNames[COUNT] = {"callback", "postproc", "facade", "yolo", "transpose",
                                          "scan",     "store",    "filter", "attach", "push"};

inline std::atomic<uint64_t> g_ns[COUNT];
inline std::atomic<uint64_t> g_calls[COUNT];
inline std::atomic<uint64_t> g_candidates{0};
inline std::atomic<int64_t> g_window_start{0};

inline bool Enabled() {
    static const bool on = getenv("DLS_PP_TIMING") && strcmp(getenv("DLS_PP_TIMING"), "1") == 0;
    return on;
}

inline int64_t Now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

struct Scope {
    Bucket b;
    int64_t t0;
    explicit Scope(Bucket bucket) : b(bucket), t0(Enabled() ? Now() : 0) {
    }
    ~Scope() {
        if (t0) {
            g_ns[b] += Now() - t0;
            g_calls[b]++;
        }
    }
};

inline void AddCandidates(uint64_t n) {
    if (Enabled())
        g_candidates += n;
}

inline void MaybeReport() {
    if (!Enabled())
        return;
    const int64_t now = Now();
    int64_t start = g_window_start.load();
    if (start == 0) {
        g_window_start.compare_exchange_strong(start, now);
        return;
    }
    if (now - start < 5000000000LL || !g_window_start.compare_exchange_strong(start, now))
        return;
    const double wall = (now - start) / 1e9;
    char line[2048];
    int n = snprintf(line, sizeof(line), "[pp_timing] window=%.2fs", wall);
    const uint64_t frames = g_calls[YOLO].load();
    for (int b = 0; b < COUNT; ++b) {
        const uint64_t c = g_calls[b].exchange(0);
        const uint64_t t = g_ns[b].exchange(0);
        if (c)
            n += snprintf(line + n, sizeof(line) - n, " %s=%.1fus/%.0fps/%.1f%%", kNames[b], t / 1e3 / c, c / wall,
                          t / 1e9 / wall * 100);
    }
    const uint64_t cand = g_candidates.exchange(0);
    if (frames)
        snprintf(line + n, sizeof(line) - n, " cand/frame=%.1f", double(cand) / frames);
    fprintf(stderr, "%s\n", line);
}

} // namespace pp_timing
