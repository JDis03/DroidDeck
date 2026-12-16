package com.droiddeck.launcher.session

import com.droiddeck.launcher.session.SessionPrefs.STEAM_MENUS_AUTO
import com.droiddeck.launcher.session.SessionPrefs.STEAM_MENUS_GPU
import com.droiddeck.launcher.session.SessionPrefs.STEAM_MENUS_SOFTWARE
import org.junit.Assert.assertEquals
import org.junit.Test

class SteamMenusTest {
    @Test
    fun automaticDrawsSteamsMenusInSoftwareOnlyOnOlderMaliGpus() {
        assertEquals(false, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G57 MC2"))
        assertEquals(false, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G610 MC6"))
        assertEquals(false, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G68 MC4"))
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G710 MC10"))
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G615 MC6"))
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G720-Immortalis MC12"))
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, ""))
    }

    @Test
    fun aChoiceInSetupWinsOverTheGpuModel() {
        assertEquals(true, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_GPU, "Mali-G68 MC4"))
        assertEquals(false, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_SOFTWARE, "Mali-G720-Immortalis MC12"))
    }
    // PVMENUS 2026-11-11: software menus on PowerVR route Steam's UI through the runtime's Zink, which draws it grey on
    // PowerVR (rc4 Mesa). The Pixel 10's D-Series DXT takes the session default (GPU, with droiddeck-session's
    // two-failed-sessions fallback to software); the Pixel 11's C-Series CXTP stays in software (its GPU lock-up while
    // scrolling Steam is not ruled out).
    @Test
    fun automaticKeepsSteamsMenusOnTheGpuOnThePixel10sPowerVr() {
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "PowerVR D-Series DXT-48-1536"))
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "PowerVR DXT-48-1536"))
    }

    @Test
    fun automaticStillDrawsSteamsMenusInSoftwareOnOtherPowerVrGpus() {
        assertEquals(false, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "PowerVR C-Series CXTP-48-1536"))
        assertEquals(false, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "PowerVR B-Series BXM-8-256"))
        assertEquals(false, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "PowerVR Rogue GE8320"))
    }

    @Test
    fun aChoiceInSetupWinsOnPowerVr() {
        assertEquals(false, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_SOFTWARE, "PowerVR D-Series DXT-48-1536"))
        assertEquals(true, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_GPU, "PowerVR D-Series DXT-48-1536"))
        assertEquals(true, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_GPU, "PowerVR C-Series CXTP-48-1536"))
    }

    @Test
    fun otherGpusAreUnchanged() {
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Adreno (TM) 830"))
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Maleoon 910"))
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G715-Immortalis MC11"))
        assertEquals(false, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G76 MC4"))
    }
}
