/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

/* When the muxer should and should not end the stream.
 *
 * These two belong together: the first is the bug from issue #1161, where
 * releasing a finished source ended the whole pipeline, and the second is the
 * guard against over-correcting it into a muxer that never ends anything.
 *
 * The restart cases at the end are the same question for a source that
 * finished and then started over on its pad: it is no longer finished.
 */

#include "streammux_harness.h"

#include <gtest/gtest.h>

namespace {

/* Issue #1161: releasing a pad that has already reached EOS must not end the
 * stream for the sources that are still running. */
TEST(StreammuxEos, ReleasingAFinishedSourceDoesNotEndTheStream) {
    StreammuxHarness h;
    h.addSource(0);
    h.addSource(1);
    h.start();

    for (int i = 0; i < 5; i++) {
        h.push(0, i * StreammuxHarness::kFrameDuration);
        h.push(1, i * StreammuxHarness::kFrameDuration);
    }
    ASSERT_TRUE(h.waitFor([&] { return h.outputCount() >= 4; }));

    /* Source 0 finishes and the application takes its pad away. */
    h.pushEos(0);
    h.releaseSource(0);

    /* Let the queues drain. The muxer only decides whether the stream is over
     * when it has nothing left to batch, so a test that keeps pushing never
     * reaches the decision it is trying to check. */
    guint settled = 0;
    ASSERT_TRUE(h.waitFor([&] {
        guint now = h.outputCount();
        if (now == settled)
            return true;
        settled = now;
        return false;
    }));

    EXPECT_EQ(h.srcEventCount(GST_EVENT_EOS), 0u) << "the muxer ended the stream while a source was still running";

    /* And it has to still be working, not merely quiet. */
    for (int i = 5; i < 15; i++)
        h.push(1, i * StreammuxHarness::kFrameDuration);
    EXPECT_TRUE(h.waitFor([&] { return h.outputCount() > settled; })) << "the surviving source stopped being delivered";
    EXPECT_EQ(h.srcEventCount(GST_EVENT_EOS), 0u);
    EXPECT_FALSE(h.sawErrorOnBus());
}

/* The mirror image: once every source really has finished, EOS has to go out,
 * or a pipeline built on this element would never shut down. */
TEST(StreammuxEos, StreamEndsWhenEverySourceHasFinished) {
    StreammuxHarness h;
    h.addSource(0);
    h.addSource(1);
    h.start();

    for (int i = 0; i < 5; i++) {
        h.push(0, i * StreammuxHarness::kFrameDuration);
        h.push(1, i * StreammuxHarness::kFrameDuration);
    }
    h.pushEos(0);
    h.pushEos(1);

    EXPECT_TRUE(h.waitFor([&] { return h.srcEventCount(GST_EVENT_EOS) > 0; }))
        << "every source finished but the muxer never ended the stream";
    EXPECT_FALSE(h.sawErrorOnBus());
}

/* A source that finishes before it ever reported caps leaves the muxer unable
 * to negotiate. It still has to end the stream properly rather than pushing a
 * bare EOS onto a pad downstream has never been told anything about. */
TEST(StreammuxEos, EndingWithoutCapsStillSendsTheOpeningEvents) {
    StreammuxHarness h;
    h.addSource(0);
    h.addSource(1);
    h.start();

    h.pushEos(0);
    h.pushEos(1);

    ASSERT_TRUE(h.waitFor([&] { return h.srcEventCount(GST_EVENT_EOS) > 0; }));
    EXPECT_GE(h.srcEventCount(GST_EVENT_SEGMENT), 1u);

    /* It has to be the muxer's own stream-start. Seeing any stream-start
     * proves nothing: a source's own used to be forwarded straight through,
     * which left downstream holding an id for one of the inputs rather than
     * for the stream the muxer presents. */
    EXPECT_TRUE(h.sawOwnStreamStart()) << "the stream ended without the muxer ever identifying it";
}

/* A source that finished and was then restarted on the same pad begins a new
 * stream there, and is live again. It used to stay marked as finished, so
 * when the other source finished as well the muxer ended the stream while
 * the restarted one was still delivering. */
TEST(StreammuxEos, ASourceRestartedAfterEosKeepsTheStreamGoing) {
    const GstClockTime frame = StreammuxHarness::kFrameDuration;
    StreammuxHarness h;
    h.addSource(0);
    h.addSource(1);
    h.start();

    h.push(0, 0);
    h.push(1, 0);
    ASSERT_TRUE(h.waitFor([&] { return h.outputCount() == 2; }));

    h.pushEos(0);
    h.push(1, frame);
    ASSERT_TRUE(h.waitFor([&] { return h.outputCount() == 3; }));

    h.restartSource(0);
    h.push(0, 2 * frame);
    h.push(1, 2 * frame);
    ASSERT_TRUE(h.waitFor([&] { return h.outputCount() == 5; }));

    /* Source 1 finishes; the restarted source 0 carries on alone. */
    h.pushEos(1);
    for (int i = 3; i < 8; i++)
        h.push(0, i * frame);

    EXPECT_TRUE(h.waitFor([&] { return h.outputCount() == 10; }))
        << "the restarted source stopped being delivered after " << h.outputCount() - 5 << " of 5 buffers";
    EXPECT_EQ(h.srcEventCount(GST_EVENT_EOS), 0u) << "the muxer ended the stream while a restarted source was running";
    EXPECT_FALSE(h.sawErrorOnBus());
}

/* A restarted source is waited for again like any live one, rather than
 * batched only when it happens to have something queued. Container mode, so
 * that a batch sent without it shows up as an extra output buffer. */
TEST(StreammuxEos, ASourceRestartedAfterEosIsWaitedForAgain) {
    const GstClockTime frame = StreammuxHarness::kFrameDuration;
    StreammuxHarness h("container");
    g_object_set(h.mux(), "max-wait-time", (guint64)(2 * GST_SECOND), nullptr);
    h.addSource(0);
    h.addSource(1);
    h.start();

    h.push(0, 0);
    h.push(1, 0);
    ASSERT_TRUE(h.waitFor([&] { return h.outputCount() == 1; }));

    h.pushEos(0);
    h.push(1, frame);
    ASSERT_TRUE(h.waitFor([&] { return h.outputCount() == 2; }));

    /* The restarted source delivers first, so this batch is held for source 1
     * and both go out together whatever state source 0 is in. */
    h.restartSource(0);
    h.push(0, 2 * frame);
    g_usleep(50 * 1000);
    h.push(1, 2 * frame);
    ASSERT_TRUE(h.waitFor([&] { return h.outputCount() == 3; }));

    /* Now source 1's next frame arrives well before source 0's. The batch has
     * to be still waiting for source 0 in between. */
    h.push(1, 3 * frame);
    g_usleep(50 * 1000);
    EXPECT_EQ(h.outputCount(), 3u) << "the batch went out without waiting for the restarted source";
    h.push(0, 3 * frame);
    EXPECT_TRUE(h.waitFor([&] { return h.outputCount() == 4; }));
}

} // namespace
