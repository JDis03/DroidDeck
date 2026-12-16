package com.droiddeck.launcher.session

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * QF10. Player logs (HDR sessions, Mali-G1-Ultra): the game reached the screen on its display layer ('zero-copy: on at launch (HDR
 * session ...)', perf 'layer copy 343 ... base 342 black kept') while the session surface that PixelCopy reads was kept black, so every
 * Send-logs shot was the same 3 KB black JPEG over 85 minutes at 51.6 fps and triage read it as a black screen. While the picture is
 * on the display layer no copy is taken: one 'diag.shot_skipped' line says why, and no black file is stored.
 */
class ShotDisplayLayerTest {
    private class Session : ShotIo {
        var layer = false
        var copies = 0
        val stored = mutableListOf<String>()
        val skips = mutableListOf<String>()
        override fun enabled() = true
        override fun shown() = true
        override fun gameRunning() = true
        override fun copy(): Boolean { copies++; return true }
        override fun keep() {}
        override fun write(kind: String): Boolean { stored += kind; return true }
        override fun gameAppId(): Long? = 400L
        override fun focus(): ShotFocus? = ShotFocus(1, 400L, 4000L, overlay = false, keyboard = false)
        override fun focusNow(): ShotFocus? = ShotFocus(0, 400L, 4000L, overlay = false, keyboard = false)
        override fun displayLayer(): Boolean = layer
        override fun skipped(kind: String, why: String) { skips += "$kind: $why" }
    }

    private fun play(s: Session, seconds: Long): ShotCore {
        val core = ShotCore(s)
        var frames = 0
        var t = 0L
        while (t <= seconds * 1000) {
            frames += 7
            core.look(t, frames)
            t += DiagShots.HANG_TICK_MS
        }
        return core
    }

    @Test fun onTheDisplayLayerNoCopyNoFileOneSkipLine() {
        val s = Session().apply { layer = true }
        play(s, 300).stop(10_000)
        assertEquals("no screen copy while the picture is on the display layer", 0, s.copies)
        assertEquals("no (black) file stored", emptyList<String>(), s.stored)
        assertTrue(s.skips.toString(), s.skips.isNotEmpty())
        assertTrue(s.skips.toString(), s.skips.all { it.contains("display layer") })
        assertEquals("repeats dropped: one line", 1, s.skips.distinctBy { it.substringAfter(": ") }.size)
    }

    @Test fun offTheDisplayLayerShotsAreTakenAsBefore() {
        val s = Session()
        play(s, 300).stop(10_000)
        assertTrue("copies taken", s.copies > 0)
        assertTrue("shots stored: ${s.stored}", s.stored.isNotEmpty())
        assertTrue(s.skips.toString(), s.skips.none { it.contains("display layer") })
    }
}
