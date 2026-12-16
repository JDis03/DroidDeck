package com.droiddeck.launcher.session

import com.droiddeck.launcher.runtime.LinuxRuntime
import java.io.File
import java.util.zip.ZipFile
import org.junit.Assert.assertEquals
import org.junit.After
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

/** a player log: the exit diagnostics written into an EARLIER session's folder come along with the session sent (since the last Send). */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class SessionLogShareEarlierTest {
    private val app get() = RuntimeEnvironment.getApplication()
    private val logs get() = LinuxRuntime.logDir(app)

    @After fun clean() {
        SessionLogShare.clear(app)
        logs.listFiles()?.forEach { it.deleteRecursively() }
    }

    private fun session(name: String, at: Long, diag: String? = null): File {
        val dir = File(logs, name).apply { mkdirs() }
        File(dir, "session.log").apply { writeText("ran\n"); setLastModified(at) }
        if (diag != null) File(dir, "exit-diag").apply { mkdirs() }.resolve(diag).apply { writeText("err:module:x\n"); setLastModified(at) }
        return dir
    }

    private fun names(zip: File) = ZipFile(zip).use { z -> z.entries().toList().map { it.name } }

    @Test fun anEarlierSessionsExitDiagnosticsComeAlongUntilTheyHaveBeenSent() {
        val now = System.currentTimeMillis()
        session("2026-11-08-01-re3", now - 600_000, "2426315322-1-at-exit.txt")
        session("2026-11-08-02-re3", now - 500_000, "steam-2426315322.log")
        val third = session("2026-11-08-03-re3", now - 400_000)
        val first = names(SessionLogShare.zipFolder(app, third)!!)
        assertTrue(first.toString(), first.contains("2026-11-08-01-re3/exit-diag/2426315322-1-at-exit.txt"))
        assertTrue(first.toString(), first.contains("2026-11-08-02-re3/exit-diag/steam-2426315322.log"))
        // compact: their own logs come too, never a .bin ring
        assertTrue(first.toString(), first.contains("2026-11-08-02-re3/session.log"))
        assertTrue(first.toString(), first.first() == "INDEX.txt")

        LogSent.mark(app, now - 450_000, "2026-11-08-03-re3")
        val fourth = session("2026-11-08-04-re3", now)
        val second = names(SessionLogShare.zipFolder(app, fourth)!!)
        assertFalse(second.toString(), second.any { it.startsWith("2026-11-08-01-re3/") })
        assertFalse(second.toString(), second.any { it.startsWith("2026-11-08-02-re3/") })
    }

    @Test fun sessionsOlderThanTwoDaysStayOut() {
        val now = System.currentTimeMillis()
        session("2026-11-01-01-re3", now - 3L * 86_400_000, "1-1-at-exit.txt")
        val last = session("2026-11-08-01-re3", now)
        assertFalse(names(SessionLogShare.zipFolder(app, last)!!).any { it.startsWith("2026-11-01-01-re3/") })
    }

    // LOGS-056 item 2 (SENDLOGS A12): a Send after a session that never showed the game (Steam only, or a start that closed) also
    // packs the newest session where a game drew, even when it is older than the since-last-Send window.
    private fun played(dir: File, at: Long, how: String) {
        when (how) {
            "event" -> File(dir, "events.jsonl").writeText("{\"t\":1,\"event\":\"game.frames\",\"sessionId\":\"${dir.name}\"}\n")
            "shot" -> File(dir, "shots").apply { mkdirs() }.resolve("shot-101010.jpg").writeBytes(byteArrayOf(0xFF.toByte(), 0xD8.toByte(), 0xFF.toByte(), 0))
        }
        dir.walkTopDown().forEach { it.setLastModified(at) }
    }

    private fun index(zip: File) = ZipFile(zip).use { z -> z.getInputStream(z.getEntry("INDEX.txt")).bufferedReader().readText() }

    @Test fun theNewestSessionWithGameFramesComesAlongWhenTheSentOneHasNone() {
        val now = System.currentTimeMillis()
        val old = now - 4L * 86_400_000
        played(session("2026-11-01-01-re3", old - 1000), old - 1000, "event")
        played(session("2026-11-01-02-re4", old), old, "shot")
        session("2026-11-01-03-steam", old + 1000).walkTopDown().forEach { it.setLastModified(old + 1000) }
        val last = session("2026-11-08-01-steam", now)
        val zip = SessionLogShare.zipFolder(app, last)!!
        val names = names(zip)
        assertTrue(names.toString(), names.contains("2026-11-01-02-re4/session.log"))
        assertTrue(names.toString(), names.contains("2026-11-01-02-re4/shots/shot-101010.jpg"))
        assertFalse(names.toString(), names.any { it.startsWith("2026-11-01-01-re3/") || it.startsWith("2026-11-01-03-steam/") })
        assertTrue(index(zip), index(zip).contains("2026-11-01-02-re4: full (the newest session with game frames"))
    }

    @Test fun noExtraSessionWhenTheSentOneHadGameFrames() {
        val now = System.currentTimeMillis()
        val old = now - 4L * 86_400_000
        played(session("2026-11-01-01-re4", old), old, "shot")
        val last = session("2026-11-08-01-re3", now)
        played(last, now, "event")
        val names = names(SessionLogShare.zipFolder(app, last)!!)
        assertFalse(names.toString(), names.any { it.startsWith("2026-11-01-01-re4/") })
        assertEquals(1, names.count { it.endsWith("/session.log") })
    }

    // LOGS-056 item 5: what Game debug logs / Enhanced diagnostics record reaches Send logs, not only the Share button: Proton's and
    // DXVK's own logs in the session folder, and the guest's frame/process/game traces pulled out of session.log (whose middle a
    // big log loses to the size plan) for a session with the enhanced marker.
    @Test fun whatTheDiagnosticsSwitchesRecordReachesSendLogs() {
        val now = System.currentTimeMillis()
        val dir = session("2026-11-08-01-re3", now)
        File(dir, "session.log").writeText("start\nDROIDDECK_FRAME_TRACE seq=1 present\nnoise\nDROIDDECK_PROCESS_TRACE pid=7 exec\n" +
            "DROIDDECK_DIAGNOSTICS event=game_start app=21690\nend\n")
        File(dir, EnhancedDiagnostics.MANIFEST_FILE).writeText("{}")
        File(dir, "steam-21690.log").writeText("trace:seh:dispatch_exception\n")
        File(dir, "re5dx9_d3d9.log").writeText("info:  DXVK\n")
        val zip = SessionLogShare.zipFolder(app, dir)!!
        val names = names(zip)
        for (n in listOf("steam-21690.log", "re5dx9_d3d9.log", "enhanced/frame-trace.log", "enhanced/process-trace.log", "enhanced/game-lifecycle.log"))
            assertTrue(n + " in " + names, names.contains("2026-11-08-01-re3/$n"))
        val frames = ZipFile(zip).use { z -> z.getInputStream(z.getEntry("2026-11-08-01-re3/enhanced/frame-trace.log")).bufferedReader().readText() }
        assertEquals("DROIDDECK_FRAME_TRACE seq=1 present\n", frames)
        // a session without the marker gets no extracted copies
        val plain = session("2026-11-08-02-re3", now + 1000)
        File(plain, "session.log").writeText("DROIDDECK_FRAME_TRACE seq=1\n")
        assertFalse(names(SessionLogShare.zipFolder(app, plain)!!).any { it.contains("/enhanced/") })
    }
}
