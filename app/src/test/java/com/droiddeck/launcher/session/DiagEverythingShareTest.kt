package com.droiddeck.launcher.session

import com.droiddeck.launcher.runtime.LinuxRuntime
import java.io.File
import java.util.zip.ZipFile
import org.junit.After
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

/**
 * DIAG-EVERYTHING (test29) R2/R3/R7/R10: the game screenshots go into Send logs as they are (JPEG, game picture only, 200 KB each and
 * 2 MB in all), named in INDEX.txt; Proton's crash report text goes in scrubbed, its binary dumps stay on the phone and INDEX says so;
 * test builds keep 6 sessions and pack up to 8 earlier ones, within a 32 MB raw budget (the upload worker takes 50 MiB).
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class DiagEverythingShareTest {
    private val app get() = RuntimeEnvironment.getApplication()
    private val logs get() = LinuxRuntime.logDir(app)

    @After fun clean() {
        SessionLogShare.clear(app)
        logs.listFiles()?.forEach { it.deleteRecursively() }
    }

    private fun jpeg(size: Int, seed: Int): ByteArray = ByteArray(size) { i ->
        when (i) { 0 -> 0xFF.toByte(); 1 -> 0xD8.toByte(); 2 -> 0xFF.toByte(); else -> ((i * 17 + seed) and 0xff).toByte() }
    }

    private fun bytes(zip: File, name: String): ByteArray? = ZipFile(zip).use { z -> z.getEntry(name)?.let { z.getInputStream(it).readBytes() } }

    @Test fun gameScreenshotsGoInAsTheyAreWithinTheirCapsAndTheIndexNamesThem() {
        val dir = File(logs, "2026-11-08-10-steam").apply { mkdirs() }
        File(dir, "session.log").writeText("ran\n")
        val shots = File(dir, "shots").apply { mkdirs() }
        val one = jpeg(90 * 1024, 1).also { File(shots, "shot-101500.jpg").writeBytes(it) }
        val exit = jpeg(70 * 1024, 2).also { File(shots, "exit-102000.jpg").writeBytes(it) }
        File(shots, "shot-big.jpg").writeBytes(jpeg(300 * 1024, 3))
        File(shots, "fake.jpg").writeBytes(byteArrayOf(0, 1, 2, 3, 4, 5, 6, 7) + "sessionid=abc".toByteArray())
        val zip = SessionLogShare.zipFolder(app, dir)!!
        assertArrayEquals(one, bytes(zip, "2026-11-08-10-steam/shots/shot-101500.jpg"))
        assertArrayEquals(exit, bytes(zip, "2026-11-08-10-steam/shots/exit-102000.jpg"))
        assertTrue(String(bytes(zip, "2026-11-08-10-steam/shots/shot-big.jpg")!!).contains("withheld"))
        assertTrue(String(bytes(zip, "2026-11-08-10-steam/shots/fake.jpg")!!).contains("withheld"))
        val index = String(bytes(zip, "INDEX.txt")!!)
        assertTrue(index, index.contains("Game screenshots (JPEG, the game picture only; 200 KB each, 2 MB in all at most): 2 file(s)"))
        assertTrue(index, index.contains("  2026-11-08-10-steam/shots/shot-101500.jpg (90 KB)"))
        assertTrue(index, index.contains("  2026-11-08-10-steam/shots/shot-big.jpg: withheld (over 200 KB)"))
    }

    @Test fun screenshotsStayUnderTwoMegabytes() {
        val dir = File(logs, "2026-11-08-11-steam").apply { mkdirs() }
        File(dir, "session.log").writeText("ran\n")
        val shots = File(dir, "shots").apply { mkdirs() }
        repeat(12) { File(shots, "shot-10%02d00.jpg".format(it)).writeBytes(jpeg(190 * 1024, it)) }
        val zip = SessionLogShare.zipFolder(app, dir)!!
        val raw = (0 until 12).count { bytes(zip, "2026-11-08-11-steam/shots/shot-10%02d00.jpg".format(it))?.size == 190 * 1024 }
        assertEquals(10, raw)
    }

    @Test fun crashReportTextGoesInScrubbedAndDumpsStayOnThePhone() {
        val dir = File(logs, "2026-11-08-12-steam").apply { mkdirs() }
        File(dir, "session.log").writeText("ran\n")
        val crash = File(dir, "proton-crash").apply { mkdirs() }
        File(crash, "1234-backtrace.txt").writeText("Unhandled exception: page fault\nBacktrace:\n=>0 0x1400 in game (+0x1400)\n")
        File(crash, "1234.dmp").writeBytes(ByteArray(5000) { (it and 0xff).toByte() })
        val zip = SessionLogShare.zipFolder(app, dir)!!
        assertTrue(String(bytes(zip, "2026-11-08-12-steam/proton-crash/1234-backtrace.txt")!!).contains("Unhandled exception: page fault"))
        assertNull(bytes(zip, "2026-11-08-12-steam/proton-crash/1234.dmp"))
        val index = String(bytes(zip, "INDEX.txt")!!)
        assertTrue(index, index.contains("Crash dumps kept on the phone (binary, cannot be scrubbed): 1"))
        assertTrue(index, index.contains("  2026-11-08-12-steam/proton-crash/1234.dmp (5 KB)"))
    }

    @Test fun everyBuildKeepsMoreHistory() {
        assertEquals(6, SessionPaths.KEEP_SESSIONS)
        val names = (1..9).map { "2026-11-08-%02d-steam".format(it) }
        names.forEach { n ->
            File(logs, n).apply { mkdirs() }.also { File(it, "session.log").writeText("ran\n"); File(it, SessionArtifacts.COMPLETE_MARKER).writeText("") }
        }
        SessionArtifacts.prune(app, Long.MAX_VALUE)
        val kept = SessionPaths.sessionFolders(app).map { it.name }
        assertEquals(names.takeLast(6), kept)
        assertFalse(File(logs, names[0]).exists())
    }
}
