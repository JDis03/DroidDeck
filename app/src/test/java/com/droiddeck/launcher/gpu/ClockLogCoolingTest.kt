package com.droiddeck.launcher.gpu

import org.junit.Assert.assertEquals
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

/** K1 (RIVALSWEEP-APP 11-30): kernel cooling devices in the clock log, log only. */
class ClockLogCoolingTest {
    @get:Rule val tmp = TemporaryFolder()

    private fun dev(root: File, n: Int, type: String?, cur: String?, max: String?) = File(root, "cooling_device$n").apply {
        mkdirs()
        type?.let { File(this, "type").writeText("$it\n") }
        cur?.let { File(this, "cur_state").writeText("$it\n") }
        max?.let { File(this, "max_state").writeText("$it\n") }
    }

    @Test fun readableDevicesWithAStateRangeAreKeptInOrder() {
        val root = tmp.newFolder("thermal")
        dev(root, 10, "thermal-gpufreq", "2", "10")
        dev(root, 2, "thermal-cpufreq-4", "0", "15")
        dev(root, 3, "fan-off", "0", "0")       // max 0: nothing to say
        dev(root, 4, null, "1", "3")            // no type: unreadable
        dev(root, 5, "no-cur", null, "3")       // no cur_state
        File(root, "thermal_zone0").mkdirs()
        val c = ClockLogComponent.probeCoolers(root)
        assertEquals(5, c.listed)
        assertEquals(listOf("thermal-cpufreq-4", "thermal-gpufreq"), c.picked.map { it.type })
        assertEquals(listOf(15L, 10L), c.picked.map { it.max })
    }

    @Test fun missingDirectoryListsNothing() {
        assertEquals(0, ClockLogComponent.probeCoolers(File(tmp.root, "absent")).listed)
    }

    @Test fun onlyCappingDevicesArePrinted() {
        val a = ClockLogComponent.Cooler("cpufreq-cpu4", "/x", 15)
        val b = ClockLogComponent.Cooler("gpufreq", "/y", 10)
        assertEquals(" | cooling 0", ClockLogComponent.coolingText(listOf(a to 0L, b to 0L)))
        assertEquals(" | cooling gpufreq 2/10", ClockLogComponent.coolingText(listOf(a to 0L, b to 2L)))
        assertEquals(" | cooling cpufreq-cpu4 ?/15 gpufreq 2/10", ClockLogComponent.coolingText(listOf(a to null, b to 2L)))
    }

    @Test fun headerSaysWhyNothingIsRead() {
        assertEquals("cooling devices: none listed\n", ClockLogComponent.coolersHeader(ClockLogComponent.Coolers(0, emptyList())))
        assertEquals("cooling devices: 3 listed, none readable\n", ClockLogComponent.coolersHeader(ClockLogComponent.Coolers(3, emptyList())))
    }
}
