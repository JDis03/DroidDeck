package com.droiddeck.launcher.session

import android.content.Context
import com.droiddeck.launcher.core.GameEnvironment
import com.droiddeck.launcher.runtime.LinuxRuntime
import java.io.File
import java.util.zip.ZipFile
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

/**
 * a player log (POCO X8 Pro): Tomb Raider: Legend ran 9-18 fps with the FEX preset on Compatibility (all TSO
 * on, x87 full precision; the default is Performance + TSO) and reached its 60 cap with a per-game Performance preset. The report
 * never said the FEX setting was not the default: it was found in device.txt line 222 and the launch header. The Send logs copy
 * of malibridge-report.md now says it at its top, the global preset and every game's own FEX values.
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class SessionLogShareFexTest {
    private val app get() = RuntimeEnvironment.getApplication()
    private val logs get() = LinuxRuntime.logDir(app)

    @After fun clean() {
        SessionLogShare.clear(app)
        logs.listFiles()?.forEach { it.deleteRecursively() }
        app.getSharedPreferences("session", Context.MODE_PRIVATE).edit().clear().commit()
    }

    private val report = """
        |Mode: safe (Setup)
        |
        |# MaliBridge session report
        |
        |Session started 2026-11-10 01:01:07, report written 2026-11-10 01:25:49 (1482 s in); rewritten every 5 s.
        |
        |## Summary: 1 issue
        |
        |1. probe linear_layout: fail (patched at run time)
        |
        |## Device
        |""".trimMargin()

    private fun games(vararg pairs: Pair<String, String>): GameEnvironment.Config =
        pairs.fold(GameEnvironment.Config()) { config, (id, preset) -> GameEnvironment.withGameFexPreset(config, id, preset) }

    @Test fun theDefaultPresetWithoutGameValuesSaysNothing() {
        assertNull(SessionLogShare.fexNote("PERFORMANCE_TSO", GameEnvironment.Config()))
        assertNull(SessionLogShare.fexNote("PERFORMANCE_TSO", games("7000" to "PERFORMANCE_TSO")))
    }

    @Test fun aGlobalCompatibilityPresetIsNamedWithWhatItTurnsOn() {
        val note = SessionLogShare.fexNote("COMPATIBILITY", GameEnvironment.Config())!!
        assertTrue(note, note.startsWith("FEX is not on the default (PERFORMANCE_TSO: TSO main 1 vector 0 memcpy 0 half-barrier 0, x87 reduced)"))
        assertTrue(note, note.contains("all games: COMPATIBILITY (TSO main 1 vector 1 memcpy 1 half-barrier 1, x87 full)"))
        assertTrue(note, note.contains("per game: none"))
        assertTrue(note, note.contains("when these logs were sent"))
    }

    @Test fun aPlayersGlobalCompatibilityAndPerGamePerformanceAreBothNamed() {
        val note = SessionLogShare.fexNote("COMPATIBILITY", games("8000" to "PERFORMANCE", "7000" to "PERFORMANCE"))!!
        assertTrue(note, note.contains("all games: COMPATIBILITY ("))
        assertTrue(note, note.contains("per game: 7000 PERFORMANCE (TSO main 0 vector 0 memcpy 0 half-barrier 0, x87 reduced), " +
            "8000 PERFORMANCE (TSO main 0 vector 0 memcpy 0 half-barrier 0, x87 reduced)"))
    }

    @Test fun aGamesOwnX87OrTsoValueUnderTheDefaultPresetIsNamed() {
        val own = GameEnvironment.Config(games = mapOf("42" to mapOf("FEX_X87REDUCEDPRECISION" to "0", "DXVK_HUD" to "fps")))
        val note = SessionLogShare.fexNote("PERFORMANCE_TSO", own)!!
        assertTrue(note, note.contains("all games: PERFORMANCE_TSO (the default)"))
        assertTrue(note, note.contains("per game: 42 own FEX values (x87 full)"))
        assertNull(SessionLogShare.fexNote("PERFORMANCE_TSO", GameEnvironment.Config(games = mapOf("42" to mapOf("DXVK_HUD" to "fps")))))
    }

    @Test fun theNoteGoesAboveTheSummary() {
        val text = SessionLogShare.reportWithFex(report, "FEX is not on the default (x)")
        assertTrue(text, text.contains("rewritten every 5 s.\n\n> **FEX is not on the default (x)**\n\n## Summary: 1 issue\n"))
        assertEquals("> **FEX is not on the default (x)**\n\nno summary here\n", SessionLogShare.reportWithFex("no summary here\n", "FEX is not on the default (x)"))
    }

    @Test fun theSentReportCarriesItAndTheReportOnDiskIsUnchanged() {
        SessionPrefs.setFexPreset(app, "COMPATIBILITY")
        val dir = File(logs, "2026-11-10-05-steam").apply { mkdirs() }
        File(dir, "session.log").writeText("ran\n")
        File(dir, "malibridge-report.md").writeText(report)
        val zip = SessionLogShare.zipFolder(app, dir)!!
        val sent = ZipFile(zip).use { z -> z.getInputStream(z.getEntry("2026-11-10-05-steam/malibridge-report.md")).reader().readText() }
        assertTrue(sent, sent.contains("> **FEX is not on the default (PERFORMANCE_TSO: "))
        assertTrue(sent, sent.indexOf("> **FEX") < sent.indexOf("## Summary"))
        assertEquals(report, File(dir, "malibridge-report.md").readText())
    }
}
