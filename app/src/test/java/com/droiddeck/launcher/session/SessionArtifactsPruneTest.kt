package com.droiddeck.launcher.session

import com.droiddeck.launcher.runtime.LinuxRuntime
import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class SessionArtifactsPruneTest {
    private val app get() = RuntimeEnvironment.getApplication()

    @org.junit.Before fun roomy() {
        // Robolectric reports 0 bytes free unless told: 100 GB, so the storage cap is the 400 MB one
        org.robolectric.shadows.ShadowStatFs.registerStats(LinuxRuntime.logDir(app), 26_214_400, 26_214_400, 26_214_400)
    }

    private fun folder(name: String, complete: Boolean = true): File =
        File(LinuxRuntime.logDir(app), name).apply {
            mkdirs()
            File(this, "session.log").writeText("x\n")
            if (complete) File(this, SessionArtifacts.COMPLETE_MARKER).writeText("collected\n")
        }

    @Test fun aSessionEndKeepsTheNewestFoldersAndOnesStillBeingWritten() {
        val yesterday = (1..10).map { folder("2026-10-25-%02d-steam".format(it)) }
        val today = (1..40).map { folder("2026-10-26-%02d-steam".format(it)) }
        val unfinished = folder("2026-10-25-11-desktop", complete = false)

        SessionArtifacts.pruneQuietly(app)

        val kept = SessionPaths.KEEP_SESSIONS
        yesterday.forEach { assertFalse(it.name, it.exists()) }
        today.take(today.size - kept).forEach { assertFalse(it.name, it.exists()) }
        today.takeLast(kept).forEach { assertTrue(it.name, it.exists()) }
        assertTrue(unfinished.exists())
        assertEquals(SessionPaths.KEEP_SESSIONS + 1, SessionPaths.sessionFolders(app).size)
    }

    @Test fun nothingGoesWhileThereAreFewerThanTheLimit() {
        val all = (1..SessionPaths.KEEP_SESSIONS).map { folder("2026-10-26-%02d-steam".format(it)) }
        SessionArtifacts.pruneQuietly(app)
        all.forEach { assertTrue(it.name, it.exists()) }
    }

    private fun at(dir: File, ms: Long) = dir.walkTopDown().forEach { it.setLastModified(ms) }

    @Test fun sessionsSinceTheLastSendStayCompactedAndAFolderBeingSentIsNeverDeleted() {
        val now = System.currentTimeMillis()
        // in terms of KEEP_SESSIONS (3 on releases, 6 on test builds: DIAG-EVERYTHING R7)
        val keep = SessionPaths.KEEP_SESSIONS
        val total = keep + 7
        val all = (1..total).map { folder("2026-11-07-%02d-steam".format(it)).also { d -> File(d, "steam").mkdirs(); File(d, "steam/x.log").writeText("s\n") } }
        all.forEachIndexed { i, d -> at(d, now - (total - i) * 600_000L) }
        val compact = total - keep - 1
        LogSent.mark(app, now - (keep + 1) * 600_000L - 1000, all[compact - 1].name)
        SessionArtifacts.holdForSend(listOf(all[0]))
        try {
            SessionArtifacts.prune(app, cap = Long.MAX_VALUE, now = now)
        } finally {
            SessionArtifacts.releaseForSend(listOf(all[0]))
        }
        assertTrue("held", all[0].exists())
        (1 until compact).forEach { assertFalse(all[it].name, all[it].exists()) }
        // the first since the last Send but not among the newest KEEP_SESSIONS: kept, without its Steam copies
        assertTrue(all[compact].exists())
        assertFalse(File(all[compact], "steam").exists())
        (compact + 1 until total).forEach { assertTrue(File(all[it], "steam/x.log").exists()) }
    }

    // A player log (11-17): Steam dropped KOTOR's virtual pad in sessions 10-12, but those came compact (their steam/ copy
    // deleted here) and Steam's controller.txt (why it dropped it) was only in the sent session 13. A compacted session keeps
    // Steam's controller log (small; Steam starts it again every run) and nothing else of its Steam copy.
    @Test fun aCompactedSessionKeepsSteamsControllerLogOnly() {
        val now = System.currentTimeMillis()
        val keep = SessionPaths.KEEP_SESSIONS
        val total = keep + 2
        val all = (1..total).map { folder("2026-11-17-%02d-steam".format(it)).also { d ->
            File(d, "steam").mkdirs(); File(d, "steam/x.log").writeText("s\n"); File(d, "steam/controller.txt").writeText("[13:28:45] Controller 0 ...\n")
        } }
        all.forEachIndexed { i, d -> at(d, now - (total - i) * 600_000L) }
        LogSent.mark(app, now - total * 600_000L - 1000, "none")
        SessionArtifacts.prune(app, cap = Long.MAX_VALUE, now = now)
        val compacted = all.take(total - keep)
        compacted.forEach {
            assertTrue(it.name, it.exists())
            assertTrue(it.name + " controller log", File(it, "steam/controller.txt").exists())
            assertFalse(it.name + " other Steam copies", File(it, "steam/x.log").exists())
        }
        all.takeLast(keep).forEach { assertTrue(File(it, "steam/x.log").exists()) }
    }

    @Test fun overTheCapTheOldestGoButNeverTheNewestTwo() {
        val all = (1..3).map { folder("2026-11-07-%02d-steam".format(it)).also { d -> File(d, "big.log").writeBytes(ByteArray(4096)) } }
        SessionArtifacts.prune(app, cap = 0L)
        assertFalse(all[0].exists())
        assertTrue(all[1].exists() && all[2].exists())
    }
}
