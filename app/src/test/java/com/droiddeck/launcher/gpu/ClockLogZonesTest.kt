package com.droiddeck.launcher.gpu

import org.junit.Assert.assertEquals
import org.junit.Test

/** LOG-DESIGN G3 (thermal zones that answer quickly, status changes as they happen), test 9's host half. */
class ClockLogZonesTest {
    private fun z(type: String, ms: Double, c: Double?) = ClockLogComponent.Zone(type, "/sys/class/thermal/$type/temp", ms, c)

    @Test fun onlyReadableSaneAndQuickZonesAreKeptAtMostEightPreferredFirst() {
        val probed = listOf(
            z("pmic", 0.1, 40.0), z("slow-i2c", 25.0, 41.0), z("refused", 0.1, null), z("bogus", 0.1, 900.0),
            z("battery", 0.2, 33.0), z("cpu-big", 0.3, 55.0), z("gpu0", 0.3, 50.0),
        ) + (1..10).map { z("misc$it", 0.1, 30.0 + it) }
        val picked = ClockLogComponent.pickZones(probed)
        assertEquals(ClockLogComponent.ZONES_MAX, picked.size)
        assertEquals(listOf("cpu-big", "gpu0", "battery"), picked.take(3).map { it.type })
        assertEquals(emptyList<String>(), picked.map { it.type }.filter { it in setOf("slow-i2c", "refused", "bogus") })
    }

    @Test fun zoneValuesAndStatusChangesAreShortReadableText() {
        assertEquals(" | zones cpu 52.0 gpu ?", ClockLogComponent.zonesText(listOf("cpu" to 52.0, "gpu" to null)))
        assertEquals("13:39:41 thermal status 0 -> 2 (MODERATE)\n", ClockLogComponent.thermalChange("13:39:41", 0, 2))
        assertEquals("13:39:41 thermal status ? -> 1 (LIGHT)\n", ClockLogComponent.thermalChange("13:39:41", -1, 1))
        assertEquals(52.5, ClockLogComponent.celsius(52500), 0.0)
        assertEquals(41.0, ClockLogComponent.celsius(41), 0.0)
    }
}
