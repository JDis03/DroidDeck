package com.droiddeck.launcher.core

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/** DIAG-EVERYTHING R5/R6/R9: phone performance/power settings by name, where droiddeck-env came from, the app's standby bucket. */
class DeviceReportDiagTest {
    @Test fun powerAndGameModeKeysAreKeptOthersAreNot() {
        for (k in listOf("low_power", "game_mode_samsung", "peak_refresh_rate", "thermal_limit_refresh_rate", "power_mode", "performance_mode",
                "battery_saver_constants", "gamebooster_enabled", "min_fps"))
            assertTrue(k, DeviceReport.perfSettingWanted(k))
        for (k in listOf("bluetooth_name", "android_id", "wifi_ssid", "lock_screen_owner_info", "screen_brightness"))
            assertFalse(k, DeviceReport.perfSettingWanted(k))
    }

    @Test fun theEnvFilesOriginIsSaid() {
        val t = DeviceReport.envFileOrigin(1762600000000L, 120, 10234)
        assertTrue(t, t.contains("120 bytes"))
        assertTrue(t, t.contains("owner uid 10234"))
        assertTrue(t, t.contains("the app never writes this file"))
        assertTrue(DeviceReport.envFileOrigin(1762600000000L, 0, null).contains("owner unknown"))
    }

    @Test fun standbyBucketsHaveTheirPlatformNames() {
        assertEquals("ACTIVE", DeviceReport.standbyBucketName(10))
        assertEquals("RARE", DeviceReport.standbyBucketName(40))
        assertEquals("RESTRICTED", DeviceReport.standbyBucketName(45))
        assertEquals("BUCKET_7", DeviceReport.standbyBucketName(7))
    }
}
