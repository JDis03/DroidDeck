package com.droiddeck.launcher.session

import com.droiddeck.launcher.session.SteamUiMemory.Mode
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class SteamUiMemoryTest {
    @Test fun theSwitchTakesOffMeasureOn() {
        assertEquals(Mode.OFF, SteamUiMemory.parseMode("off"))
        assertEquals(Mode.MEASURE, SteamUiMemory.parseMode(" Measure \n"))
        assertEquals(Mode.ON, SteamUiMemory.parseMode("\"on\""))
        assertNull(SteamUiMemory.parseMode("1"))
        assertNull(SteamUiMemory.parseMode(null))
    }

    @Test fun theEnvFileLastLineWinsAndCommentsAreIgnored() {
        assertEquals(Mode.ON, SteamUiMemory.envFileMode("A=1\nDD_STEAM_UI_MEMORY=off\nDD_STEAM_UI_MEMORY=on\n"))
        assertNull(SteamUiMemory.envFileMode("# DD_STEAM_UI_MEMORY=on\n"))
        assertNull(SteamUiMemory.envFileMode("DD_STEAM_UI_MEMORY_X=on\n"))
        assertNull(SteamUiMemory.envFileMode("DD_STEAM_UI_MEMORY=maybe\n"))
        assertNull(SteamUiMemory.envFileMode(null))
    }

    @Test fun theEnvFileBeatsThePrefAndTheDefaultIsMeasure() {
        assertEquals(Mode.OFF to "DD_STEAM_UI_MEMORY in droiddeck-env", SteamUiMemory.choose("DD_STEAM_UI_MEMORY=off", "on"))
        assertEquals(Mode.ON to "pref steamUiMemory", SteamUiMemory.choose(null, "on"))
        assertEquals(Mode.MEASURE to "default", SteamUiMemory.choose(null, null))
        assertEquals(Mode.MEASURE to "default", SteamUiMemory.choose("DD_STEAM_UI_MEMORY=bad", "bad"))
        assertEquals(Mode.MEASURE, SteamUiMemory.DEFAULT_MODE)
    }

    @Test fun onlySteamSessionsGetTheHelperAndOffMeansNone() {
        assertEquals("DD_STEAM_UI_MEMORY=on", SteamUiMemory.guestEnv(Mode.ON, true))
        assertEquals("DD_STEAM_UI_MEMORY=measure", SteamUiMemory.guestEnv(Mode.MEASURE, true))
        assertNull(SteamUiMemory.guestEnv(Mode.OFF, true))
        assertNull(SteamUiMemory.guestEnv(Mode.ON, false))
    }
}
