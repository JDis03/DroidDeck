package com.droiddeck.launcher.session

import com.droiddeck.launcher.runtime.LinuxRuntime
import java.io.File
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

/** EXITSTART 2a: a player's Stop 5 s+ after a start with no frame leaves exit-diag/<app>-0-at-exit.txt ("the player stopped the
 *  session ..."). The game's Proton log of that run (games/<run>/steam-<app>.log) is the only place its Wine/DXVK lines are, and an
 *  earlier compact session dropped it. Like STALL-LOGS (299841b1c) only the newest run of that title comes along, each file cut
 *  to STALL_LOG_MAX_BYTES (1 MB, its start and its end), kept in the core; a failed start's runs stay at 4 MB. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class SessionLogShareStoppedRunTest {
    private val app get() = RuntimeEnvironment.getApplication()
    private val logs get() = LinuxRuntime.logDir(app)

    @After fun clean() {
        SessionLogShare.clear(app)
        logs.listFiles()?.forEach { it.deleteRecursively() }
    }

    private fun file(dir: File, name: String, bytes: Int) = File(dir, name).apply {
        parentFile?.mkdirs()
        writeBytes(ByteArray(bytes) { if (it % 100 == 99) '\n'.code.toByte() else 'y'.code.toByte() })
    }

    private val stopped = "4283291700 (GTA San Andreas): the player stopped the session 55 s after the start; no frame had been drawn (not counted against DroidDeck-Proton 11-11.10)\n"
    private val failed = "21690 (Resident Evil 5): a start that closed without showing a frame (2 in a row on droiddeck-proton-arm64)\n"

    private fun earlier(name: String, at: Long): File {
        val dir = File(logs, name).apply { mkdirs() }
        file(dir, "session.log", 3_000)
        File(dir, "exit-diag").apply { mkdirs() }
        File(dir, "exit-diag/4283291700-0-at-exit.txt").writeText(stopped)
        File(dir, "exit-diag/21690-2-at-exit.txt").writeText(failed)
        for (run in listOf("20261120-063000-aaaaaaaa-4283291700", "20261120-063900-bbbbbbbb-4283291700")) {
            file(dir, "games/$run/steam-4283291700.log", 3_000_000)
        }
        file(dir, "games/20261120-064000-cccccccc-21690/steam-21690.log", 3_000_000)
        dir.walkTopDown().forEach { it.setLastModified(at) }
        return dir
    }

    @Test fun aStoppedRunBringsItsNewestGameLogCutToOneMegabyteAndAFailedStartKeepsFourMegabytes() {
        val now = System.currentTimeMillis()
        val b = earlier("2026-11-20-01-steam", now - 2000)
        val s = File(logs, "2026-11-20-06-steam").apply { mkdirs() }
        file(s, "session.log", 1_000)
        s.walkTopDown().forEach { it.setLastModified(now - 1000) }
        val plan = SessionLogShare.plan(app, s, s.walkTopDown().filter { it.isFile }.toList(), null, soft = 20_000_000, hard = 32_000_000)
        val how = plan.sessions.associate { it.first.name to it.second }
        assertTrue(how.toString(), how.getValue(b.name).startsWith("compact"))
        val names = plan.entries.map { it.name }
        val newest = plan.entries.firstOrNull { it.name == "${b.name}/games/20261120-063900-bbbbbbbb-4283291700/steam-4283291700.log" }
        assertNotNull(names.toString(), newest)
        assertEquals(1L * 1024 * 1024, newest!!.keep)
        assertFalse(names.toString(), names.any { it.contains("063000-aaaaaaaa") })
        val failedLog = plan.entries.first { it.name == "${b.name}/games/20261120-064000-cccccccc-21690/steam-21690.log" }
        assertEquals(3_000_000L, failedLog.keep)
        assertTrue(names.toString(), "${b.name}/exit-diag/4283291700-0-at-exit.txt" in names)
    }
}
