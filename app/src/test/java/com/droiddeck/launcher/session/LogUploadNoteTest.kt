package com.droiddeck.launcher.session

import java.io.File
import java.net.URLDecoder
import java.util.zip.ZipEntry
import java.util.zip.ZipFile
import java.util.zip.ZipOutputStream
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

/** The Send-logs note is kept up to 4000 characters (it was 500): whole in the zip as note.txt, and in the X-MB-Note
 *  header as far as a header should go (6 KB encoded). */
class LogUploadNoteTest {
    @get:Rule val tmp = TemporaryFolder()

    private fun zipWith(vararg e: Pair<String, String>): File = tmp.newFile("logs.zip").also { f ->
        ZipOutputStream(f.outputStream()).use { z -> for ((n, d) in e) { z.putNextEntry(ZipEntry(n)); z.write(d.toByteArray()); z.closeEntry() } }
    }

    private fun decode(h: String) = URLDecoder.decode(h.replace("%20", "+"), "UTF-8")

    @Test fun aNoteUpTo4000CharactersIsNotCut() {
        val note = "a long note about flicker ".repeat(160).trim().take(LogUpload.NOTE_MAX)
        assertEquals(4000, LogUpload.clipNote(note).length)
        assertEquals(note, decode(LogUpload.noteHeader(note)))
    }

    @Test fun aLongerNoteIsClippedAt4000AndNeverInsideASurrogatePair() {
        val n = "x".repeat(3999) + "😀" + "tail"
        val c = LogUpload.clipNote(n)
        assertEquals(3999, c.length)
        assertEquals(4000, LogUpload.clipNote("y".repeat(5000)).length)
    }

    @Test fun theHeaderStaysWithinItsByteLimitForNonLatinText() {
        val note = "帧率很低，黑屏闪烁。".repeat(400).take(LogUpload.NOTE_MAX)
        val h = LogUpload.noteHeader(note)
        assertTrue("header ${h.length}", h.length <= LogUpload.NOTE_HEADER_MAX_BYTES)
        val back = decode(h)
        assertTrue(back.length > 500 && note.startsWith(back))
    }

    @Test fun theWholeNoteGoesIntoTheZipAsNoteTxtNextToTheOldEntries() {
        val note = "帧率很低 and a long note ".repeat(150).take(LogUpload.NOTE_MAX)
        val zip = zipWith("a/session.log" to "hello", "device.txt" to "dev")
        val out = LogUpload.withNoteFile(zip, note)!!
        ZipFile(out).use { z ->
            assertEquals(note, z.getInputStream(z.getEntry("note.txt")).readBytes().toString(Charsets.UTF_8))
            assertEquals("hello", z.getInputStream(z.getEntry("a/session.log")).readBytes().toString(Charsets.UTF_8))
            assertEquals(3, z.size())
        }
        assertTrue(zip.exists() && ZipFile(zip).use { it.size() } == 2) // the original zip is untouched
    }

    @Test fun anUnreadableZipFallsBackToTheHeaderOnly() {
        val bad = tmp.newFile("bad.zip").also { it.writeText("not a zip") }
        assertNull(LogUpload.withNoteFile(bad, "note"))
        assertFalse(File(bad.parentFile, "bad-note.zip").exists())
    }
}
