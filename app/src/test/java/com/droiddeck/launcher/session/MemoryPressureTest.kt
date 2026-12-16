package com.droiddeck.launcher.session

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

/**
 * The 10 s Memory line names the memory pressure and the refault rate, the two things Android's low-memory killer acts on
 * (players' phones killed the app at swap full + thrashing; lmkd's own reason line cannot be read by an app).
 */
class MemoryPressureTest {
    private val psi = """
        some avg10=12.50 avg60=4.10 avg300=1.00 total=123456
        full avg10=3.25 avg60=1.00 avg300=0.20 total=45678
    """.trimIndent()

    @Test fun pressureComesFromPsi() {
        assertEquals(12.50 to 3.25, MemoryPressure.parsePsi(psi))
        assertNull(MemoryPressure.parsePsi("garbage"))
    }

    @Test fun refaultsSumAnonAndFileOrTheOldSingleCounter() {
        assertEquals(1500L, MemoryPressure.parseRefaults("pgfault 9\nworkingset_refault_anon 1000\nworkingset_refault_file 500\n"))
        assertEquals(700L, MemoryPressure.parseRefaults("workingset_refault 700\n"))
        assertNull(MemoryPressure.parseRefaults("pgfault 9\n"))
    }

    @Test fun theLinePartSaysPressureAndRefaultsPerSecondOrUnknown() {
        assertEquals(" | psi some 12.5 full 3.3, refault 120/s", MemoryPressure.part(12.50 to 3.25, 1200L, 10_000L))
        assertEquals(" | psi ?, refault ?", MemoryPressure.part(null, null, 10_000L))
    }
}
