package com.droiddeck.launcher.session

import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

/**
 * F9 (S10+ 11-08, HELP-TRACKER H100, sessions 2026-11-08-68/69): Sekiro's first launch on a fresh prefix. Steam ran its install-script
 * evaluator under the reaper ("reaper SteamLaunch AppId=814380 Install=1 -- ... proton run iscriptevaluator.exe ..."), which the app
 * took for the game (app.log 18:36:00.955 'game 814380 started'); it ended at ~18:36:03, Steam then waited on its shader-cache prompt
 * (console_log 'LaunchApp waiting for user response to ProcessingShaderCache'), and 10 s later (18:36:15) the app asked the client to
 * exit: the game never started. The second launch worked. Steam's own pre-launch helpers are not the game.
 */
class GameExitWatchTest {
    @get:Rule val tmp = TemporaryFolder()

    private fun cmd(vararg a: String) = a.joinToString("\u0000").toByteArray()

    private val evaluator = cmd("/root/.local/share/Steam/steamrtarm64/reaper", "SteamLaunch", "AppId=814380", "Install=1", "--",
        "/root/.local/share/Steam/compatibilitytools.d/droiddeck-proton-arm64/droiddeck-proton", "run",
        "/root/.local/share/Steam/legacycompat/iscriptevaluator.exe", "legacycompat\\evaluatorscript_814380.vdf")
    private val evaluatorProton = cmd("python3", "/root/.local/share/Steam/compatibilitytools.d/droiddeck-proton-arm64/proton", "run",
        "/root/.local/share/Steam/legacycompat/iscriptevaluator.exe", "legacycompat\\evaluatorscript_814380.vdf")
    private val serviceHelper = cmd("/root/.local/share/Steam/steamrtarm64/reaper", "SteamLaunch", "AppId=8190", "--", "proton", "run",
        "/root/.local/share/Steam/legacycompat/steamservice.exe", "/runfunc")
    private val game = cmd("/root/.local/share/Steam/steamrtarm64/reaper", "SteamLaunch", "AppId=814380", "--",
        "/root/.local/share/Steam/compatibilitytools.d/droiddeck-proton-arm64/droiddeck-proton", "waitforexitandrun",
        "/root/.local/share/Steam/steamapps/common/Sekiro/sekiro.exe")

    @Test fun steamsPreLaunchHelpersAreNotTheGame() {
        assertFalse(SteamGameProcess.matches(evaluator))
        assertFalse(SteamGameProcess.matches(evaluatorProton))
        assertFalse(SteamGameProcess.matches(serviceHelper))
        assertTrue(SteamGameProcess.matches(game))
        assertTrue(SteamGameProcess.matches(cmd("python3", "proton", "waitforexitandrun", "game.exe")))
    }

    @Test fun theSekiroFirstLaunchIsNotEndedBeforeTheGameStarts() {
        val proc = File(tmp.root, "proc").apply { mkdirs() }
        fun at(pid: Int, c: ByteArray?) {
            val d = File(proc, "$pid")
            if (c == null) d.deleteRecursively() else { d.mkdirs(); File(d, "cmdline").writeBytes(c) }
        }
        val w = GameExitWatch(startTimeoutMs = 20 * 60_000L, graceMs = 10_000L)
        val actions = mutableListOf<Pair<Long, GameExitWatch.Action>>()
        fun poll(t: Long) { w.feed(t, SteamGameProcess.running(proc)).takeIf { it != GameExitWatch.Action.NONE }?.let { actions += t to it } }
        // queued 18:35:58.943 = 0; evaluator 18:35:59-18:36:03; Steam waits on its shader-cache prompt; polled every 2 s
        at(4056, evaluator); at(4057, evaluatorProton)
        for (t in 0L..4_000L step 2_000L) poll(t)
        at(4056, null); at(4057, null)
        for (t in 6_000L..60_000L step 2_000L) poll(t)
        assertEquals(emptyList<Pair<Long, GameExitWatch.Action>>(), actions)
        // the player answers the prompt: the game runs 2 min, then quits; the client is asked to exit 10 s later
        at(5000, game)
        for (t in 62_000L..180_000L step 2_000L) poll(t)
        assertEquals(listOf(62_000L to GameExitWatch.Action.STARTED), actions)
        at(5000, null)
        for (t in 182_000L..200_000L step 2_000L) poll(t)
        // the first CLOSED is when the app acts (its thread ends there)
        val closed = actions.first { it.second == GameExitWatch.Action.CLOSED }
        assertTrue(closed.toString(), closed.first in 192_000L..194_000L)
    }

    @Test fun aLaunchThatNeverStartsStopsWatching() {
        val w = GameExitWatch(startTimeoutMs = 60_000L, graceMs = 10_000L)
        assertEquals(GameExitWatch.Action.NONE, w.feed(0, false))
        assertEquals(GameExitWatch.Action.GAVE_UP, w.feed(61_000, false))
    }
}
