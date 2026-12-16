package com.droiddeck.launcher.session

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config
import java.io.File

/* A player's 124.7 MB vkbridge-server.log went out cut to 10.9 MB with its middle dropped, and with it the 9
 * 'vkQueueSubmit returned -2' lines of the run (T75 logcut). The cut of a server log keeps the warning and error lines of
 * the part it leaves out. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class SessionLogShareCutTest {
    @get:Rule val tmp = TemporaryFolder()

    private fun info(i: Int) = "12:00:00.000 vkbridge-server I frames: window $i fps 30.0 gpu 12.3 ms queue 2 present 33.3 ms\n"

    /** [lines] I lines with [special] put at the given line numbers. */
    private fun log(name: String, lines: Int, special: Map<Int, String>): File {
        val f = File(tmp.root, name)
        f.bufferedWriter().use { w -> for (i in 0 until lines) w.write(special[i] ?: info(i)) }
        return f
    }

    @Test fun serverLogCutKeepsTheWarningAndErrorLinesOfItsMiddle() {
        val lines = 120_000  // ~10 MB
        val errors = (1..9).associate { k -> (30_000 + k * 5_000) to "12:01:0$k.000 vkbridge-server E vkQueueSubmit returned -2 (submit $k)\n" }
        val warns = (1..4).associate { k -> (32_500 + k * 7_000) to "12:01:1$k.000 vkbridge-server W hitch: frame $k took 812 ms\n" }
        val f = log("vkbridge-server.log", lines, errors + warns)
        val keep = 1L shl 20
        val out = SessionLogShare.cut(f, File(tmp.root, "cut-server.log"), keep)
        val text = out.readText()
        errors.values.forEach { assertTrue("dropped: $it", text.contains(it)) }
        warns.values.forEach { assertTrue("dropped: $it", text.contains(it)) }
        assertTrue(text.startsWith(info(0)))
        assertTrue(text.endsWith(info(lines - 1)))
        assertTrue("cut to ${out.length()}", out.length() <= keep)
        // in the order of the file, each once
        val at = errors.values.map { text.indexOf(it) }
        assertEquals(at.sorted(), at)
        errors.values.forEach { assertEquals(text.indexOf(it), text.lastIndexOf(it)) }
    }

    @Test fun overTheCapTheNewestWarningLinesStayAndTheCountOfTheRestIsSaid() {
        val lines = 120_000
        val special = (20_000 until 90_000).associateWith { "12:02:00.000 vkbridge-server W probe: something $it is off\n" }
        val f = log("vkbridge-server.log", lines, special)
        val keep = 1L shl 20
        val out = SessionLogShare.cut(f, File(tmp.root, "cut-server.log"), keep)
        val text = out.readText()
        assertTrue("cut to ${out.length()}", out.length() <= keep)
        assertTrue("no count of the dropped lines", Regex("""\[\d+ more warning/error lines left out\]""").containsMatchIn(text))
        // the newest of the middle are the ones kept
        assertTrue(text.contains("something 89999 is off\n"))
        assertFalse(text.contains("something 20000 is off\n"))
    }

    @Test fun otherLogsAreCutAsBefore() {
        val lines = 120_000
        val errors = mapOf(50_000 to "12:01:00.000 vkbridge-server E vkQueueSubmit returned -2\n")
        val f = log("session.log", lines, errors)
        val out = SessionLogShare.cut(f, File(tmp.root, "cut-session.log"), 1L shl 20)
        val text = out.readText()
        assertFalse(text.contains(errors.values.first()))
        assertTrue(text.contains(" bytes left out]\n"))
    }
}
