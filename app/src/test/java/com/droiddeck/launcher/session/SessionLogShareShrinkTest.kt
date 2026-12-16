package com.droiddeck.launcher.session

import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config
import java.io.File

/* A player's Send logs failed with java.io.EOFException in SessionLogShare.cut. The share plan measured a log, the game kept
 * rotating/rewriting it, and cut() then read a head sized from the plan: the file was shorter, readFully ran out. One file that
 * changed under the share must never fail the whole Send. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class SessionLogShareShrinkTest {
    @get:Rule val tmp = TemporaryFolder()

    private fun line(i: Int) = "12:00:00.000 vkbridge-server I frames: window $i fps 30.0\n"

    private fun write(f: File, lines: Int) = f.bufferedWriter().use { w -> for (i in 0 until lines) w.write(line(i)) }

    @Test fun aFileThatShrankAfterThePlanIsCutWithWhatIsLeft() {
        val f = File(tmp.root, "vkbridge-server.log")
        write(f, 40_000)  // ~2.3 MB when planned
        val keep = 1L shl 20
        assertTrue(f.length() > keep)
        write(f, 100)  // rotated/rewritten to ~6 KB before the cut reads it
        val out = SessionLogShare.cut(f, File(tmp.root, "cut.log"), keep)
        val text = out.readText()
        assertTrue(text.startsWith(line(0)))
        assertTrue("what was left of the file is kept", text.contains(line(99)))
    }

    @Test fun aFileThatShrankToJustUnderTheCapIsStillCut() {
        val f = File(tmp.root, "vkbridge-server.log")
        write(f, 40_000)
        val keep = 1L shl 20
        f.writeBytes(f.readBytes().copyOf((keep / 2).toInt()))  // between a quarter of keep and keep
        val out = SessionLogShare.cut(f, File(tmp.root, "cut.log"), keep)
        assertTrue(out.length() > 0)
    }

    @Test fun aFileThatVanishedOrEmptiedDoesNotThrow() {
        val f = File(tmp.root, "vkbridge-server.log")
        write(f, 40_000)
        f.writeText("")
        val out = SessionLogShare.cut(f, File(tmp.root, "cut.log"), 1L shl 20)
        assertTrue(out.exists())
    }

    /* Memory bound (a guard, already true): the zip entry of a log is streamed through 8 KB reads and one line at a time; a
     * file of one 12 MB line is never held whole (the longest piece written to the zip is far below the file). */
    @Test fun aHugeSingleLineLogIsNeverHeldWhole() {
        val f = File(tmp.root, "one-line.log")
        f.bufferedWriter().use { w -> repeat(12 * 1024) { w.write("x".repeat(1024)) } }
        var longest = 0
        val sink = object : java.io.Writer() {
            override fun write(cbuf: CharArray, off: Int, len: Int) { longest = maxOf(longest, len) }
            override fun write(str: String) { longest = maxOf(longest, str.length) }
            override fun flush() {}
            override fun close() {}
        }
        com.droiddeck.launcher.core.LogRedactor.scrubForShare(f, sink)
        assertTrue("wrote a piece of $longest chars", longest <= 1 shl 20)
    }
}
