package com.droiddeck.launcher.session

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class SteamMenuIdleTest {
    private val t0 = 1_000_000L

    @Test fun limitsAfterTwoSecondsWithoutInput() {
        assertFalse(SteamMenuIdle.capped(true, true, t0 + SteamMenuIdle.IDLE_MS - 1, t0))
        assertTrue(SteamMenuIdle.capped(true, true, t0 + SteamMenuIdle.IDLE_MS, t0))
        assertTrue(SteamMenuIdle.capped(true, true, t0 + 60_000, t0))
    }

    @Test fun inputLiftsTheLimitAtOnce() {
        val capped = SteamMenuIdle.capped(true, true, t0 + 10_000, t0)
        val afterInput = SteamMenuIdle.capped(true, true, t0 + 10_001, t0 + 10_000)
        assertTrue(capped)
        assertFalse(afterInput)
    }

    @Test fun neverWhileAGameHasFocus() {
        assertFalse(SteamMenuIdle.capped(true, false, t0 + 60_000, t0))
    }

    @Test fun neverWhenSwitchedOff() {
        assertFalse(SteamMenuIdle.capped(false, true, t0 + 60_000, t0))
        assertFalse(SteamMenuIdle.capped(false, false, t0 + 60_000, t0))
    }

    @Test fun aRestingStickIsNotInput() {
        assertFalse(SteamMenuIdle.stickActive(0.02f, -0.05f, 0f, 0.1f, 0f, 0f, 0f, 0f))
        assertTrue(SteamMenuIdle.stickActive(0f, -0.6f, 0f, 0f, 0f, 0f, 0f, 0f))
        assertTrue(SteamMenuIdle.stickActive(0f, 0f, 0f, 0f, 1f, 0f, 0f, 0f))
        assertTrue(SteamMenuIdle.stickActive(0f, 0f, 0f, 0f, 0f, 0f, 0f, 0.9f))
    }

    @Test fun theLimitIsSixtyFps() {
        assertEquals(60, SteamMenuIdle.FPS)
    }

    @Test fun switchLineInTheEnvFile() {
        val key = "DD_STEAM_MENU_IDLE_CAP"
        assertTrue(SessionPrefs.envSwitchOn("$key=1\n", key))
        assertTrue(SessionPrefs.envSwitchOn("A=2\n  $key=\"true\"\n", key))
        assertFalse(SessionPrefs.envSwitchOn("$key=0\n", key))
        assertFalse(SessionPrefs.envSwitchOn("# $key=1\n", key))
        assertFalse(SessionPrefs.envSwitchOn("$key=1\n$key=0\n", key))   // the last line wins
        assertFalse(SessionPrefs.envSwitchOn(null, key))
        assertFalse(SessionPrefs.envSwitchOn("DD_STEAM_MENU_IDLE_CAP_X=1\n", key))
    }
}
