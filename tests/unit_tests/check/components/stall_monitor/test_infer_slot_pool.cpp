/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#include "manual_clock.h"

#include "infer_slot_pool.h"
#include "inference_backend/stall_monitor.h"

#include <gtest/gtest.h>

#include <chrono>
#include <thread>

using namespace std::chrono_literals;
using Monitor = InferenceBackend::BasicStallMonitor<ManualClock>;

class InferSlotPoolTest : public ::testing::Test {
  protected:
    void SetUp() override {
        ManualClock::reset();
        monitor.Progress();
    }
    Monitor monitor;
    InferSlotPool<int *> pool;
    int slot_a = 0, slot_b = 0;
};

TEST_F(InferSlotPoolTest, ReleasedSlotsAreAcquiredInOrder) {
    pool.Release(&slot_a);
    pool.Release(&slot_b);
    EXPECT_TRUE(pool.HasFree());
    EXPECT_EQ(pool.Acquire(monitor), &slot_a);
    EXPECT_EQ(pool.Acquire(monitor), &slot_b);
    EXPECT_FALSE(pool.HasFree());
}

TEST_F(InferSlotPoolTest, AcquireWaitsForARelease) {
    std::thread releaser([&] {
        std::this_thread::sleep_for(100ms);
        pool.Release(&slot_a);
    });
    const auto started = std::chrono::steady_clock::now();
    EXPECT_EQ(pool.Acquire(monitor), &slot_a);
    EXPECT_GE(std::chrono::steady_clock::now() - started, 50ms);
    releaser.join();
}

TEST_F(InferSlotPoolTest, AcquireReturnsNothingOnceClosed) {
    pool.Close();
    EXPECT_TRUE(pool.IsClosed());
    EXPECT_FALSE(pool.Acquire(monitor).has_value());
    pool.Release(&slot_a); // allowed after Close()
    EXPECT_FALSE(pool.Acquire(monitor).has_value()) << "closed wins over a free slot";
}

TEST_F(InferSlotPoolTest, CloseWakesAWaitingAcquire) {
    std::thread closer([&] {
        std::this_thread::sleep_for(100ms);
        pool.Close();
    });
    EXPECT_FALSE(pool.Acquire(monitor).has_value());
    EXPECT_TRUE(pool.IsClosed());
    closer.join();
}

TEST_F(InferSlotPoolTest, AcquireGivesUpOnAStalledInstanceAndTellsItApartFromClosed) {
    monitor.MarkStalled(); // the instance's stall has already been confirmed: no slot will come back
    EXPECT_FALSE(pool.Acquire(monitor).has_value());
    EXPECT_FALSE(pool.IsClosed());
    pool.Release(&slot_a);
    EXPECT_EQ(pool.Acquire(monitor), &slot_a) << "a free slot is handed out even on a stalled instance";
}
