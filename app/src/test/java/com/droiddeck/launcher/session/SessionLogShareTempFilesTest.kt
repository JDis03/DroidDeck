package com.droiddeck.launcher.session

import com.droiddeck.launcher.runtime.LinuxRuntime
import java.io.File
import java.util.zip.ZipFile
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

/*
 * a player log (Forza Horizon 6, +seh): Send logs ran at 03:58, 1 s after the session stopped, while the end-of-session
 * collect() was still scrubbing the 256 MB session.log into its temp '.session.log.scrub'. The session sent was listed with
 * no dot-file filter, so the half-written temp went in as an entry: 117.5 MB cut to 30 of the 32 MB, and the real session.log
 * got 1 MB. Temps (.<name>.scrub, .<name>.copy, any dot-file) are the app's own working files, never logs.
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class SessionLogShareTempFilesTest {
    private val app get() = RuntimeEnvironment.getApplication()
    private val made = ArrayList<File>()

    @After fun clean() {
        SessionLogShare.clear(app)
        made.forEach { it.deleteRecursively() }
    }

    private fun session(name: String) = File(LinuxRuntime.logDir(app), name).apply { mkdirs(); made += this }

    @Test fun aScrubTempOfTheSessionSentIsNeverPacked() {
        val dir = session("2026-11-11-05-steam")
        File(dir, "session.log").writeText("== droiddeck-session start\nrefresh_token=abcdef0123456789abcdef\nthe last line\n")
        // what collect() had written so far (scrubbed text), bigger than the log itself: it used to take the budget first
        File(dir, ".session.log.scrub").writeText("== droiddeck-session start\n" + "0158:01b4:trace:seh:dispatch_exception x\n".repeat(200_000))
        File(dir, "steam").apply { mkdirs() }.resolve(".console_log.txt.copy").writeText("half a copy\n")
        File(dir, "steam/console_log.txt").writeText("steam console\n")
        File(dir, SessionArtifacts.COMPLETE_MARKER).writeText("collected: stop\n")

        val zip = SessionLogShare.zipFolder(app, dir)!!
        val entries = ZipFile(zip).use { z -> z.entries().toList().associate { e -> e.name to z.getInputStream(e).bufferedReader().readText() } }
        assertFalse(entries.keys.toString(), entries.keys.any { it.substringAfterLast('/').let { n -> n.startsWith(".") && n != ".complete" } })
        assertTrue("the folder's marker still goes in (log triage reads it)", "${dir.name}/.complete" in entries.keys)
        val log = entries.getValue("${dir.name}/session.log")
        assertTrue(log, log.endsWith("the last line\n"))
        assertFalse("unscrubbed token in the zip", entries.values.any { it.contains("abcdef0123456789abcdef") })
        val index = entries.getValue(SessionLogShare.INDEX)
        assertFalse(index, index.contains(".session.log.scrub"))
        // the Send dialog's estimate counts the same files
        val scope = SessionLogShare.scope(app, dir)!!
        assertTrue("dialog counted the temp: ${scope.second}", scope.second < 64 * 1024)
    }

    @Test fun aTempLeftByAKilledScrubInAnEarlierSessionIsNeverPacked() {
        val older = session("2026-11-11-04-steam")
        File(older, "session.log").writeText("older run\n")
        File(older, ".session.log.scrub").writeText("half\n")
        val sent = session("2026-11-11-05-steam")
        File(sent, "session.log").writeText("this run\n")
        val names = ZipFile(SessionLogShare.zipFolder(app, sent)!!).use { z -> z.entries().toList().map { it.name } }
        assertFalse(names.toString(), names.any { it.contains(".session.log.scrub") })
    }

    // LOGFLOOD: an earlier session over the soft size comes core only; its exceptions digest is part of the core
    @Test fun anEarlierSessionsExceptionsDigestComesWithItsCore() {
        val now = System.currentTimeMillis()
        val older = session("2026-11-11-01-steam")
        File(older, "session.log").writeText("y".repeat(99).plus('\n').repeat(200))
        File(older, "seh-digest.txt").writeText("MaliBridge exceptions digest of session.log\nc0000005  x1  continued 0  not continued 1\n")
        File(older, "app.log").writeText("z".repeat(99).plus('\n').repeat(200))
        older.walkTopDown().forEach { it.setLastModified(now - 2000) }
        val sent = session("2026-11-11-02-steam")
        File(sent, "session.log").writeText("x".repeat(99).plus('\n').repeat(100))
        val files = sent.walkTopDown().filter { it.isFile }.toList()
        val plan = SessionLogShare.plan(app, sent, files, null, soft = 15_000, hard = 200_000)
        val how = plan.sessions.associate { it.first.name to it.second }
        assertTrue(how.toString(), how.getValue(older.name).startsWith("core only"))
        assertTrue(plan.entries.map { it.name }.toString(), plan.entries.any { it.name == "${older.name}/seh-digest.txt" })
        assertFalse(plan.entries.any { it.name == "${older.name}/app.log" })
    }

    @Test fun theStartScrubLeavesAFolderAloneWhileItsCollectionRuns() {
        val dir = session("2026-11-11-03-steam")
        File(dir, "session.log").writeText("login someone@example.com\n")
        SessionArtifacts.collectionStarted(dir)
        try {
            SessionArtifacts.scrubOlder(app)
            assertEquals("login someone@example.com\n", File(dir, "session.log").readText())
            assertFalse(dir.list()!!.any { it.startsWith(".scrubbed-r") })
        } finally {
            // collect() ends a collection; here the test ends it the same way
            val done = SessionArtifacts::class.java.getDeclaredMethod("collectionDone", File::class.java).apply { isAccessible = true }
            done.invoke(SessionArtifacts, dir)
        }
        SessionArtifacts.scrubOlder(app)
        assertFalse(File(dir, "session.log").readText().contains("someone@example.com"))
    }
}
