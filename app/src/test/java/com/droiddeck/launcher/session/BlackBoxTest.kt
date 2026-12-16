package com.droiddeck.launcher.session

import java.io.File
import java.nio.file.Files
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** LOG-DESIGN G6: the server's ring (256-byte records, written in a circle) becomes blackbox.txt, newest last. */
class BlackBoxTest {
    private val dir = Files.createTempDirectory("bb").toFile()
    @After fun clean() { dir.deleteRecursively() }

    private fun rec(wall: Long, mono: Long, rest: String) = ("$wall $mono $rest").padEnd(255) + "\n"

    @Test fun theRingIsReadInTimeOrderNotSlotOrder() {
        // slots 0..2 hold seconds 4, 5, 6 (wrapped); 3 holds second 3
        val text = rec(1_000_004_000, 4000, "mem 900 rss 80 | 42 re3.exe c+3 w0 l0") + rec(1_000_005_000, 5000, "mem 880 rss 80 | 42 re3.exe c+0 w1 l0 vkWaitForFences 3s running") +
            rec(1_000_006_000, 6000, "mem 870 rss 81") + rec(1_000_003_000, 3000, "mem 910 rss 79")
        File(dir, BlackBox.RING).writeText(text)
        val out = BlackBox.render(dir)!!.readLines().filter { it.isNotEmpty() && it[0].isDigit() }
        assertEquals(4, out.size)
        assertTrue(out.first(), out.first().endsWith("mem 910 rss 79"))
        assertTrue(out[2], out[2].contains("vkWaitForFences 3s running"))
        assertTrue(out.last(), out.last().endsWith("mem 870 rss 81"))
    }

    @Test fun noRingNoText() {
        assertNull(BlackBox.render(dir))
        File(dir, BlackBox.RING).writeBytes(ByteArray(256))
        assertNull(BlackBox.render(dir))
    }
}
