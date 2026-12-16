package com.droiddeck.launcher.session

import com.droiddeck.launcher.runtime.LinuxRuntime
import java.io.File
import java.util.zip.ZipFile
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

/**
 * test30 (T29 S10+ a player log): the sent session's 55 Steam client logs (incl. *.previous.txt, each cut to 1 MB) took 30 of the 32 MB,
 * so the session before it (the one with the failed run) was left out, and the dialog said 11.8 MB for 32.8 MB sent; the Send-time
 * screenshot was taken after the folder had been listed, so it was not in the zip; the game check walked all of /proc every 10 s.
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class Test30SendTest {
    private val app get() = RuntimeEnvironment.getApplication()
    private val logs get() = LinuxRuntime.logDir(app)

    @After fun clean() {
        SessionLogShare.clear(app)
        logs.listFiles()?.forEach { it.deleteRecursively() }
    }

    // plain words: a run of 88+ letters is a token to the scrubber, which would shrink the synthetic lines and hide the sizes
    private fun text(bytes: Int, tag: String) = "first line of $tag\n" + ("$tag " + "steam log line ".repeat(6) + "\n").repeat(bytes / 100) + "last line of $tag\n"

    private fun sessions(): Pair<File, File> {
        val now = System.currentTimeMillis()
        val before = File(logs, "2026-11-08-54-steam").apply { mkdirs() }
        File(before, "session.log").writeText(text(300_000, "before"))
        File(before, "device.txt").writeText("Diagnostics  diag all: on\n")
        File(before, "exit-diag").mkdirs()
        File(before, "exit-diag/400-1-at-exit.txt").writeText("How it ended: exit code 0\n")
        File(before, SessionArtifacts.COMPLETE_MARKER).writeText("")
        before.walkTopDown().forEach { it.setLastModified(now - 60_000) }
        val sent = File(logs, "2026-11-08-55-steam").apply { mkdirs() }
        File(sent, "session.log").writeText(text(700_000, "sent"))
        val steam = File(sent, "steam").apply { mkdirs() }
        (1..40).forEach { File(steam, "log_%02d.txt".format(it)).writeText(text(1_200_000, "steam$it")) }
        (1..10).forEach { File(steam, "log_%02d.previous.txt".format(it)).writeText(text(2_000_000, "prev$it")) }
        return before to sent
    }

    @Test fun steamLogsAreCappedAndTheSessionBeforeComesAlong() {
        val (before, sent) = sessions()
        val zip = SessionLogShare.zipFolder(app, sent)!!
        ZipFile(zip).use { z ->
            val steam = z.entries().toList().filter { it.name.startsWith("${sent.name}/steam/") }
            val steamRaw = steam.sumOf { it.size }
            assertTrue("steam $steamRaw", steamRaw <= SessionLogShare.STEAM_LOGS_MAX + 64 * 1024)
            assertTrue(steam.all { it.size <= SessionLogShare.STEAM_LOG_KEEP + 4096 })
            assertFalse(steam.joinToString { it.name }, steam.any { it.name.contains(".previous.") })
            // a cut Steam log keeps its end (the newest ones are taken first: which ones depends on the files' times)
            val first = steam.first()
            val n = first.name.substringAfterLast("log_").substringBefore(".txt").toInt()
            val one = z.getInputStream(first).bufferedReader().readText()
            assertTrue(one.trimEnd().endsWith("last line of steam$n"))
            assertNotNull(z.getEntry("${before.name}/session.log"))
            assertNotNull(z.getEntry("${before.name}/exit-diag/400-1-at-exit.txt"))
            val index = z.getInputStream(z.getEntry("INDEX.txt")).bufferedReader().readText()
            assertTrue(index, index.contains("${before.name}: compact"))
            assertTrue(index, index.contains("${sent.name}/steam/log_01.previous.txt"))
        }
    }

    @Test fun theDialogSizeIsWhatIsSent() {
        val (_, sent) = sessions()
        val (_, said) = SessionLogShare.scope(app, sent)!!
        val zip = SessionLogShare.zipFolder(app, sent)!!
        val raw = ZipFile(zip).use { z -> z.entries().toList().filter { it.name != SessionLogShare.INDEX }.sumOf { it.size } }
        assertTrue("dialog $said, sent $raw", kotlin.math.abs(said - raw) <= raw / 20)
    }

    @Test fun theSendScreenshotIsInTheZip() {
        val (_, sent) = sessions()
        val shot = byteArrayOf(0xFF.toByte(), 0xD8.toByte(), 0xFF.toByte()) + ByteArray(3000) { it.toByte() }
        val zip = SessionLogShare.zipFolder(app, sent, snap = {
            File(sent, "shots").apply { mkdirs() }.let { File(it, "send-171911.jpg").writeBytes(shot) }
        })!!
        ZipFile(zip).use { z ->
            val e = z.getEntry("${sent.name}/shots/send-171911.jpg")
            assertNotNull(e)
            assertEquals(shot.size.toLong(), e.size)
        }
    }

    @Test fun theGameCheckReadsOneProcessOnceItKnowsTheGame() {
        val proc = File(app.cacheDir, "proc-t30").apply { deleteRecursively(); mkdirs() }
        (100..160).forEach { File(proc, "$it").mkdirs(); File(proc, "$it/cmdline").writeBytes("bash\u0000-c\u0000x".toByteArray()) }
        File(proc, "140/cmdline").writeBytes("proton\u0000waitforexitandrun\u0000game.exe".toByteArray())
        val t = SteamGameProcess.Tracker(proc)
        assertTrue(t.running())
        assertEquals(1, t.scans)
        repeat(5) { assertTrue(t.running()) }
        assertEquals(1, t.scans)
        File(proc, "140").deleteRecursively()
        assertFalse(t.running())
        assertEquals(2, t.scans)
        // pid reused by another program: not the game
        File(proc, "141/cmdline").writeBytes("proton\u0000waitforexitandrun\u0000g.exe".toByteArray())
        assertTrue(t.running())
        File(proc, "141/cmdline").writeBytes("sh\u0000x".toByteArray())
        assertFalse(t.running())
    }
}
