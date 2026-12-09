/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

/* How batch time behaves when sources misbehave.
 *
 * Every case is driven by timestamps the test chooses, so what is being
 * checked is visible in the test rather than inferred from a measurement. Each
 * one also arranges the moment it needs: these faults only show up when a
 * particular pad is the only one with anything queued, which does not happen
 * by itself if the test keeps every source fed.
 */

#include "streammux_harness.h"

#include <gtest/gtest.h>

namespace {

constexpr GstClockTime kFrame = StreammuxHarness::kFrameDuration;

/* Wait until the muxer has nothing left to push, so the next buffer pushed is
 * the only one it can choose from. */
void drain(StreammuxHarness &h) {
    guint settled = 0;
    ASSERT_TRUE(h.waitFor([&] {
        guint now = h.outputCount();
        if (now == settled && now > 0)
            return true;
        settled = now;
        return false;
    }));
}

/* Batch time must not go backwards. A source that goes quiet and then delivers
 * its arrears used to pull the anchor back behind the batch already pushed --
 * and in container mode the anchor is the output buffer's PTS, so that reached
 * downstream as time running backwards. */
TEST(StreammuxBatching, BatchTimestampsNeverGoBackwards) {
    StreammuxHarness h("container");
    h.addSource(0);
    h.addSource(1);
    h.start();

    for (int i = 0; i < 5; i++) {
        h.push(0, i * kFrame);
        h.push(1, i * kFrame);
    }
    drain(h);

    /* Source 1 alone moves the batch on, so the anchor follows it. */
    for (int i = 5; i < 12; i++)
        h.push(1, i * kFrame);
    drain(h);

    /* Source 0 then delivers frames that are behind the batch already pushed,
     * but by less than pts-tolerance. That margin matters: anything further
     * behind was already being discarded on arrival, so it never reached the
     * anchor and never showed this. These are late enough to move batch time
     * backwards and close enough to slip through. */
    const GstClockTime last = 11 * kFrame;
    const GstClockTime margin = 10 * GST_MSECOND; /* default pts-tolerance is 20 ms */
    for (int i = 0; i < 6; i++)
        h.push(0, last - margin + i * kFrame);
    drain(h);

    const auto &seen = h.batchPtsSeen();
    ASSERT_GE(seen.size(), 2u);
    for (size_t i = 1; i < seen.size(); i++)
        EXPECT_GE(seen[i], seen[i - 1]) << "batch " << i << " is timestamped before the one before it (" << seen[i]
                                        << " < " << seen[i - 1] << ")";
}

/* One buffer with an absurd timestamp used to become the anchor and leave
 * every later buffer looking stale, so the element went quiet for good -- and
 * silently, since the batching loop is also where it would have noticed.
 *
 * For the stray buffer to become the anchor it has to be the only thing
 * queued, so the test drains first and pushes it on its own. */
TEST(StreammuxBatching, AStrayFutureTimestampDoesNotSilenceTheElement) {
    StreammuxHarness h;
    h.addSource(0);
    h.addSource(1);
    h.start();

    for (int i = 0; i < 10; i++) {
        h.push(0, i * kFrame);
        h.push(1, i * kFrame);
    }
    drain(h);

    guint before = h.outputCount();
    h.push(0, 3600 * GST_SECOND); /* an hour ahead, and alone */
    ASSERT_TRUE(h.waitFor([&] { return h.outputCount() > before; })) << "the stray buffer was never pushed";

    before = h.outputCount();
    for (int i = 10; i < 40; i++) {
        h.push(0, i * kFrame);
        h.push(1, i * kFrame);
    }

    EXPECT_TRUE(h.waitFor([&] { return h.outputCount() > before + 20; }))
        << "output stopped after one stray timestamp (" << h.outputCount() - before << " buffers since)";
}

/* sync-mode=first-pts rebases each source to zero. An RTSP source that
 * reconnects starts its timestamps over, and the rebase has to continue the
 * normalized timeline rather than restart it -- a source that drops back to
 * zero while the others are seconds ahead is discarded as late, for good.
 *
 * Counted per branch, because what has to be shown is that *this* source comes
 * back, not that the muxer is still producing something. */
TEST(StreammuxBatching, ASourceSurvivesItsTimelineRestarting) {
    StreammuxHarness h("passthrough", /*with_demux=*/true);
    gst_util_set_object_arg(G_OBJECT(h.mux()), "sync-mode", "first-pts");
    h.addSource(0);
    h.addSource(1);
    h.addBranch(0);
    h.addBranch(1);
    h.start();

    const GstClockTime far = 40 * GST_SECOND; /* source 0 starts well into its own timeline */
    for (int i = 0; i < 20; i++) {
        h.push(0, far + i * kFrame);
        h.push(1, i * kFrame);
    }
    ASSERT_TRUE(h.waitFor([&] { return h.branchCount(0) >= 10; }));
    guint before = h.branchCount(0);

    /* Source 0 reconnects: timestamps from zero again, DISCONT on the first. */
    h.push(0, 0, GST_BUFFER_FLAG_DISCONT);
    for (int i = 1; i < 30; i++) {
        h.push(0, i * kFrame);
        h.push(1, (20 + i) * kFrame);
    }

    EXPECT_TRUE(h.waitFor([&] { return h.branchCount(0) > before + 10; }))
        << "the reconnected source delivered only " << h.branchCount(0) - before << " frames after restarting";
}

/* A pad whose queue head cannot join the batch must not hold it. Only heads
 * are collected and the wait only adds buffers behind them, so waiting for
 * such a pad cannot change the batch. Free-running cameras hit this all the
 * time: their frame phases are arbitrary, and three sources a quarter of a
 * frame apart do not fit in one tolerance window. Waiting for the one that
 * does not fit used to hold every batch for the full max-wait-time. */
TEST(StreammuxBatching, AHeadThatCannotJoinTheBatchDoesNotHoldIt) {
    StreammuxHarness h;
    g_object_set(h.mux(), "pts-tolerance", (guint64)(10 * GST_MSECOND), "max-wait-time", (guint64)(2 * GST_SECOND),
                 nullptr);
    for (guint i = 0; i < 3; i++)
        h.addSource(i);
    h.start();

    /* Sources 0 and 1 are 8 ms apart, and so are 1 and 2, which puts 0 and 2
     * 16 ms apart: no 10 ms window holds all three. */
    constexpr int kFrames = 10;
    const GstClockTime step = 8 * GST_MSECOND;
    for (int f = 0; f < kFrames; f++)
        for (guint i = 0; i < 3; i++)
            h.push(i, f * kFrame + i * step);

    /* Every buffer but the very last: that one is alone in the final batch,
     * which rightly waits for the two sources that have nothing left queued.
     * Holding each batch for max-wait-time would take kFrames x 2 s. */
    const guint expected = 3 * kFrames - 1;
    EXPECT_TRUE(h.waitFor([&] { return h.outputCount() >= expected; }, 1500))
        << "only " << h.outputCount() << " of " << expected << " buffers within 1.5 s";
}

/* A source that had nothing queued when the anchor was chosen can then
 * deliver a frame from before that anchor. Built around the later anchor,
 * the batch cannot take it, and once that batch is out the frame is behind
 * it and gets discarded as stale -- lost, although nothing was wrong with
 * it. Offline sources at different rates hit this constantly, since the
 * faster one is often briefly empty. */
TEST(StreammuxBatching, AFrameFromBeforeTheAnchorIsNotLost) {
    StreammuxHarness h;
    g_object_set(h.mux(), "max-wait-time", (guint64)(2 * GST_SECOND), nullptr);
    h.addSource(0);
    h.addSource(1);
    h.start();

    h.push(0, 0);
    h.push(1, 0);
    ASSERT_TRUE(h.waitFor([&] { return h.outputCount() == 2; }));

    /* Source 1 runs ahead; let the muxer anchor on it while source 0 is
     * empty, then deliver source 0's frames, the first two from before it. */
    h.push(1, 3 * kFrame);
    g_usleep(50 * 1000);
    for (int f = 1; f <= 3; f++)
        h.push(0, f * kFrame);

    EXPECT_TRUE(h.waitFor([&] { return h.outputCount() == 6; }, 1500))
        << h.outputCount() - 2 << " of 4 buffers came out after the first batch";
}

/* What a batch still waits for: a pad with nothing queued yet, since its next
 * buffer may belong in this batch. Container mode, so that one batch is one
 * output buffer and a batch sent without the late source shows up as an
 * extra one. */
TEST(StreammuxBatching, APadWithNothingQueuedIsStillWaitedFor) {
    StreammuxHarness h("container");
    g_object_set(h.mux(), "max-wait-time", (guint64)(2 * GST_SECOND), nullptr);
    h.addSource(0);
    h.addSource(1);
    h.start();

    /* One batch first, so both pads have caps and the muxer has negotiated:
     * until then nothing goes out anyway, waited for or not. */
    h.push(0, 0);
    h.push(1, 0);
    ASSERT_TRUE(h.waitFor([&] { return h.outputCount() == 1; }));

    /* Source 1's next frame arrives 100 ms after source 0's. */
    h.push(0, kFrame);
    g_usleep(100 * 1000);
    h.push(1, kFrame);
    ASSERT_TRUE(h.waitFor([&] { return h.outputCount() >= 2; }));

    /* A batch sent without source 1 would be followed by one with it alone. */
    g_usleep(100 * 1000);
    EXPECT_EQ(h.outputCount(), 2u) << "the batch went out without the late source";
}

} // namespace
