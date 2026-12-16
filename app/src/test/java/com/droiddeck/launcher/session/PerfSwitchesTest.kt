package com.droiddeck.launcher.session

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** The Performance setting's choices -> the bridge switch lines (PERF-TOGGLE-DESIGN-20261112 sec 1, 2a: default On). */
class PerfSwitchesTest {
    private fun s(master: String, rows: Map<String, String> = emptyMap(), debuggable: Boolean = false) =
        PerfSwitches.settings(PerfSwitches.Choice(master, rows), emptyMap(), null, debuggable)

    @Test fun theDefaultIsOnAndWritesTheFeaturesWithoutAKnownLoss() {
        // The performance setting is on by default for players; Off is still one choice away
        assertEquals(PerfSwitches.MASTER_ON, PerfSwitches.MASTER_DEFAULT)
        assertEquals(mapOf("VKBRIDGE_PACER" to "1", "VKBRIDGE_HUD_FPS" to "12"), s(PerfSwitches.MASTER_DEFAULT))
        assertEquals(mapOf("VKBRIDGE_PACER" to "1", "VKBRIDGE_HUD_FPS" to "12"),
            PerfSwitches.settings(PerfSwitches.Choice(), emptyMap(), "952060", debuggable = false))
        // the default never turns on present wait (P5), not even in a debuggable build
        assertFalse(PerfSwitches.settings(PerfSwitches.Choice(), emptyMap(), "952060", debuggable = true).containsKey("VKBRIDGE_PRESENT_WAIT"))
        // a stored choice without a valid master falls back to the default (On)
        assertEquals(PerfSwitches.MASTER_ON, PerfSwitches.decode("pacer=off")?.master)
    }

    @Test fun masterOffIgnoresTheRows() {
        val rows = PerfSwitches.FEATURES.associate { it.id to PerfSwitches.ON }
        assertTrue(s(PerfSwitches.MASTER_OFF, rows, debuggable = true).isEmpty())
    }

    @Test fun allOnTurnsOnOnlyTheFeaturesWithoutAKnownLoss() {
        assertEquals(mapOf("VKBRIDGE_PACER" to "1", "VKBRIDGE_HUD_FPS" to "12"), s(PerfSwitches.MASTER_ON))
        // present wait (P5, Portal -25%) is never part of "All"
        assertFalse(s(PerfSwitches.MASTER_ON, debuggable = true).containsKey("VKBRIDGE_PRESENT_WAIT"))
    }

    @Test fun aRowOffWinsOverAllAndARowOnAddsItsFeature() {
        assertEquals(mapOf("VKBRIDGE_PACER" to "0", "VKBRIDGE_HUD_FPS" to "12"),
            s(PerfSwitches.MASTER_ON, mapOf(PerfSwitches.PACER.id to PerfSwitches.OFF)))
        assertEquals("1", s(PerfSwitches.MASTER_ON, mapOf(PerfSwitches.PRESENT_WAIT.id to PerfSwitches.ON), debuggable = true)["VKBRIDGE_PRESENT_WAIT"])
    }

    @Test fun presentWaitIsNotShownOrUsedInAPlayerBuild() {
        assertFalse(PerfSwitches.shown(false).contains(PerfSwitches.PRESENT_WAIT))
        assertTrue(PerfSwitches.shown(true).contains(PerfSwitches.PRESENT_WAIT))
        assertTrue(PerfSwitches.shown(false).containsAll(listOf(PerfSwitches.PACER, PerfSwitches.HUD_CAP)))
        // a choice left by a debuggable install does nothing in a player build
        assertNull(s(PerfSwitches.MASTER_ON, mapOf(PerfSwitches.PRESENT_WAIT.id to PerfSwitches.ON))["VKBRIDGE_PRESENT_WAIT"])
    }

    @Test fun aGamesOwnChoiceReplacesTheGlobalOneForThatGame() {
        val global = PerfSwitches.Choice(PerfSwitches.MASTER_ON)
        val game = mapOf("400" to PerfSwitches.Choice(PerfSwitches.MASTER_OFF))
        assertTrue(PerfSwitches.settings(global, game, "400", false).isEmpty())
        assertEquals("1", PerfSwitches.settings(global, game, "952060", false)["VKBRIDGE_PACER"])
    }

    @Test fun choicesRoundTripAndBadTextIsTheDefault() {
        val c = PerfSwitches.Choice(PerfSwitches.MASTER_ON, mapOf(PerfSwitches.PACER.id to PerfSwitches.OFF, PerfSwitches.HUD_CAP.id to PerfSwitches.ON))
        assertEquals(c, PerfSwitches.decode(PerfSwitches.encode(c)))
        assertNull(PerfSwitches.decode(null))
        assertNull(PerfSwitches.decode(""))
        assertEquals(PerfSwitches.Choice(), PerfSwitches.decode("master=sideways;pacer=maybe;nosuch=on") ?: PerfSwitches.Choice())
        // a row value that is not on/off is "follow the master"
        assertEquals(PerfSwitches.Choice(PerfSwitches.MASTER_ON), PerfSwitches.decode("master=on;pacer=maybe"))
    }

    @Test fun theSwitchNamesAreTheBridgesOwn() {
        // perf/perf-switches 189821b (VKBRIDGE_PACER through the env file), perf/hudcost a2e62b8 (VKBRIDGE_HUD_FPS, 0 = off)
        assertEquals(mapOf("VKBRIDGE_PACER" to "1"), PerfSwitches.PACER.on)
        assertEquals(mapOf("VKBRIDGE_HUD_FPS" to "0"), PerfSwitches.HUD_CAP.off)
        PerfSwitches.FEATURES.forEach { f ->
            (f.on + f.off).forEach { (k, v) -> assertTrue("$k=$v", Regex("^VKBRIDGE_[A-Z0-9_]+$").matches(k) && v.isNotEmpty()) }
        }
    }

    @Test fun aGamesRowsGoOverTheGlobalRowsAndAShortcutSessionFindsItsGame() {
        val global = PerfSwitches.Choice(PerfSwitches.MASTER_OFF, mapOf(PerfSwitches.PACER.id to PerfSwitches.OFF))
        val game = mapOf("2426315322" to PerfSwitches.Choice(PerfSwitches.MASTER_ON, mapOf(PerfSwitches.HUD_CAP.id to PerfSwitches.OFF)))
        // the session of the added game carries its 64-bit Steam game id (a player log: 10420944957807263744 for 2426315322)
        assertEquals("2426315322", PerfSwitches.sessionKey("10420944957807263744"))
        assertEquals("952060", PerfSwitches.sessionKey("952060"))
        assertEquals(mapOf("VKBRIDGE_HUD_FPS" to "0", "VKBRIDGE_PACER" to "0"),
            PerfSwitches.settings(global, game, "10420944957807263744", false))
    }
}
