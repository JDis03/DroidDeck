package com.droiddeck.launcher.core

import java.io.File
import java.nio.file.Files
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** LOG-DESIGN G12 (what the phone did not let us read) and G6 (the phone restarted: shown, not inferred; a player log). */
class ReadabilityBootTest {
    @After fun clear() = Readability.reset()

    @Test fun refusedAndMissingSourcesAreListedWithWhyAndTheNewestStateWins() {
        Readability.refused("thermal zones", "/sys/class/thermal: Permission denied")
        Readability.ok("gpu clock", "/sys/class/misc/mali0/device/cur_freq")
        Readability.absent("thermal headroom", "not supported (NaN)")
        Readability.refused("boot id", "x")
        Readability.ok("boot id")
        val text = Readability.section()
        assertTrue(text, text.contains("What this phone did not let us read"))
        assertTrue(text, text.contains("thermal zones: refused (/sys/class/thermal: Permission denied)"))
        assertTrue(text, text.contains("thermal headroom: not on this phone (not supported (NaN))"))
        assertFalse(text, text.contains("boot id: refused"))
        assertTrue(text, text.contains("Read: gpu clock (/sys/class/misc/mali0/device/cur_freq), boot id"))
    }

    @Test fun anEmptyListSaysNothingWasProbedRatherThanAllRead() {
        assertTrue(Readability.section().contains("no source was probed"))
        Readability.ok("cpufreq")
        assertTrue(Readability.section().contains("every source the session tried answered"))
    }

    @Test fun aDifferentBootIdIsARestartWithTheLastWriteAndTheNewBootTime() {
        val then = BootInfo.Boot("aaaa", 412, 1_000_000L)
        val now = BootInfo.Boot("bbbb", 413, 1_700_000_000_000L)
        val s = BootInfo.restartSentence(then, now, 1_699_999_900_000L)!!
        assertTrue(s, s.startsWith("The phone restarted while this session ran: its boot id changed."))
        assertTrue(s, s.contains("(boot count 412 -> 413)"))
        assertTrue(s, s.contains("last write to these logs "))
        assertTrue(s, s.contains("phone booted again at "))
    }

    @Test fun aBootLongAfterTheLogsStoppedIsNotCalledTheCause() {
        val s = BootInfo.restartSentence(BootInfo.Boot("a", 1, 0L), BootInfo.Boot("b", 2, 4_000_000L), 1_000_000L)!!
        assertTrue(s, s.startsWith("The phone has restarted since this session (its boot id changed), but 50 min after its logs stopped"))
        assertTrue(s, s.contains("may not be what ended it"))
    }

    @Test fun theSameBootIsNoRestartEvenIfTheClockMoved() {
        assertNull(BootInfo.restartSentence(BootInfo.Boot("aaaa", 412, 0L), BootInfo.Boot("aaaa", 412, 9_000_000L), null))
    }

    @Test fun withoutABootIdTheCountDecidesThenTheBootTime() {
        assertTrue(BootInfo.restartSentence(BootInfo.Boot(null, 7, 0L), BootInfo.Boot(null, 8, 0L), null)!!.contains("boot count changed"))
        assertNull(BootInfo.restartSentence(BootInfo.Boot(null, 7, 0L), BootInfo.Boot(null, 7, 0L), null))
        assertTrue(BootInfo.restartSentence(BootInfo.Boot(null, null, 0L), BootInfo.Boot(null, null, 120_000L), null)!!.contains("weakest sign"))
        assertNull(BootInfo.restartSentence(BootInfo.Boot(null, null, 0L), BootInfo.Boot(null, null, 30_000L), null))
    }

    @Test fun bootTxtRoundTripsAndAMissingIdStaysMissing() {
        val dir = Files.createTempDirectory("boot").toFile()
        try {
            BootInfo.write(dir, BootInfo.Boot("3f1e-77", null, 123L))
            assertEquals(BootInfo.Boot("3f1e-77", null, 123L), BootInfo.read(dir))
            BootInfo.write(dir, BootInfo.Boot(null, 5, 9L))
            assertEquals(BootInfo.Boot(null, 5, 9L), BootInfo.read(dir))
            assertNull(BootInfo.read(File(dir, "nope")))
        } finally {
            dir.deleteRecursively()
        }
    }
}
