package com.droiddeck.launcher.ui

import com.droiddeck.launcher.ui.UiFrameGate.Hold
import com.droiddeck.launcher.ui.UiFrameGate.Request
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * A healthy window must never hold a redraw. Android fires OnDraw for traversals that hand HWUI no frame (a layout-only
 * traversal: ViewRootImpl.draw dispatches OnDraw before it checks the dirty rect), and HWUI skips empty frames (it runs
 * the commit callbacks but reports no FrameMetrics). Neither gets a FrameMetrics report, so a missing report must never
 * hold the next frame. Only a frame the RenderThread has not committed may hold, and a FrameMetrics report for that
 * frame proves the RenderThread finished it even if its commit callback was lost.
 */
class UiFrameGateNoFalseHoldTest {
    private fun pass(r: Request): Request.Pass = r as? Request.Pass ?: throw AssertionError("expected Pass, got $r")

    /** One healthy tracked frame: request, draw, commit, FrameMetrics report. Returns the time after it. */
    private fun healthyFrame(g: UiFrameGate, t: Long): Long {
        val gen = pass(g.request(layout = false, nowMs = t)).registerCommit!!
        g.onDraw(vsyncMs = t, nowMs = t + 2)
        g.onCommit(gen, t + 4)
        g.onGpuDone(t, t + 12)
        return t + 16
    }

    @Test fun aLayoutOnlyTraversalNeverHoldsTheNextTap() {
        val g = UiFrameGate(tracksGpu = true)
        var t = 1_000L
        repeat(10) { t = healthyFrame(g, t) }
        pass(g.request(layout = true, nowMs = t))               // e.g. a text or size change with no new pixels
        g.onDraw(vsyncMs = t, nowMs = t + 1)                    // OnDraw fires; HWUI gets no frame; no report comes
        val tap = t + 479
        assertEquals("nothing is in flight on the RenderThread", Hold.NONE, g.hold(tap))
        assertNotNull("the next tab tap draws at once", pass(g.request(layout = false, nowMs = tap)).registerCommit)
    }

    @Test fun anEmptyFrameHwuiSkippedNeverHoldsTheNextTap() {
        val g = UiFrameGate(tracksGpu = true)
        var t = 1_000L
        repeat(10) { t = healthyFrame(g, t) }
        val gen = pass(g.request(layout = false, nowMs = t)).registerCommit!!
        g.onDraw(vsyncMs = t, nowMs = t + 1)
        g.onCommit(gen, t + 3)                                  // skipped as empty: committed, never reported
        val tap = t + 500
        assertEquals(Hold.NONE, g.hold(tap))
        pass(g.request(layout = false, nowMs = tap))
    }

    @Test fun aReportForTheHeldFrameEndsTheHoldEvenIfItsCommitWasLost() {
        val g = UiFrameGate(tracksGpu = true)
        var t = 1_000L
        repeat(3) { t = healthyFrame(g, t) }
        pass(g.request(layout = false, nowMs = t))
        g.onDraw(vsyncMs = t, nowMs = t + 1)
        assertEquals(Hold.COMMIT, g.hold(t + 5))
        g.request(layout = false, nowMs = t + 5)                // held: the RenderThread has not committed it yet
        val replay = g.onGpuDone(t, t + 20)                     // presented: the RenderThread is done with it
        assertNotNull("the held redraw is replayed when its frame is reported", replay)
        assertTrue(replay!!.invalidate)
        assertEquals(Hold.NONE, g.hold(t + 21))
    }
}
