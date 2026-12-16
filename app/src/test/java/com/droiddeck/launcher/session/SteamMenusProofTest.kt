package com.droiddeck.launcher.session

import com.droiddeck.launcher.session.SessionPrefs.STEAM_MENUS_AUTO
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * Steam's menus on an older Mali move to the GPU one family at a time, each on a device run of its own (
 * automatic vs Setup's GPU on the same screen, frames on screen at least 2x, every picture right, no GPU-process failure).
 * A family row names its proof, and the session log says which proof moved this phone, so a player log reads the reason
 * without a code search. Since 11-24 a family without a row, or a driver below a row's, tries the GPU once
 * per driver (SteamMenusTrialTest); an unreadable driver keeps software; Arm's r54p1 is driver_version "54.1.0".
 */
class SteamMenusProofTest {
    @Test
    fun everyProvenFamilyMovesOnlyOnR39OrNewer() {
        assertTrue(SessionPrefs.steamMenusProofs().isNotEmpty())
        for ((family, proof) in SessionPrefs.steamMenusProofs()) {
            val device = "$family MC2"
            val min = SessionPrefs.steamMenusMinDriver(family)!!
            assertTrue("$family min r$min", min > SessionPrefs.LAST_SOFTWARE_MENUS_DRIVER)
            assertEquals(device, null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, device, "$min.0.0"))
            assertEquals(device, null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, device, "54.1.0"))
            assertEquals(device, null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, device, "${min - 1}.0.0"))
            assertTrue(device, SessionPrefs.steamMenusPlan(STEAM_MENUS_AUTO, device, "${min - 1}.0.0", null).trial)
            assertFalse(device, SessionPrefs.steamMenusPlan(STEAM_MENUS_AUTO, device, "$min.0.0", null).trial)
            assertEquals(device, null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, device, "38.1.0"))
            assertEquals(device, false, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, device, null))
            assertEquals(device, false, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, device, "garbage"))
            assertTrue("$family has a proof", proof.isNotBlank())
        }
    }

    @Test
    fun theSessionLogNamesTheProofDevice() {
        assertEquals("Mali-G57 on driver r39+, shown on a device (Galaxy A17, Mali-G57 MC2 r54p1, 11-10)",
            SessionPrefs.steamMenusRule(STEAM_MENUS_AUTO, "Mali-G57 MC2", "54.1.0"))
    }

    @Test
    fun familiesWithoutAProofAreTriedOnEveryReadableDriver() {
        val proven = SessionPrefs.steamMenusProofs().keys
        for (family in listOf("Mali-G31", "Mali-G51", "Mali-G52", "Mali-G57", "Mali-G68", "Mali-G71", "Mali-G72", "Mali-G76",
            "Mali-G77", "Mali-G78", "Mali-G610")) {
            if (family in proven) continue
            for (driver in listOf("54.1.0", "49.1.0", "39.0.0", "38.1.0", "26.0.0"))
                assertEquals("$family $driver", null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "$family MC4", driver))
            assertEquals("$family", false, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "$family MC4", null))
            assertEquals("older Mali without a proof row for this driver: trying the GPU on it (trial 1 of 2; a crash or a blank picture moves it to software)",
                SessionPrefs.steamMenusRule(STEAM_MENUS_AUTO, "$family MC4", "49.1.0"))
        }
    }

    @Test
    fun aFamilyNameDoesNotCatchALongerName() {
        // "Mali-G57" must not take "Mali-G570" style names, nor the newer G5xx/G6xx parts outside OLDER_MALI
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G615 MC6", "44.1.0"))
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G710 MC10", "38.1.0"))
    }
}
