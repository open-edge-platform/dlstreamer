/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#pragma once

#include "inference_backend/logger.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>

namespace InferenceBackend {

// Decides whether a wait inside a model instance - for a free infer request, for a free pre-processing image, for the
// requests in flight on Flush(), for the oldest frame of an element - has become a hang. The instance is stalled when
// nothing has completed for kTimeout and no frame of the instance has been stuck in a push downstream for longer than
// kBlockedPush. A push that blocks (a sink in PAUSED, an appsink the application does not read) holds requests and
// images for as long as the application wants: that is back-pressure, and the wait must simply continue. Only a
// request that never completes while nothing is blocked is reported (issue #1240). One monitor per model instance,
// shared by the backend, its pools and the elements pushing its frames.
//
// Known limitations, both on the side of not reporting (a blocked push is common and legitimate, a lost request is
// rare): the push state is per instance, so while any element sharing the instance has a push blocked downstream, a
// request of another element that really never completes is not reported either; the instance keeps serving the
// others, and the condition is logged once it has lasted kTimeout. And every push longer than kBlockedPush restarts
// the windows, so downstream that regularly takes seconds per buffer (a paced sink below 1 fps, a network sink with
// periodic congestion) keeps a lost request of the instance from ever being reported.
//
// `ClockT` is a parameter so that tests can drive time by hand.
template <class ClockT>
class BasicStallMonitor {
  public:
    using Clock = ClockT;
    using TimePoint = typename Clock::time_point;
    static constexpr std::chrono::seconds kTimeout{30};
    // A push that lasts longer than this is blocked downstream, not merely slow: while it lasts nothing of the
    // instance is reported, and ages are measured from its end afterwards.
    static constexpr std::chrono::seconds kBlockedPush{1};

    // A request completed or failed (its slot came back): the backend made progress. Clears a confirmed stall.
    // A push ending is not progress of the backend (a frame reported as failed is pushed too); a push that was blocked
    // is accounted separately, see BlockedPushEnd().
    void Progress() {
        last_progress_.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
        stalled_.store(false, std::memory_order_relaxed);
    }

    // A frame of the instance is being pushed downstream; the returned time is handed back to PushEnd().
    TimePoint PushBegin() {
        const auto now = Clock::now();
        std::lock_guard<std::mutex> guard(pushes_mutex_);
        pushes_.insert(now);
        return now;
    }

    void PushEnd(TimePoint began) {
        const auto now = Clock::now();
        if (now - began > kBlockedPush)
            blocked_push_end_.store(now.time_since_epoch().count(), std::memory_order_relaxed);
        std::lock_guard<std::mutex> guard(pushes_mutex_);
        const auto it = pushes_.find(began);
        if (it != pushes_.end())
            pushes_.erase(it);
        if (pushes_.empty())
            push_warned_ = false;
    }

    // Age of the oldest push in flight, zero when there is none.
    typename Clock::duration OldestPushAge() const {
        std::lock_guard<std::mutex> guard(pushes_mutex_);
        return pushes_.empty() ? typename Clock::duration{0} : Clock::now() - *pushes_.begin();
    }

    // A push of the instance has been blocked downstream for longer than kBlockedPush. A push in flight for less than
    // that is ordinary delivery and must not suspend anything: otherwise a thread woken while another one pushes
    // (the pushing thread releases the output lock around the push) would never see the instance as stalled.
    bool PushBlocked() const {
        return OldestPushAge() > kBlockedPush;
    }

    // The backend reports every inference request it starts and, on entry of the completion callback, every one
    // that finished - before anything that may block, so that a request whose results merely wait for a push is not
    // taken for a running one. `id` identifies the request (its slot).
    void RequestStarted(const void *id) {
        std::lock_guard<std::mutex> guard(requests_mutex_);
        running_[id] = Clock::now();
    }

    void RequestFinished(const void *id) {
        std::lock_guard<std::mutex> guard(requests_mutex_);
        running_.erase(id);
    }

    // True when a request has been running for kTimeout (since its start or since the end of the last blocked push,
    // whichever is later) and no push is blocked. The age of a request is meaningful only while nothing of the
    // instance is blocked downstream: completions wait behind a blocked push.
    bool RequestStuck() const {
        if (PushBlocked())
            return false;
        const auto floor = BlockedPushEnd();
        const auto now = Clock::now();
        std::lock_guard<std::mutex> guard(requests_mutex_);
        for (const auto &entry : running_)
            if (now - std::max(entry.second, floor) > kTimeout)
                return true;
        return false;
    }

    // True when nothing is blocked downstream and every request still running is older than kTimeout: whatever is
    // in flight will not complete on its own, so a Flush() that waits for it would only hold up the other streams of
    // the instance. False without running requests (results may still be on their way through the callbacks).
    bool OnlyStuckRequestsRunning() const {
        if (PushBlocked())
            return false;
        const auto floor = BlockedPushEnd();
        const auto now = Clock::now();
        std::lock_guard<std::mutex> guard(requests_mutex_);
        if (running_.empty())
            return false;
        for (const auto &entry : running_)
            if (now - std::max(entry.second, floor) <= kTimeout)
                return false;
        return true;
    }

    // End of the last push that was blocked downstream (the epoch when there was none): a frame queued before it has
    // legitimately waited for all of it, so its age is counted from here.
    TimePoint BlockedPushEnd() const {
        return TimePoint{typename Clock::duration(blocked_push_end_.load(std::memory_order_relaxed))};
    }

    // True when a wait started at `since` has seen no progress for kTimeout - counted from the end of the last
    // blocked push, if later - and no push is blocked, or when a stall has already been confirmed and nothing has
    // completed since (so that the teardown of a stalled instance does not wait for the timeout again at every step).
    bool Stalled(TimePoint since) const {
        if (PushBlocked())
            return false;
        if (stalled_.load(std::memory_order_relaxed))
            return true;
        const TimePoint last{typename Clock::duration(last_progress_.load(std::memory_order_relaxed))};
        return Clock::now() - std::max({since, last, BlockedPushEnd()}) > kTimeout;
    }

    // A stall of the whole instance has been confirmed by a wait that gave up: nothing completed for kTimeout. Not for
    // a single request that never completes while the instance serves the others (see RequestStuck()): that must
    // not fail every waiter of the instance.
    void MarkStalled() {
        stalled_.store(true, std::memory_order_relaxed);
    }

    // Waits on `cv` (with `lock` held, released while waiting) until pred() holds. Returns false, with pred() still
    // false, once the instance is stalled; the stall is then remembered (see Stalled()).
    template <class Pred>
    bool Wait(std::condition_variable &cv, std::unique_lock<std::mutex> &lock, Pred pred) {
        const auto since = Clock::now();
        while (!pred()) {
            cv.wait_for(lock, std::chrono::seconds(1));
            if (pred())
                break;
            if (Stalled(since)) {
                MarkStalled();
                return false;
            }
            WarnIfPushBlocked();
        }
        return true;
    }

  private:
    // Logged once per period of blocked pushes, so that a suspended stall detection is visible in the log.
    void WarnIfPushBlocked() {
        if (OldestPushAge() <= kTimeout)
            return;
        {
            std::lock_guard<std::mutex> guard(pushes_mutex_);
            if (push_warned_)
                return;
            push_warned_ = true;
        }
        GVA_WARNING("A push of this model instance has been blocked downstream for more than %ld s; its waits are not "
                    "bounded while the push lasts",
                    static_cast<long>(kTimeout.count()));
    }

    std::atomic<typename Clock::rep> last_progress_{0};
    std::atomic<typename Clock::rep> blocked_push_end_{0};
    std::atomic<bool> stalled_{false};
    mutable std::mutex pushes_mutex_;
    std::multiset<TimePoint> pushes_; // start times of the pushes in flight
    bool push_warned_ = false;        // under pushes_mutex_
    mutable std::mutex requests_mutex_;
    std::map<const void *, TimePoint> running_;
};

using StallMonitor = BasicStallMonitor<std::chrono::steady_clock>;

} // namespace InferenceBackend
