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

/** A diagnostic launch (droiddeck-game-env take_exit_diag) keeps the player's own PROTON_LOG_DIR when the per-game logs are on, so
 *  its Proton log lands in games/<run>/steam-<app>.log, not in exit-diag/. An earlier session sent compact (or core only) dropped
 *  games/ and with it the one log the diagnostic launch ran for (a player's test74 upload: a game closed 64 s after its start on
 *  a diagnostic launch, the session came compact, no Proton log). Such a run's games/<run> files come along like exit-diag/:
 *  each cut to 4 MB (start and end), kept in a core-only session too; a normal run's games/ files do not. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class SessionLogShareDiagGamesTest {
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

    /* An earlier session: one diagnostic game run (its launch.txt points DXVK_LOG_PATH at the session's exit-diag folder) with a
     * Proton log of [diagLog] bytes, and one normal run (DXVK_LOG_PATH=none) with its own Proton log. */
    private fun earlier(name: String, at: Long, diagLog: Int, sessionLog: Int = 3_000): File {
        val dir = File(logs, name).apply { mkdirs() }
        file(dir, "session.log", sessionLog)
        file(dir, "exit-diag/208580-0-at-exit.txt", 1_000)
        val diag = File(dir, "games/20261118-095916-uhhoo_7v-208580").apply { mkdirs() }
        File(diag, "launch.txt").writeText("app: 208580\nexe: /x/swkotor2.exe\nDXVK_HDR=0\nDXVK_LOG_LEVEL=info\n" +
            "DXVK_LOG_PATH=${dir.absolutePath}/exit-diag\nMESA_DISK_CACHE_DATABASE=1\n")
        file(diag, "steam-208580.log", diagLog)
        val normal = File(dir, "games/20261118-100513-abcdefgh-3111844715").apply { mkdirs() }
        File(normal, "launch.txt").writeText("app: 3111844715\nexe: /x/.droiddeck-launch.bat\nDXVK_LOG_LEVEL=info\nDXVK_LOG_PATH=none\n")
        file(normal, "steam-3111844715.log", 50_000)
        dir.walkTopDown().forEach { it.setLastModified(at) }
        return dir
    }

    private fun sent(at: Long): Pair<File, List<File>> {
        val dir = File(logs, "2026-11-18-06-steam").apply { mkdirs() }
        file(dir, "session.log", 1_000)
        dir.walkTopDown().forEach { it.setLastModified(at) }
        return dir to dir.walkTopDown().filter { it.isFile }.toList()
    }

    @Test fun aCompactEarlierSessionBringsItsDiagnosticLaunchsGameLogsOnly() {
        val now = System.currentTimeMillis()
        val b = earlier("2026-11-18-01-steam", now - 2000, diagLog = 1_144_718)
        val (s, files) = sent(now - 1000)
        val plan = SessionLogShare.plan(app, s, files, null, soft = 5_000_000, hard = 20_000_000)
        val how = plan.sessions.associate { it.first.name to it.second }
        assertTrue(how.toString(), how.getValue(b.name).startsWith("compact"))
        val names = plan.entries.map { it.name }
        val log = plan.entries.firstOrNull { it.name == "${b.name}/games/20261118-095916-uhhoo_7v-208580/steam-208580.log" }
        assertNotNull(names.toString(), log)
        assertEquals(1_144_718L, log!!.keep)
        assertTrue(names.toString(), "${b.name}/games/20261118-095916-uhhoo_7v-208580/launch.txt" in names)
        assertFalse(names.toString(), names.any { it.contains("3111844715") })
    }

    @Test fun aDiagnosticLaunchsProtonLogIsCutToFourMegabytes() {
        val now = System.currentTimeMillis()
        val b = earlier("2026-11-18-01-steam", now - 2000, diagLog = 6_000_000)
        val (s, files) = sent(now - 1000)
        val plan = SessionLogShare.plan(app, s, files, null, soft = 20_000_000, hard = 32_000_000)
        val log = plan.entries.firstOrNull { it.name == "${b.name}/games/20261118-095916-uhhoo_7v-208580/steam-208580.log" }
        assertNotNull(plan.entries.map { it.name }.toString(), log)
        assertEquals(4L * 1024 * 1024, log!!.keep)
    }

    @Test fun aCoreOnlyEarlierSessionStillBringsItsDiagnosticLaunchsProtonLog() {
        val now = System.currentTimeMillis()
        // a big session.log pushes the earlier session past its room: core only
        val b = earlier("2026-11-18-01-steam", now - 2000, diagLog = 300_000, sessionLog = 3_000_000)
        val (s, files) = sent(now - 1000)
        val plan = SessionLogShare.plan(app, s, files, null, soft = 600_000, hard = 20_000_000)
        val how = plan.sessions.associate { it.first.name to it.second }
        assertTrue(how.toString(), how.getValue(b.name).startsWith("core only"))
        val names = plan.entries.map { it.name }
        assertTrue(names.toString(), "${b.name}/games/20261118-095916-uhhoo_7v-208580/steam-208580.log" in names)
        assertFalse(names.toString(), names.any { it.contains("3111844715") })
    }
}
