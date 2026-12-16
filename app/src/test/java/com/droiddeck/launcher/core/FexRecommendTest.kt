package com.droiddeck.launcher.core

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * A one-time "FEX settings to recommended" migration for one help-thread test build (OFF unless the build bakes DD_FEX_RECOMMEND_ONCE=1).
 * The player's state, from his Send logs uploads (no local copy of the uploads was available, so rebuilt from the written
 * findings): global COMPATIBILITY; per-game plain Performance (TSO all off) for KOTOR II (208580) and Tomb Raider Legend (7000);
 * one other per-game pick (STABILITY) that must stay.
 */
class FexRecommendTest {
    private fun state(): GameEnvironment.Config {
        var c = GameEnvironment.Config(shared = mapOf("DXVK_HUD" to "0"))
        c = GameEnvironment.withGameFexPreset(c, "208580", "PERFORMANCE")
        c = GameEnvironment.withGameFexPreset(c, "7000", "PERFORMANCE")
        c = GameEnvironment.withGameFexPreset(c, "21690", "STABILITY")
        return c.withEntries("55230", mapOf("FEX_X87REDUCEDPRECISION" to "1")) // own values, TSO keys unset: a custom pick
    }

    @Test fun setsTheGlobalAndClearsOnlyPlainPerformanceWithTsoOff() {
        val r = FexRecommend.migrate(enabled = true, alreadyDone = false, global = "COMPATIBILITY", config = state())!!
        assertEquals("PERFORMANCE_TSO", r.global)
        assertEquals(listOf("208580", "7000"), r.cleared)
        assertNull(GameEnvironment.gameFexPreset(r.config, "208580"))
        assertNull(GameEnvironment.gameFexPreset(r.config, "7000"))
        assertEquals("STABILITY", GameEnvironment.gameFexPreset(r.config, "21690"))
        assertEquals(state().entries("55230"), r.config.entries("55230"))
        assertEquals(state().shared, r.config.shared)
    }

    @Test fun writesOneLineBeforeAndAfter() {
        val r = FexRecommend.migrate(true, false, "COMPATIBILITY", state())!!
        assertEquals(
            "FEX settings set to recommended: global COMPATIBILITY -> PERFORMANCE_TSO; per-game cleared: 208580, 7000; kept: 21690 (STABILITY), 55230 (custom)",
            r.line,
        )
        assertTrue(!r.line.contains("\n"))
    }

    @Test fun withTheFlagOffNothingChanges() {
        assertNull(FexRecommend.migrate(enabled = false, alreadyDone = false, global = "COMPATIBILITY", config = state()))
    }

    @Test fun runsOnceOnly() {
        assertNull(FexRecommend.migrate(enabled = true, alreadyDone = true, global = "COMPATIBILITY", config = state()))
    }

    @Test fun nothingToClearStillSetsTheGlobalAndSaysNone() {
        val r = FexRecommend.migrate(true, false, "PERFORMANCE_TSO", GameEnvironment.Config())!!
        assertEquals("FEX settings set to recommended: global PERFORMANCE_TSO -> PERFORMANCE_TSO; per-game cleared: none; kept: none", r.line)
    }
}
