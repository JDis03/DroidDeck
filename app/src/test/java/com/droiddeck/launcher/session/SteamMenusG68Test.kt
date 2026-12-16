package com.droiddeck.launcher.session

import com.droiddeck.launcher.session.SessionPrefs.STEAM_MENUS_AUTO
import org.junit.Assert.assertEquals
import org.junit.Test

/**
 * Mali-G68 on Arm's r49 driver gets Steam's menus on the GPU in automatic mode. The proof is a player's Galaxy A34
 * (Dimensity 1080, Mali-G68 MC4 r49p1) that ran its menus on the GPU (Setup's pick) in 25 Steam sessions, 11-08..11-16.
 * Those sessions read 15-40 fps of menus with 0 GPU-process failures, and games were started from those menus in every
 * session; software menus on another r49 G68 read 4.9-9.4 fps. The row asks for the proven driver (r49), not the generic
 * r39. Since 11-24 r48 and older try the GPU once per driver (SteamMenusTrialTest); an unreadable driver
 * keeps software.
 */
class SteamMenusG68Test {
    @Test
    fun g68OnR49OrNewerGetsTheGpu() {
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G68 MC4", "49.1.0"))
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G68", "54.1.0"))
    }

    @Test
    fun g68BelowR49IsTriedAndAnUnknownDriverStaysInSoftware() {
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G68 MC4", "48.0.0"))
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G68 MC4", "39.0.0"))
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G68", "38.1.0"))
        assertEquals(false, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G68 MC4", null))
    }

    @Test
    fun theSessionLogNamesTheG68Proof() {
        assertEquals("Mali-G68 on driver r49+, shown on a device (player Galaxy A34, Mali-G68 MC4 r49p1, 25 sessions 11-08..11-16)",
            SessionPrefs.steamMenusRule(STEAM_MENUS_AUTO, "Mali-G68 MC4", "49.1.0"))
        assertEquals("older Mali without a proof row for this driver: trying the GPU on it (trial 1 of 2; a crash or a blank picture moves it to software)",
            SessionPrefs.steamMenusRule(STEAM_MENUS_AUTO, "Mali-G68 MC4", "39.0.0"))
    }

    @Test
    fun g57KeepsItsR39Row() {
        assertEquals(null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G57 MC2", "39.0.0"))
        assertEquals("older Mali without a proof row for this driver: trying the GPU on it (trial 1 of 2; a crash or a blank picture moves it to software)",
            SessionPrefs.steamMenusRule(STEAM_MENUS_AUTO, "Mali-G57 MC2", "38.1.0"))
    }
}
