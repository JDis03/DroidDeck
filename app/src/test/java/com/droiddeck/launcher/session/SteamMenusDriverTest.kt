package com.droiddeck.launcher.session

import com.droiddeck.launcher.session.SessionPrefs.STEAM_MENUS_AUTO
import com.droiddeck.launcher.session.SessionPrefs.STEAM_MENUS_GPU
import com.droiddeck.launcher.session.SessionPrefs.STEAM_MENUS_SOFTWARE
import org.junit.Assert.assertEquals
import org.junit.Test

/**
 * "Steam menus: automatic" moves an older Mali to the GPU only where that was shown on a device: Mali-G57 with
 * Arm's r39 driver or newer (Galaxy A17, G57 MC2 r54p1, 11-10: software 4.6 fps, GPU 20.1 fps, picture right).
 * Since 11-24 every other older Mali, and r38 and older, tries the GPU once per driver
 * (SteamMenusTrialTest: a crash or a blank picture moves it to software); an unreadable driver keeps software. A Setup pick
 * wins both ways.
 * Arm encodes r54p1 as driver_version "54.1.0".
 */
class SteamMenusDriverTest {
    @Test
    fun g57OnR39OrNewerGetsTheGpu() {
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G57 MC2", "54.1.0"))
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G57 MC3", "39.0.0"))
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G57", "49.1.0"))
    }

    @Test
    fun g57OnR38OrOlderIsTriedAndAnUnknownDriverStaysInSoftware() {
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G57 MC2", "38.1.0"))
        assertEquals(false, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G57 MC2", null))
        assertEquals(false, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G57 MC2", "garbage"))
    }

    @Test
    fun otherOlderMalisAreTriedOnEveryReadableDriver() {
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G68 MC4", "48.0.0"))
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G52", "39.0.0"))
        assertEquals(false, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G52 MC2", null))
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G68 MC4", "38.1.0"))
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G77 MC9", "54.1.0"))
        assertEquals(false, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G76", "garbage"))
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G610 MC6", "49.1.0"))
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G31 MP2", "54.1.0"))
    }

    @Test
    fun newerGpusAndSetupChoicesAreUnchanged() {
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G720-Immortalis MC12", "44.1.0"))
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G615 MC6", "44.1.0"))
        assertEquals(true, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_GPU, "Mali-G68 MC4", "38.1.0"))
        assertEquals(true, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_GPU, "Mali-G52", null))
        assertEquals(false, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_SOFTWARE, "Mali-G57 MC2", "54.1.0"))
        assertEquals(false, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_SOFTWARE, "Mali-G720-Immortalis MC12", "44.1.0"))
    }
    @Test
    fun theSessionLogNamesTheRuleThatApplied() {
        val r = { mode: String, device: String, driver: String? -> SessionPrefs.steamMenusRule(mode, device, driver) }
        assertEquals("Mali-G57 on driver r39+, shown on a device (Galaxy A17, Mali-G57 MC2 r54p1, 11-10)", r(STEAM_MENUS_AUTO, "Mali-G57 MC2", "54.1.0"))
        assertEquals("older Mali without a proof row for this driver: trying the GPU on it (trial 1 of 2; a crash or a blank picture moves it to software)", r(STEAM_MENUS_AUTO, "Mali-G57 MC2", "38.1.0"))
        assertEquals("older Mali without a proof row for this driver: trying the GPU on it (trial 1 of 2; a crash or a blank picture moves it to software)", r(STEAM_MENUS_AUTO, "Mali-G76", "49.1.0"))
        assertEquals("older Mali, driver unreadable: software (a trial needs the driver to keep its result)", r(STEAM_MENUS_AUTO, "Mali-G76", null))
        assertEquals("chosen in Setup", r(STEAM_MENUS_GPU, "Mali-G68 MC4", "38.1.0"))
        assertEquals("chosen in Setup", r(STEAM_MENUS_SOFTWARE, "Mali-G720-Immortalis MC12", "44.1.0"))
        assertEquals("the session's default", r(STEAM_MENUS_AUTO, "Mali-G720-Immortalis MC12", "44.1.0"))
    }
}
