package com.droiddeck.launcher.session

import android.content.Context
import com.droiddeck.launcher.runtime.LinuxRuntime
import java.io.File
import java.util.zip.ZipFile
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

/**
 * TEST22 S10+ (a player log): a start that closed without a frame left exit-diag/400-1-at-exit.txt with Wine's reason (Portal's exe
 * was missing), but malibridge-report.md, the first file read, never named it (G1); INDEX.txt said "last Send logs never" on a
 * phone that had sent a player log the day before from a build without sent.json (G4).
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class SessionLogShareAtExitTest {
    private val app get() = RuntimeEnvironment.getApplication()
    private val logs get() = LinuxRuntime.logDir(app)

    @After fun clean() {
        SessionLogShare.clear(app)
        logs.listFiles()?.forEach { it.deleteRecursively() }
        app.getSharedPreferences("log_upload", Context.MODE_PRIVATE).edit().clear().commit()
    }

    private val report = """
        |Mode: safe (Setup)
        |
        |# MaliBridge session report
        |
        |Session started 2026-11-08 02:30:41, report written 2026-11-08 02:31:29 (48 s in); rewritten every 5 s.
        |
        |## Summary: 2 issues
        |
        |1. probe linear_layout: fail (patched at run time)
        |2. steam: presents stopped 42 s before it exited
        |
        |## Device
        |
        || model | samsung SM-T000 (aarch64) |
        |""".trimMargin()

    private val atExit = """
        |400 (Portal): a start that closed without showing a frame (1 in a row on droiddeck-proton-arm64)
        |How it ended: exit code 0 (the game's exe never started; its launcher ended)
        |Why: Windows could not find the game's exe (error 2, file not found: exit3.exe); Wine/Proton's line: 0024:err:steam:run_process Failed to create process L"\"S:\\steamapps\\common\\Portal\\exit3.exe\" -game portal -steam": 2
        |Alive: 4 s, started 02:31:09
        |Frames of its processes (name, presents, swapchains, dma-bufs): none written
        |""".trimMargin()

    private fun session(name: String, diag: Boolean): File {
        val dir = File(logs, name).apply { mkdirs() }
        File(dir, "session.log").writeText("ran\n")
        File(dir, "malibridge-report.md").writeText(report)
        if (diag) File(dir, "exit-diag").apply { mkdirs() }.resolve("400-1-at-exit.txt").writeText(atExit)
        return dir
    }

    private fun entry(zip: File, name: String): String = ZipFile(zip).use { z -> z.getInputStream(z.getEntry(name)).reader().readText() }

    @Test fun theReportSummaryNamesTheStartThatClosedWithoutAFrameAndWhy() {
        val dir = session("2026-11-08-09-steam", diag = true)
        val text = SessionLogShare.reportWithStarts(report, dir)
        assertTrue(text, text.contains("## Summary: 3 issues\n"))
        assertTrue(text, text.contains("2. steam: presents stopped 42 s before it exited\n3. start of 400 (Portal) at 02:31:09 closed " +
            "without showing a frame: Windows could not find the game's exe (error 2, file not found: exit3.exe); Wine/Proton's line: " +
            "0024:err:steam:run_process Failed to create process"))
        assertTrue(text, text.contains("(exit-diag/400-1-at-exit.txt)\n\n## Device"))
    }

    @Test fun anEmptySummaryGetsTheStartAndAnOldAtExitFileWithoutWhyStillCounts() {
        val dir = session("2026-11-08-09-steam", diag = false)
        File(dir, "exit-diag").apply { mkdirs() }.resolve("400-1-at-exit.txt")
            .writeText("400 (Portal): a start that closed without showing a frame (1 in a row on t)\nHow it ended: exit code 1 (x)\nAlive: 4 s\n")
        val empty = "## Summary: 0 issues\n\nNothing to report: every probe passed and nothing was logged as an error or warning.\n\n## Device\n"
        val text = SessionLogShare.reportWithStarts(empty, dir)
        assertTrue(text, text.startsWith("## Summary: 1 issue\n\n1. start of 400 (Portal) closed without showing a frame: " +
            "How it ended: exit code 1 (x) (exit-diag/400-1-at-exit.txt)\n"))
        assertFalse(text, text.contains("Nothing to report"))
    }

    /* a player log: the start guard's at-exit file for a game's Steam Setup entry (steam-compatibility SETUP_SAID, droiddeck-steam-compat). */
    @Test fun aSetupEntryStartSaysPlainlyItWasTheSetupEntryAndToStartWithPlay() {
        val dir = session("2026-11-11-04-steam", diag = false)
        File(dir, "exit-diag").apply { mkdirs() }.resolve("8000-0-at-exit.txt").writeText(
            "8000 (Tomb Raider: Anniversary): a start that closed without showing a frame; the game's Setup entry (launch options: -setup), " +
                "not counted against DroidDeck-Proton 11-11.11\n" +
                "How it ended: exit code 0 (status 0: a game that ends itself and a game that is killed both end with 0 here)\n" +
                "Why: this start was the game's Setup entry (launch options: -setup): it shows the game's own settings and closes after OK, " +
                "so it is not counted as a failed start; start the game with Play (the first entry Steam offers)\n" +
                "Why: Wine and Proton named no reason in this launch's lines (see them below)\n" +
                "Alive: 26 s, started 11:06:06\n")
        val text = SessionLogShare.reportWithStarts(report, dir)
        assertTrue(text, text.contains("3. start of 8000 (Tomb Raider: Anniversary) at 11:06:06 closed without showing a frame: this start " +
            "was the game's Setup entry (launch options: -setup): it shows the game's own settings and closes after OK, so it is not " +
            "counted as a failed start; start the game with Play (the first entry Steam offers) (exit-diag/8000-0-at-exit.txt)"))
    }

    @Test fun theSentReportCarriesItAndTheReportOnDiskAndAStartThatRanAreUnchanged() {
        val failed = session("2026-11-08-09-steam", diag = true)
        val zipped = entry(SessionLogShare.zipFolder(app, failed)!!, "2026-11-08-09-steam/malibridge-report.md")
        assertTrue(zipped, zipped.contains("3. start of 400 (Portal) at 02:31:09 closed without showing a frame: Windows could not find"))
        assertEquals(report, File(failed, "malibridge-report.md").readText())
        SessionLogShare.clear(app)
        val ran = session("2026-11-08-10-steam", diag = false)
        assertEquals(report, SessionLogShare.reportWithStarts(report, ran))
        assertEquals(report, entry(SessionLogShare.zipFolder(app, ran)!!, "2026-11-08-10-steam/malibridge-report.md"))
    }
}
