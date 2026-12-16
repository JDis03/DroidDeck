package com.droiddeck.launcher.session

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/** Held-back upstream behaviour is off unless droiddeck-env says DD_UPSTREAM_<NAME>=1. */
class UpstreamSwitchesTest {
    @Test fun nothingIsOnWithoutTheFile() {
        assertTrue(UpstreamSwitches.parse(null).isEmpty())
        assertTrue(UpstreamSwitches.parse("").isEmpty())
    }

    @Test fun onlyDdUpstreamLinesAreRead() {
        val s = UpstreamSwitches.parse("# comment\nDD_DIAG_ALL=0\n  DD_UPSTREAM_STEAM_LIMITS_PANEL=1  \nDD_UPSTREAM_CEF_ANGLE=0\n")
        assertEquals(mapOf("DD_UPSTREAM_STEAM_LIMITS_PANEL" to "1", "DD_UPSTREAM_CEF_ANGLE" to "0"), s)
    }

    @Test fun theSwitchNameIsStable() {
        assertEquals("DD_UPSTREAM_STEAM_LIMITS_PANEL", UpstreamSwitches.STEAM_LIMITS_PANEL)
    }
}

/**
 * Upstream's content-rate panel mode (ContentCadence -> PerfMode) is held back on MaliBridge (upstream behaviour that changes
 * working devices stays off until measured on our line). Bright Memory: Infinite DX11 on a G720 tablet (120 Hz panel) ran at a steady
 * 24-27 fps; t87 logged 'perf: steady content rate 24 fps' and SurfaceFlinger then ran the panel at 30 Hz (activeMode id 2, vsync 33.3 ms),
 * the compositor's fence wait doubled (0.6 -> 1.1 ms) and the game lost ~1 fps against test85 (no content cadence) at the same spot.
 */
class ContentCadenceHeldBackTest {
    private val panel = intArrayOf(30, 60, 120)
    private fun brightMemory(): ContentCadence {
        val c = ContentCadence()
        for (fps in intArrayOf(25, 24, 25, 24, 24, 25, 24, 24, 25, 24)) c.note(fps, panel)
        return c
    }

    @Test fun brightMemorysSamplesEngageTheCadence() {
        assertEquals(24, brightMemory().rate) // the t87 app.log line: 'perf: steady content rate 24 fps'
    }

    @Test fun heldBackTheSteadyRateDoesNotReachThePacing() {
        val c = brightMemory()
        assertEquals(0, PerfMode.pacedRate(0, 0, 0, UpstreamSwitches.steadyRate(c.rate, on = false)))
    }

    @Test fun turnedOnItDoes() {
        val c = brightMemory()
        assertEquals(24, PerfMode.pacedRate(0, 0, 0, UpstreamSwitches.steadyRate(c.rate, on = true)))
    }

    @Test fun theSwitchNameIsStable() {
        assertEquals("DD_UPSTREAM_CONTENT_CADENCE", UpstreamSwitches.CONTENT_CADENCE)
    }
}
