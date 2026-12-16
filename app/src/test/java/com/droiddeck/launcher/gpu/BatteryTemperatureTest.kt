package com.droiddeck.launcher.gpu

import android.content.Intent
import android.os.BatteryManager
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class BatteryTemperatureTest {
    @Test fun tenthsOfADegreeShowWithOneDecimal() {
        assertEquals("41.3C", BatteryTemperature.text(413))
        assertEquals("30.0C", BatteryTemperature.text(300))
        assertEquals("0.5C", BatteryTemperature.text(5))
        assertEquals("-2.0C", BatteryTemperature.text(-20))
    }

    @Test fun anUnknownTemperatureShowsAQuestionMark() {
        assertEquals("?", BatteryTemperature.text(null))
    }

    @Test fun theClockLineEndsWithTheBatteryTemperature() {
        assertEquals(" | batt 41.3C", BatteryTemperature.clockField(413))
        assertEquals(" | batt ?", BatteryTemperature.clockField(null))
    }

    @Test fun theStickyBatteryIntentGivesTenths() {
        val app = RuntimeEnvironment.getApplication()
        app.sendStickyBroadcast(Intent(Intent.ACTION_BATTERY_CHANGED).putExtra(BatteryManager.EXTRA_TEMPERATURE, 413))
        assertEquals(413, BatteryTemperature.readTenths(app))
    }

    @Test fun noTemperatureExtraMeansUnknownNotZero() {
        val app = RuntimeEnvironment.getApplication()
        app.sendStickyBroadcast(Intent(Intent.ACTION_BATTERY_CHANGED).putExtra(BatteryManager.EXTRA_LEVEL, 50))
        assertNull(BatteryTemperature.readTenths(app))
    }
}
