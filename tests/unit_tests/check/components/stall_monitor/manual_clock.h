/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#pragma once

#include <chrono>

// A clock the test advances by hand; satisfies what BasicStallMonitor needs from a Clock.
struct ManualClock {
    using rep = std::chrono::steady_clock::rep;
    using period = std::chrono::steady_clock::period;
    using duration = std::chrono::steady_clock::duration;
    using time_point = std::chrono::time_point<ManualClock, duration>;
    static constexpr bool is_steady = true;

    static time_point now() {
        return time_point{current()};
    }
    static void advance(duration by) {
        current() += by;
    }
    static void reset() {
        current() = duration{0};
    }

  private:
    static duration &current() {
        static duration value{0};
        return value;
    }
};
