package com.droiddeck.launcher.session

import org.junit.Assert.assertEquals
import org.junit.Test

class OutputPacingTest {
    @Test fun phoneOutputIsUnpaced() {
        assertEquals(SessionPrefs.FPS_UNPACED, SessionPrefs.compositorFpsLimit(0))
    }

    @Test fun sessionLimitPacesThePhone() {
        assertEquals(45, SessionPrefs.compositorFpsLimit(0, 45))
    }

    @Test fun sessionLimitNeverExceedsTheGlassesRate() {
        assertEquals(60, SessionPrefs.compositorFpsLimit(60, 90))
        assertEquals(30, SessionPrefs.compositorFpsLimit(60, 30))
    }

    @Test fun pictureInPictureHoldsTheSessionToThirty() {
        assertEquals(SessionPrefs.PIP_FPS, SessionPrefs.compositorFpsLimit(0, pip = true))
        assertEquals(SessionPrefs.PIP_FPS, SessionPrefs.compositorFpsLimit(0, 60, pip = true))
        assertEquals(20, SessionPrefs.compositorFpsLimit(0, 20, pip = true))
    }

    @Test fun pictureInPictureKeepsTheGlassesRate() {
        assertEquals(60, SessionPrefs.compositorFpsLimit(60, pip = true))
    }

    @Test fun mirroringKeepsTheGlassesRate() {
        assertEquals(60, SessionPrefs.compositorFpsLimit(60))
    }

    // The Steam client left alone (SteamMenuIdle): lowers a limit above 60, nothing else.
    @Test fun idleSteamMenuIsHeldToSixty() {
        assertEquals(SteamMenuIdle.FPS, SessionPrefs.compositorFpsLimit(0, menuIdle = true))
        assertEquals(SteamMenuIdle.FPS, SessionPrefs.compositorFpsLimit(0, 90, menuIdle = true))
        assertEquals(SteamMenuIdle.FPS, SessionPrefs.compositorFpsLimit(0, 120, menuIdle = true))
    }

    @Test fun idleSteamMenuNeverRaisesALimit() {
        assertEquals(45, SessionPrefs.compositorFpsLimit(0, 45, menuIdle = true))
        assertEquals(SteamMenuIdle.FPS, SessionPrefs.compositorFpsLimit(0, SteamMenuIdle.FPS, menuIdle = true))
        assertEquals(SessionPrefs.PIP_FPS, SessionPrefs.compositorFpsLimit(0, pip = true, menuIdle = true))
    }

    @Test fun idleSteamMenuKeepsTheGlassesRate() {
        assertEquals(90, SessionPrefs.compositorFpsLimit(90, menuIdle = true))
        assertEquals(30, SessionPrefs.compositorFpsLimit(90, 30, menuIdle = true))
    }

    @Test fun withoutTheIdleMenuNothingChanges() {
        for (mirror in listOf(0, 60, 90)) for (session in listOf(0, 20, 45, 90, 120)) for (pip in listOf(false, true)) {
            assertEquals(
                SessionPrefs.compositorFpsLimit(mirror, session, pip),
                SessionPrefs.compositorFpsLimit(mirror, session, pip, menuIdle = false),
            )
        }
        assertEquals(SessionPrefs.FPS_UNPACED, SessionPrefs.compositorFpsLimit(0, 0, false, menuIdle = false))
    }

    @Test fun gameModeOverrideCapsAPanelThatRunsFaster() {
        assertEquals(60, SessionPrefs.hostFrameCap(60.000004f, 120.00001f))
        assertEquals(0, SessionPrefs.hostFrameCap(120.00001f, 120.00001f))
        assertEquals(0, SessionPrefs.hostFrameCap(0f, 120f))
    }

    @Test fun hostCapPacesSteamSessionsAndYieldsToLowerLimits() {
        assertEquals(60, SessionPrefs.compositorFpsLimit(0, 0, hostCap = 60))
        assertEquals(45, SessionPrefs.compositorFpsLimit(0, 45, hostCap = 60))
        assertEquals(SessionPrefs.PIP_FPS, SessionPrefs.compositorFpsLimit(0, 0, pip = true, hostCap = 60))
    }
}
