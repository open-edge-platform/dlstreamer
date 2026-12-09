/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#include "manual_clock.h"

#include "inference_backend/stall_monitor.h"

#include <gtest/gtest.h>

#include <atomic>
#include <thread>

using namespace std::chrono_literals;
using Monitor = InferenceBackend::BasicStallMonitor<ManualClock>;

namespace {
const auto kTimeout = Monitor::kTimeout;
const auto kBlocked = Monitor::kBlockedPush;
} // namespace

class StallMonitorTest : public ::testing::Test {
  protected:
    void SetUp() override {
        ManualClock::reset();
        monitor.Progress();
    }
    Monitor monitor;
};

TEST_F(StallMonitorTest, NotStalledBeforeTimeoutStalledAfter) {
    const auto since = ManualClock::now();
    ManualClock::advance(kTimeout);
    EXPECT_FALSE(monitor.Stalled(since));
    ManualClock::advance(1s);
    EXPECT_TRUE(monitor.Stalled(since));
}

TEST_F(StallMonitorTest, ProgressRestartsTheWindow) {
    const auto since = ManualClock::now();
    ManualClock::advance(kTimeout);
    monitor.Progress();
    ManualClock::advance(kTimeout);
    EXPECT_FALSE(monitor.Stalled(since));
    ManualClock::advance(1s);
    EXPECT_TRUE(monitor.Stalled(since));
}

TEST_F(StallMonitorTest, WaitStartIsTheFloorOfTheWindow) {
    ManualClock::advance(kTimeout * 10); // no progress for a long time before this wait starts
    const auto since = ManualClock::now();
    ManualClock::advance(kTimeout);
    EXPECT_FALSE(monitor.Stalled(since));
    ManualClock::advance(1s);
    EXPECT_TRUE(monitor.Stalled(since));
}

TEST_F(StallMonitorTest, BlockedPushSuspendsStallAndGivesAFreshWindowAfterwards) {
    const auto since = ManualClock::now();
    const auto push = monitor.PushBegin();
    ManualClock::advance(kBlocked);
    EXPECT_FALSE(monitor.PushBlocked()) << "a push this young is ordinary delivery";
    ManualClock::advance(1s);
    EXPECT_TRUE(monitor.PushBlocked());
    ManualClock::advance(kTimeout * 3);
    EXPECT_FALSE(monitor.Stalled(since)) << "nothing is reported while a push is blocked";
    monitor.PushEnd(push);
    EXPECT_FALSE(monitor.PushBlocked());
    EXPECT_EQ(monitor.BlockedPushEnd(), ManualClock::now());
    EXPECT_FALSE(monitor.Stalled(since)) << "the window restarts when the blocked push ends";
    ManualClock::advance(kTimeout + 1s);
    EXPECT_TRUE(monitor.Stalled(since));
}

TEST_F(StallMonitorTest, ShortPushDoesNotSuspendAndIsNotProgress) {
    const auto since = ManualClock::now();
    ManualClock::advance(kTimeout);
    const auto push = monitor.PushBegin();
    ManualClock::advance(500ms);
    EXPECT_FALSE(monitor.PushBlocked());
    monitor.PushEnd(push);
    EXPECT_EQ(monitor.BlockedPushEnd(), ManualClock::time_point{}) << "a short push is not recorded";
    ManualClock::advance(1s);
    EXPECT_TRUE(monitor.Stalled(since)) << "a push ending is not progress of the backend";
}

TEST_F(StallMonitorTest, OverlappingPushesAreTrackedIndividually) {
    const auto first = monitor.PushBegin();
    ManualClock::advance(kBlocked + 1s);
    const auto second = monitor.PushBegin();
    EXPECT_TRUE(monitor.PushBlocked());
    monitor.PushEnd(first);
    EXPECT_FALSE(monitor.PushBlocked()) << "only the young push is left";
    ManualClock::advance(kBlocked + 1s);
    EXPECT_TRUE(monitor.PushBlocked());
    monitor.PushEnd(second);
    EXPECT_FALSE(monitor.PushBlocked());
}

TEST_F(StallMonitorTest, RequestStuckFollowsTheOldestRunningRequest) {
    int slot_a = 0, slot_b = 0;
    EXPECT_FALSE(monitor.RequestStuck()) << "nothing running";
    monitor.RequestStarted(&slot_a);
    ManualClock::advance(kTimeout);
    EXPECT_FALSE(monitor.RequestStuck());
    monitor.RequestStarted(&slot_b);
    ManualClock::advance(1s);
    EXPECT_TRUE(monitor.RequestStuck()) << "slot_a has been running for longer than the timeout";
    EXPECT_FALSE(monitor.OnlyStuckRequestsRunning()) << "slot_b is young";
    monitor.RequestFinished(&slot_a);
    EXPECT_FALSE(monitor.RequestStuck());
    ManualClock::advance(kTimeout);
    EXPECT_TRUE(monitor.RequestStuck());
    EXPECT_TRUE(monitor.OnlyStuckRequestsRunning());
    monitor.RequestFinished(&slot_b);
    EXPECT_FALSE(monitor.OnlyStuckRequestsRunning()) << "false without running requests";
}

TEST_F(StallMonitorTest, RequestAgeIsCountedFromTheEndOfABlockedPush) {
    int slot = 0;
    monitor.RequestStarted(&slot);
    const auto push = monitor.PushBegin();
    ManualClock::advance(kTimeout * 2);
    EXPECT_FALSE(monitor.RequestStuck()) << "the request waits behind the blocked push";
    EXPECT_FALSE(monitor.OnlyStuckRequestsRunning());
    monitor.PushEnd(push);
    EXPECT_FALSE(monitor.RequestStuck()) << "fresh window after the push";
    ManualClock::advance(kTimeout + 1s);
    EXPECT_TRUE(monitor.RequestStuck());
}

TEST_F(StallMonitorTest, ConfirmedStallIsRememberedUntilProgress) {
    const auto since = ManualClock::now();
    ManualClock::advance(1s);
    EXPECT_FALSE(monitor.Stalled(since));
    monitor.MarkStalled();
    EXPECT_TRUE(monitor.Stalled(since)) << "a later wait does not start the timeout over";
    EXPECT_TRUE(monitor.Stalled(ManualClock::now()));
    monitor.Progress();
    EXPECT_FALSE(monitor.Stalled(ManualClock::now()));
}

TEST_F(StallMonitorTest, AStuckRequestDoesNotStallAnInstanceThatKeepsCompleting) {
    int stuck = 0, live = 0;
    monitor.RequestStarted(&stuck);
    for (int i = 0; i < 40; ++i) { // the other slot keeps cycling every second
        monitor.RequestStarted(&live);
        ManualClock::advance(1s);
        monitor.RequestFinished(&live);
        monitor.Progress();
    }
    EXPECT_TRUE(monitor.RequestStuck()) << "the lost request is seen";
    EXPECT_FALSE(monitor.Stalled(ManualClock::now() - 35s))
        << "the instance is not stalled: a waiter must keep waiting";
    monitor.RequestStarted(&live);
    EXPECT_FALSE(monitor.OnlyStuckRequestsRunning()) << "with the live request running, Flush() must wait";
    monitor.RequestFinished(&live);
    EXPECT_TRUE(monitor.OnlyStuckRequestsRunning()) << "with only the lost request left, Flush() may give up";
}

TEST_F(StallMonitorTest, WaitReturnsTrueWhenThePredicateHoldsAndFalseOnAStall) {
    std::mutex mutex;
    std::condition_variable cv;
    bool ready = false;
    {
        std::unique_lock<std::mutex> lock(mutex);
        std::thread signaller([&] {
            std::this_thread::sleep_for(100ms);
            std::lock_guard<std::mutex> guard(mutex);
            ready = true;
            cv.notify_all();
        });
        EXPECT_TRUE(monitor.Wait(cv, lock, [&] { return ready; }));
        signaller.join();
    }
    monitor.MarkStalled();
    {
        std::unique_lock<std::mutex> lock(mutex);
        EXPECT_FALSE(monitor.Wait(cv, lock, [] { return false; })) << "a stalled instance ends the wait";
    }
}

int main(int argc, char *argv[]) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
