package com.droiddeck.launcher.session

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * A player log (KOTOR 2, 208580, 0.5.6): the game's process drew its first frame behind Steam's splash, the 5 s shot was skipped
 * ('diag.shot_skipped ... Steam has the focus, not the game'), gamescope then focused the game for 20 s with its window still (no
 * frame counted: no periodic copy is taken while nothing moves), focus went back to Steam and the game exited 30 s later: no exit
 * picture at all, and nothing said what the game's window was. Now a copy is taken once each time the game's window gets the focus
 * (still frames or not, once its first frame is FIRST_SHOT_MS old), it is the held picture the exit shot writes when the game loses
 * the focus before it exits, and the game window's title and size at that last copy are logged with the exit.
 */
class ShotFocusExitTest {
    private enum class Screen(val app: Long?) { STEAM(769), GAME(208580), NOTHING(null) }

    private class Session : ShotIo {
        var screen = Screen.STEAM
        var process = false
        var seq = 0
        var frames = 0
        private var spare: Screen? = null
        private var held: Screen? = null
        val stored = mutableListOf<Pair<String, Screen>>()
        val notes = mutableListOf<Pair<String, Map<String, Any?>>>()

        fun show(s: Screen) { if (s != screen) { screen = s; seq++ } }

        override fun enabled() = true
        override fun shown() = true
        override fun gameRunning() = process
        override fun copy(): Boolean { spare = screen; return true }
        override fun keep() { held = spare }
        override fun write(kind: String): Boolean { stored += kind to held!!; return true }
        override fun gameAppId(): Long? = 208580L
        override fun focus(): ShotFocus? = ShotFocus(seq, screen.app, screen.app?.let { it * 10 }, false, false,
            title = if (screen == Screen.GAME) "Star Wars: Knights of the Old Republic II" else "Steam", width = 1280, height = 720)
        override fun focusNow(): ShotFocus? = focus()?.copy(seq = 0)
        override fun skipped(kind: String, why: String) {}
        override fun note(event: String, fields: Map<String, Any?>) { notes += event to fields }
    }

    /** One look every 5 s; Steam's UI animates (frames move), the game's window stays still. */
    private fun kotor2(s: Session, focusAt: Long = 15_000, focusUntil: Long = 35_000, exitAt: Long = 65_000, until: Long = 80_000): ShotCore {
        val core = ShotCore(s)
        var t = 0L
        while (t <= until) {
            s.process = t < exitAt
            s.show(if (t in focusAt until focusUntil) Screen.GAME else Screen.STEAM)
            if (s.screen == Screen.STEAM) s.frames += 7 // only Steam draws
            core.look(t, s.frames)
            t += DiagShots.HANG_TICK_MS
        }
        core.stop(s.frames)
        return core
    }

    @Test fun theLastPictureWithTheGameFocusedIsTheExitShot() {
        val s = Session()
        kotor2(s)
        assertEquals(listOf("exit" to Screen.GAME), s.stored)
    }

    @Test fun theGameWindowsTitleAndSizeAreLoggedWithTheExit() {
        val s = Session()
        kotor2(s)
        val window = s.notes.filter { it.first == "diag.game_window" }
        assertEquals(window.toString(), 1, window.size)
        val f = window.single().second
        assertEquals("Star Wars: Knights of the Old Republic II", f["title"])
        assertEquals(1280, f["width"])
        assertEquals(720, f["height"])
        assertEquals(208580L, f["app"])
        assertTrue(f.toString(), (f["focus_lost_before_exit"] as Boolean))
    }

    @Test fun aGameThatNeverHadTheFocusStoresNothing() {
        val s = Session()
        kotor2(s, focusAt = 1_000_000, focusUntil = 1_000_000)
        assertEquals(emptyList<Pair<String, Screen>>(), s.stored)
    }

    @Test fun oneFocusCopyPerFocusNotOnePerLook() {
        val s = Session()
        var copies = 0
        val counting = object : ShotIo by s {
            override fun copy(): Boolean { copies++; return s.copy() }
        }
        val core = ShotCore(counting)
        var t = 0L
        while (t <= 200_000) {
            s.process = true
            s.show(if (t >= 15_000) Screen.GAME else Screen.STEAM)
            if (s.screen == Screen.STEAM) s.frames += 7
            core.look(t, s.frames)
            t += DiagShots.HANG_TICK_MS
        }
        assertEquals("a still game window focused for 185 s: one copy", 1, copies)
    }
}
