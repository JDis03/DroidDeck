package com.droiddeck.launcher.hud

import org.junit.Assert.assertEquals
import org.junit.Test

class HudRedrawGateTest {
    @Test fun redrawsOnEveryNewFrameCount() {
        val gate = HudRedrawGate()
        assertEquals(listOf(true, true, true), listOf(1L, 2L, 3L).map(gate::next))
    }

    @Test fun oneRedrawAfterTheFramesStopThenNoneUntilFramesCome() {
        val gate = HudRedrawGate()
        assertEquals(true, gate.next(10))
        assertEquals("the redraw that shows the stop", true, gate.next(10))
        repeat(28) { assertEquals("no redraw on the timer alone", false, gate.next(10)) }
        assertEquals("frames again", true, gate.next(11))
        assertEquals(true, gate.next(11))
        assertEquals(false, gate.next(11))
    }

    @Test fun aHudWithNoGameDrawsItsFirstValuesOnce() {
        val gate = HudRedrawGate()
        assertEquals(true, gate.next(0))
        assertEquals(true, gate.next(0))
        assertEquals(false, gate.next(0))
    }

    @Test fun aResetCountStillRedraws() {
        val gate = HudRedrawGate()
        gate.next(500); gate.next(500); gate.next(500)
        assertEquals(true, gate.next(501))
    }
}
