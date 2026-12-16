package com.droiddeck.launcher.core

import java.io.File
import java.nio.file.Files
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/** LOG-REVIEW P6.1 / LOG-DESIGN G9: a capped log keeps its start and its newest end, never stops, never grows past the cap. */
class CappedLogTest {
    private val dir = Files.createTempDirectory("capped").toFile()
    @After fun clean() { dir.deleteRecursively() }

    @Test fun theStartStaysTheEndRotatesAndTheTotalIsBounded() {
        val f = File(dir, "vkbridge-clocks.log")
        val log = CappedLog(f, headMax = 1000, tailMax = 500, header = "== header\n")
        for (i in 0 until 2000) log.write("line %05d\n".format(i))
        log.close()
        val head = f.readText()
        assertTrue(head.startsWith("line 00000\n"))
        assertTrue(head, head.trimEnd().endsWith("(the oldest part of it moves to vkbridge-clocks-tail.1.log)"))
        val tail = File(dir, "vkbridge-clocks-tail.log").readText()
        assertTrue(tail, tail.startsWith("== continued from vkbridge-clocks-tail.1.log (the start of the log is in vkbridge-clocks.log)\n== header\n"))
        assertTrue(tail, tail.trimEnd().endsWith("line 01999"))
        assertTrue(File(dir, "vkbridge-clocks-tail.1.log").isFile)
        val total = dir.listFiles()!!.sumOf { it.length() }
        assertTrue("total $total", total <= 1000 + 2 * 500 + 4 * 200)
        assertEquals(listOf("vkbridge-clocks.log", "vkbridge-clocks-tail.1.log", "vkbridge-clocks-tail.log"), log.files().map { it.name })
    }

    @Test fun aShortLogIsOneFile() {
        val f = File(dir, "app.log")
        val log = CappedLog(f, 1000, 500)
        log.write("hello\n")
        log.close()
        assertEquals("hello\n", f.readText())
        assertFalse(File(dir, "app-tail.log").exists())
    }

    @Test fun aLogReopenedPastItsHeadGoesOnInTheTail() {
        val f = File(dir, "x.log").apply { writeText("y".repeat(1200)) }
        val log = CappedLog(f, 1000, 500)
        log.write("next\n")
        log.close()
        assertEquals(1200, f.length())
        assertTrue(File(dir, "x-tail.log").readText().endsWith("next\n"))
    }
}
