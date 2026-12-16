package com.droiddeck.launcher.gpu

import org.junit.Assert.assertEquals
import org.junit.Test

/** DIAG-EVERYTHING R5: the clocks line also says the battery level and what it charges from. */
class BatteryLevelFieldTest {
    @Test fun levelAndPlugFollowTheTemperature() {
        assertEquals(" 78% ac", BatteryTemperature.levelField(78, 1))
        assertEquals(" 5% bat", BatteryTemperature.levelField(5, 0))
        assertEquals(" 50% usb", BatteryTemperature.levelField(50, 2))
        assertEquals(" 50% wireless", BatteryTemperature.levelField(50, 4))
        assertEquals("", BatteryTemperature.levelField(null, null))
    }
}
