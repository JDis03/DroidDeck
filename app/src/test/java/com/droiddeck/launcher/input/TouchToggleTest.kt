package com.droiddeck.launcher.input

import org.junit.Assert.assertEquals
import org.junit.Test

/** The touchscreen quick button: off remembers the mode, on brings it back (android-free). */
class TouchToggleTest {
    @Test fun offRemembersTheCurrentMode() {
        assertEquals(TouchToggle.Step("off", "direct"), TouchToggle.next("direct", "auto"))
        assertEquals(TouchToggle.Step("off", "gestures"), TouchToggle.next("gestures", "direct"))
    }

    @Test fun onBringsTheRememberedModeBack() {
        assertEquals(TouchToggle.Step("touchpad", "touchpad"), TouchToggle.next("off", "touchpad"))
        assertEquals(TouchToggle.Step("auto", "auto"), TouchToggle.next("off", "auto"))
    }

    @Test fun anUnusableMemoryFallsBackToAuto() {
        assertEquals(TouchToggle.Step("auto", "off"), TouchToggle.next("off", "off"))
        assertEquals(TouchToggle.Step("auto", ""), TouchToggle.next("off", ""))
    }

    @Test fun twoPressesAreAnIdentity() {
        for (mode in listOf("auto", "touchpad", "direct", "gestures")) {
            val a = TouchToggle.next(mode, "auto")
            assertEquals(mode, TouchToggle.next(a.mode, a.saved).mode)
        }
    }

    @Test fun theModeNamesAreTheAppsOwn() {
        assertEquals("off", TouchToggle.OFF)
        assertEquals("auto", TouchToggle.AUTO)
    }
}
