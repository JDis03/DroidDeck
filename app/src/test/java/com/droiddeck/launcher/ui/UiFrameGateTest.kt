package com.droiddeck.launcher.ui

import com.droiddeck.launcher.ui.UiFrameGate.Hold
import com.droiddeck.launcher.ui.UiFrameGate.Request
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class UiFrameGateTest {
    private fun pass(r: Request): Request.Pass = r as? Request.Pass ?: throw AssertionError("expected Pass, got $r")
    private fun held(r: Request): Request.Held = r as? Request.Held ?: throw AssertionError("expected Held, got $r")

    @Test fun aHealthyWindowNeverHolds() {
        val g = UiFrameGate(tracksGpu = true)
        var t = 0L
        repeat(200) { i ->
            val p = pass(g.request(layout = false, nowMs = t))
            val gen = p.registerCommit ?: throw AssertionError("frame $i must register its commit")
            pass(g.request(layout = true, nowMs = t + 1))           // merges into the scheduled frame
            g.onDraw(vsyncMs = t, nowMs = t + 2)
            assertNull(g.onCommit(gen, t + 4))
            assertNull(g.onGpuDone(t, t + 12))
            t += 8
        }
    }

    @Test fun requestsBeforeTheDrawMergeIntoOneFrame() {
        val g = UiFrameGate(tracksGpu = false)
        val first = pass(g.request(false, 0))
        assertNotNull(first.registerCommit)
        assertNull("one commit callback per frame", pass(g.request(false, 1)).registerCommit)
        assertNull(pass(g.request(true, 2)).registerCommit)
    }

    @Test fun aFrameNotYetCommittedHoldsTheNextOneAndReplaysItOnceOnCommit() {
        val g = UiFrameGate(tracksGpu = false)
        val gen = pass(g.request(false, 0)).registerCommit!!
        g.onDraw(0, 1)
        // The RenderThread is stuck in queueBuffer behind the GPU: no commit for 12 s. The HUD, a touch control and a
        // layout all ask for frames meanwhile.
        assertEquals(Hold.COMMIT, g.hold(500))
        held(g.request(false, 500)); held(g.request(false, 700)); held(g.request(true, 900)); held(g.request(false, 12_000))
        assertNull("nothing is released by a timer while the frame is unfinished", g.recheck(5_000))
        val replay = g.onCommit(gen, 12_283)!!
        assertTrue(replay.invalidate); assertTrue(replay.layout)
        assertEquals(4, replay.held); assertEquals(11_783, replay.heldMs); assertEquals(Hold.COMMIT, replay.reason)
        assertEquals(false, replay.valve)
        // The replay goes through as a new frame; the held state is gone (replayed once, not four times).
        assertNotNull(pass(g.request(false, 12_284)).registerCommit)
        assertNull(g.onCommit(gen, 12_290))
    }

    @Test fun theLastStateIsNeverLost() {
        val g = UiFrameGate(tracksGpu = false)
        val gen = pass(g.request(false, 0)).registerCommit!!
        g.onDraw(0, 1)
        held(g.request(false, 100))
        val replay = g.onCommit(gen, 9_000)
        assertNotNull("a held redraw is replayed", replay)
        assertTrue(replay!!.invalidate)
    }

    @Test fun aCommittedFrameNeverHoldsHoweverLateItsGpuWork() {
        // Its commit means the RenderThread is free again: the next frame's queueBuffer waits for this one's GPU work
        // on the RenderThread, never on the main thread, and the commit rule then holds the frame after it.
        val g = UiFrameGate(tracksGpu = true)
        assertNull(g.onGpuDone(-1, 0))                          // reports flow on this device
        val gen = pass(g.request(false, 0)).registerCommit!!
        g.onDraw(vsyncMs = 1_000, nowMs = 1_000)
        assertNull(g.onCommit(gen, 1_003))                      // queued; its GPU work then hangs
        assertEquals(Hold.NONE, g.hold(1_503))
        val gen2 = pass(g.request(false, 1_503)).registerCommit!!
        g.onDraw(1_510, 1_510)                                  // the RenderThread now waits in queueBuffer
        held(g.request(false, 1_600))
        val replay = g.onCommit(gen2, 13_000)!!
        assertEquals(Hold.COMMIT, replay.reason); assertEquals(false, replay.valve)
    }

    @Test fun holdsAreCountedForTheSessionLog() {
        val g = UiFrameGate(tracksGpu = false)
        assertEquals(UiFrameGate.Stats(0, 0, 0), g.stats)
        val gen = pass(g.request(false, 0)).registerCommit!!
        g.onDraw(0, 0)
        held(g.request(false, 10)); held(g.request(true, 20))
        assertTrue(g.holding)
        g.onCommit(gen, 40)
        val gen2 = pass(g.request(false, 50)).registerCommit!!
        g.onDraw(50, 50)
        held(g.request(false, 60))
        g.onCommit(gen2, 160)
        assertEquals(UiFrameGate.Stats(holds = 2, heldMs = 130, longestMs = 100), g.stats)
        assertEquals(false, g.holding)
    }

    @Test fun withoutGpuReportsOnlyTheCommitCounts() {
        val g = UiFrameGate(tracksGpu = true)                   // API 31+, but no report ever came
        val gen = pass(g.request(false, 0)).registerCommit!!
        g.onDraw(0, 0)
        g.onCommit(gen, 3)
        assertEquals(Hold.NONE, g.hold(10_000))
        val g2 = UiFrameGate(tracksGpu = false)                 // API 29-30
        val gen2 = pass(g2.request(false, 0)).registerCommit!!
        g2.onDraw(0, 0)
        g2.onCommit(gen2, 3)
        assertEquals(Hold.NONE, g2.hold(600))
    }

    @Test fun aLayoutOnlyRequestDoesNotStartATrackedFrame() {
        val g = UiFrameGate(tracksGpu = false)
        assertNull(pass(g.request(layout = true, nowMs = 0)).registerCommit)
        g.onDraw(0, 1)                                          // a traversal that may draw nothing on HWUI
        assertEquals("no commit is awaited for it", Hold.NONE, g.hold(5_000))
    }

    @Test fun aDrawThatDidNotComeFromHereIsNotAwaitedByCommit() {
        val g = UiFrameGate(tracksGpu = false)
        g.onDraw(0, 0)                                          // e.g. the window's own full redraw
        assertEquals(Hold.NONE, g.hold(1_000))
    }

    @Test fun aLostCommitStopsHoldingAfterItsSafetyLimit() {
        val g = UiFrameGate(tracksGpu = false, commitValveMs = 20_000)
        pass(g.request(false, 0)).registerCommit!!
        g.onDraw(0, 0)
        held(g.request(false, 100))
        assertNull(g.recheck(19_999))
        val replay = g.recheck(20_000)!!
        assertTrue(replay.valve)
    }

    @Test fun resetDropsEverythingInFlight() {
        val g = UiFrameGate(tracksGpu = false)
        val gen = pass(g.request(false, 0)).registerCommit!!
        g.onDraw(0, 0)
        held(g.request(false, 10))
        g.reset()
        assertEquals(Hold.NONE, g.hold(20))
        assertNull("a commit from before the reset changes nothing", g.onCommit(gen, 30))
        assertNotNull(pass(g.request(false, 40)).registerCommit)
    }

    @Test fun aCommitThatCameBeforeItsDrawIsNotAwaitedAgain() {
        val g = UiFrameGate(tracksGpu = false)
        val gen = pass(g.request(false, 0)).registerCommit!!
        assertNull(g.onCommit(gen, 1))                          // rode on an earlier HWUI frame
        g.onDraw(2, 2)
        assertEquals("no commit can come for this draw any more", Hold.NONE, g.hold(500))
    }
}
