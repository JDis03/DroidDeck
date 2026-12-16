package com.droiddeck.launcher.session

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * SHOT-FIX (Send-logs screenshots show the GAME WINDOW only). Replays real timelines on a fake screen: every copy takes what
 * the screen shows at that moment, every stored file is checked. a player log (test46, S10+, Portal): 'focused app: 400' 11:09:06, the game
 * quit at 11:12:35 ('focused app: 769' + 'Removing process ... gameID 400'), shots/exit-111243.jpg = Steam's library with the avatar,
 * clock and battery. Player uploads: Steam's overlay menu (a player log exit-134812, shot-141750; a player log exit-141800) and Steam's launch
 * splash (a player log shot-022009 on test43, a player log, a player log, a player log, a player log).
 */
class ShotGameOnlyTest {
    private enum class Screen(val app: Long?, val overlay: Boolean = false) {
        GAME(400), SPLASH(769), LIBRARY(769), OVERLAY(400, overlay = true), KEYBOARD(400, overlay = true), NOTHING(null)
    }

    /** A Steam session as the app sees it: what gamescope shows, whether the game's process lives, the compositor's frame count. */
    private class Session : ShotIo {
        var screen = Screen.LIBRARY
        var process = false
        var appId: Long? = 400L
        var on = true
        var visible = true
        var agent = true
        var seq = 0
        var frames = 0
        var duringCopy: (() -> Unit)? = null
        private var spare: Screen? = null
        private var held: Screen? = null
        val stored = mutableListOf<Pair<String, Screen>>()
        val skips = mutableListOf<String>()

        fun show(s: Screen) { if (s != screen) { screen = s; seq++ } }

        override fun enabled() = on
        override fun shown() = visible
        override fun gameRunning() = process
        override fun copy(): Boolean { duringCopy?.invoke(); duringCopy = null; spare = screen; return true } // the frame read is the one shown at its end
        override fun keep() { held = spare }
        override fun write(kind: String): Boolean { stored += kind to held!!; return true }
        override fun gameAppId(): Long? = appId
        override fun focus(): ShotFocus? = if (agent) ShotFocus(seq, screen.app, screen.app?.let { it * 10 }, screen.overlay, screen == Screen.KEYBOARD) else null
        override fun focusNow(): ShotFocus? = focus()?.copy(seq = 0, keyboard = false) // a direct answer: no seq, no keyboard
        override fun skipped(kind: String, why: String) { skips += "$kind: $why" }

        fun nonGame() = stored.filter { it.second != Screen.GAME }
    }

    /** Looks every 5 s from [phase] (as DiagShots.tick), frames move while anything animates; [at] says what happens at each time. */
    private fun run(s: Session, until: Long, phase: Long = 0, stopAtEnd: Boolean = true, at: (Long) -> Unit): ShotCore {
        val core = ShotCore(s)
        var t = phase
        while (t <= until) {
            at(t)
            if (s.screen != Screen.NOTHING) s.frames += 7
            core.look(t, s.frames)
            t += DiagShots.HANG_TICK_MS
        }
        if (stopAtEnd) core.stop(s.frames + 7)
        return core
    }

    /** a player log: the game plays from the first look, quits to Steam's library at [exit] (process and focus go together), the library stays. */
    private fun b8e2(exit: Long, phase: Long): Session {
        val s = Session()
        run(s, until = exit + 17_000, phase = phase) { t ->
            if (t >= exit) { s.process = false; s.show(Screen.LIBRARY) } else { s.process = true; s.show(Screen.GAME) }
        }
        return s
    }

    @Test fun mlB8e2TheGameQuitsToSteamsLibraryNoClockPhaseStoresTheLibrary() {
        var leaked = 0
        var runs = 0
        var gameExit = 0
        for (exit in 60_000L until 120_000L step 1_000L) for (phase in 0L until 5_000L step 1_000L) {
            val s = b8e2(exit, phase)
            runs++
            if (s.nonGame().isNotEmpty()) leaked++
            if (s.stored.any { it.first == "exit" && it.second == Screen.GAME }) gameExit++
        }
        assertEquals("runs that stored Steam's library out of $runs", 0, leaked)
        // the exit picture, when there is one, is the game's last kept copy (held, never saved before)
        assertTrue("exit pictures of the game: $gameExit", gameExit > 0)
    }

    @Test fun theOverlayMenuOverARunningGameIsNeverStored() {
        val s = Session()
        run(s, until = 200_000) { t ->
            s.process = t < 190_000
            s.show(when {
                t >= 190_000 -> Screen.LIBRARY
                t >= 100_000 -> Screen.OVERLAY // log T007: the Steam button menu open for 90 s, then "exit game" from it
                else -> Screen.GAME
            })
        }
        assertEquals(emptyList<Pair<String, Screen>>(), s.nonGame())
        assertTrue(s.skips.toString(), "shot: Steam's overlay is drawn over the game" in s.skips)
        assertEquals("one line per reason, not one per look", s.skips.size, s.skips.zipWithNext().count { it.first != it.second } + 1)
    }

    @Test fun steamsLaunchSplashWhileTheGamesProcessAlreadyRunsIsNeverStored() {
        val s = Session()
        run(s, until = 120_000) { t ->
            s.process = true
            s.show(if (t < 40_000) Screen.SPLASH else Screen.GAME) // log T008 shot-022009: the splash 5 s after the first frame
        }
        assertEquals(emptyList<Pair<String, Screen>>(), s.nonGame())
    }

    @Test fun normalInGameShotsAreStillTakenAndTheStopPictureIsTheGame() {
        val s = Session()
        run(s, until = 260_000) { s.process = true; s.show(Screen.GAME) }
        // first game check at 10 s = first frame; shots 5 s, 2 min 5 s, 4 min 5 s after it; the session stopped while it plays: exit
        assertEquals(listOf("shot", "shot", "shot", "exit"), s.stored.map { it.first })
        assertTrue(s.stored.all { it.second == Screen.GAME })
    }

    @Test fun theGameQuittingDuringTheCopyThrowsTheCopyAway() {
        val s = Session()
        val core = ShotCore(s)
        s.process = true
        s.show(Screen.GAME)
        var t = 0L
        while (t < 40_000) { s.frames += 7; core.look(t, s.frames); t += 5_000 }
        val before = s.stored.size
        // the next due copy (30 s after the first) reads Steam's library: the game's window went away while it was being read
        s.duringCopy = { s.process = false; s.show(Screen.LIBRARY) }
        s.frames += 7; core.look(45_000, s.frames)
        s.frames += 7; core.look(50_000, s.frames)
        s.frames += 7; core.look(55_000, s.frames)
        core.stop(s.frames + 7)
        assertEquals(emptyList<Pair<String, Screen>>(), s.nonGame())
        assertEquals(before, s.stored.size) // the held picture was saved already: no exit duplicate either
    }

    @Test fun noFocusReportOrNoAnswerFromTheAgentMeansNoPicture() {
        val s = Session().apply { agent = false }
        run(s, until = 200_000) { s.process = true; s.show(Screen.GAME) }
        assertEquals(emptyList<Pair<String, Screen>>(), s.stored)
        assertEquals(listOf("shot: no focus report from the guest agent"), s.skips)
    }

    @Test fun anotherAppOrSteamsKeyboardInFrontIsNotTheGame() {
        val s = Session()
        run(s, until = 60_000) { s.process = true; s.show(Screen.KEYBOARD) }
        assertEquals(emptyList<Pair<String, Screen>>(), s.stored)
        val t = Session().apply { appId = 401L } // gamescope focuses app 400, the running game is 401
        run(t, until = 60_000) { t.process = true; t.show(Screen.GAME) }
        assertEquals(emptyList<Pair<String, Screen>>(), t.stored)
        assertTrue(t.skips.toString(), t.skips.any { "app 400 has the focus, not the game (401)" in it })
        val u = Session().apply { appId = null } // AppId unreadable: any focused app but Steam's
        run(u, until = 60_000) { u.process = true; u.show(Screen.GAME) }
        assertTrue(u.stored.isNotEmpty() && u.stored.all { it.second == Screen.GAME })
    }

    @Test fun theFocusRules() {
        assertEquals(null, notTheGame(ShotFocus(1, 400, 4000, overlay = false, keyboard = false), 400))
        assertEquals("Steam has the focus, not the game", notTheGame(ShotFocus(1, 769, 1, false, false), 400))
        assertEquals("gamescope reports no focused app", notTheGame(ShotFocus(1, null, null, false, false), 400))
        assertEquals("Steam's overlay is drawn over the game", notTheGame(ShotFocus(1, 400, 1, true, false), 400))
        assertEquals("Steam's keyboard is drawn over the game", notTheGame(ShotFocus(1, 400, 1, false, true), null))
    }

    @Test fun theGamesAppIdFromTheReaperOrItsEnvironment() {
        fun z(vararg a: String) = a.joinToString("\u0000", postfix = "\u0000").toByteArray()
        assertEquals(400L, SteamGameProcess.appIdOf(z("reaper", "SteamLaunch", "AppId=400", "--", "proton", "waitforexitandrun"), null))
        assertEquals(2379780L, SteamGameProcess.appIdOf(z("proton", "waitforexitandrun", "Balatro.exe"), z("HOME=/root", "SteamAppId=2379780")))
        assertEquals(null, SteamGameProcess.appIdOf(z("proton", "waitforexitandrun", "x.exe"), z("SteamAppId=0")))
        assertEquals(null, SteamGameProcess.appIdOf(z("proton", "waitforexitandrun", "x.exe"), null))
    }
}
