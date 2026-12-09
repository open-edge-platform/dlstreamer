/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#include "thread_pool.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <stdexcept>

using namespace std::chrono_literals;

TEST(ThreadPoolTest, TasksRunAndTheirFuturesComplete) {
    ThreadPool pool(2);
    std::atomic<int> ran{0};
    auto f1 = pool.schedule([&] { ++ran; });
    auto f2 = pool.schedule([&] { ++ran; });
    ASSERT_EQ(f1.wait_for(5s), std::future_status::ready);
    ASSERT_EQ(f2.wait_for(5s), std::future_status::ready);
    EXPECT_EQ(ran, 2);
}

TEST(ThreadPoolTest, AThrowingTaskDoesNotTakeTheWorkerWithIt) {
    ThreadPool pool(1); // a single worker: if it died, nothing would run the second task
    auto failing = pool.schedule([] { throw std::runtime_error("task failed"); });
    ASSERT_EQ(failing.wait_for(5s), std::future_status::ready);
    EXPECT_THROW(failing.get(), std::runtime_error) << "the failure reaches the future";

    std::atomic<bool> ran{false};
    auto next = pool.schedule([&] { ran = true; });
    ASSERT_EQ(next.wait_for(5s), std::future_status::ready) << "the worker is still alive";
    EXPECT_TRUE(ran);
}

TEST(ThreadPoolTest, ANonStdExceptionIsSurvivedToo) {
    ThreadPool pool(1);
    auto failing = pool.schedule([] { throw 42; });
    ASSERT_EQ(failing.wait_for(5s), std::future_status::ready);
    EXPECT_THROW(failing.get(), int);
    auto next = pool.schedule([] {});
    ASSERT_EQ(next.wait_for(5s), std::future_status::ready);
}
