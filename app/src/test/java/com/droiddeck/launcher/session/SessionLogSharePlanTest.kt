package com.droiddeck.launcher.session

import com.droiddeck.launcher.runtime.LinuxRuntime
import java.io.File
import java.util.zip.ZipFile
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

/** LOG-DESIGN G8 tests 1-3 with LOG-REVIEW P3: a plan on raw sizes, the session sent first and whole while it fits, the earlier
 *  ones compact then core, INDEX.txt first, the raw total never past the hard limit, never a .bin entry. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class SessionLogSharePlanTest {
    private val app get() = RuntimeEnvironment.getApplication()
    private val logs get() = LinuxRuntime.logDir(app)

    @After fun clean() {
        SessionLogShare.clear(app)
        logs.listFiles()?.forEach { it.deleteRecursively() }
    }

    private fun session(name: String, bytes: Int, at: Long = System.currentTimeMillis()): File {
        val dir = File(logs, name).apply { mkdirs() }
        File(dir, "session.log").writeText("first line of $name\n" + "y".repeat(99).plus('\n').repeat(bytes / 100) + "last line of $name\n")
        File(dir, "vkbridge-blackbox.bin").writeBytes(byteArrayOf(0, 1, 2, 3))
        File(dir, "exit-diag").mkdirs()
        File(dir, "exit-diag/1-1-at-exit.txt").writeText("How it ended: exit code 1\n")
        dir.walkTopDown().forEach { it.setLastModified(at) }
        return dir
    }

    @Test fun overTheSoftSizeEarlierSessionsShrinkToTheirCoreAndTheSessionSentStaysWhole() {
        val now = System.currentTimeMillis()
        val a = session("2026-11-08-01-x", 3_000, now - 3000)
        val b = session("2026-11-08-02-x", 3_000, now - 2000)
        val sent = session("2026-11-08-03-x", 10_000, now - 1000)
        val files = sent.walkTopDown().filter { it.isFile && !it.name.endsWith(".bin") }.toList()
        // the soft size is the earlier sessions' own room (ledger 341): b fits it, a does not and is too small to cut
        val plan = SessionLogShare.plan(app, sent, files, null, soft = 5_000, hard = 200_000)
        assertTrue(plan.entries.filter { it.group == sent.name }.all { it.keep == it.length })
        val how = plan.sessions.associate { it.first.name to it.second }
        assertTrue(how.toString(), how.getValue(b.name).startsWith("compact"))
        assertTrue(how.toString(), how.getValue(a.name).startsWith("core only"))
        assertFalse(plan.entries.any { it.name.endsWith(".bin") })
        assertEquals(2, plan.earlier)
    }

    // A player log: an earlier session that comes compact brings Steam's controller log of that run (why Steam dropped a game's
    // virtual pad), its end at most 256 KB; none of its other Steam copies.
    @Test fun aCompactEarlierSessionBringsSteamsControllerLog() {
        val now = System.currentTimeMillis()
        val b = session("2026-11-17-12-steam", 3_000, now - 2000)
        File(b, "steam").mkdirs()
        File(b, "steam/controller.txt").writeText("[2026-11-17 13:28:45] Controller 0 uses xinput : false\n" + "z".repeat(99).plus('\n').repeat(4_000))
        File(b, "steam/cef_log.txt").writeText("cef\n")
        b.walkTopDown().forEach { it.setLastModified(now - 2000) }
        val sent = session("2026-11-17-13-steam", 1_000, now - 1000)
        val files = sent.walkTopDown().filter { it.isFile && !it.name.endsWith(".bin") }.toList()
        val plan = SessionLogShare.plan(app, sent, files, null, soft = 5_000_000, hard = 20_000_000)
        val how = plan.sessions.associate { it.first.name to it.second }
        assertTrue(how.toString(), how.getValue(b.name).startsWith("compact"))
        val ctl = plan.entries.firstOrNull { it.name == "${b.name}/steam/controller.txt" }
        assertNotNull(plan.entries.map { it.name }.toString(), ctl)
        assertTrue(ctl!!.keep <= 256 * 1024)
        assertFalse(plan.entries.any { it.name == "${b.name}/steam/cef_log.txt" })
    }

    // A player log (11-20): Black Ops III's starts closed after 1 s in an earlier session that came compact; its Proton log (games/<run>/
    // steam-<app>.log, the per-game logs) holds the only Wine lines of a start that died before Vulkan, and compact left all of games/
    // out. A run of a title whose start failed in that session (its exit-diag/<app>-<n>-at-exit file) comes along, cut like an
    // exit-diag file and kept in its core; a run of a title that did not fail stays out.
    @Test fun aFailedStartsGameLogComesWithACompactEarlierSession() {
        val now = System.currentTimeMillis()
        val b = session("2026-11-20-05-desktop", 3_000, now - 2000)
        File(b, "exit-diag/311210-5-at-exit.txt").writeText("311210 (Call of Duty: Black Ops III): a start that closed without showing a frame\n")
        val failed = File(b, "games/20261120-193644-abcd1234-311210").apply { mkdirs() }
        File(failed, "steam-311210.log").writeText("0024:err:module:import_dll Library MSVCP140.dll not found\n" + "w".repeat(99).plus('\n').repeat(3_000))
        File(failed, "launch.txt").writeText("app: 311210\nDXVK_LOG_PATH=${failed.path}\n")
        val fine = File(b, "games/20261120-190000-efgh5678-413150").apply { mkdirs() }
        File(fine, "steam-413150.log").writeText("fine\n")
        b.walkTopDown().forEach { it.setLastModified(now - 2000) }
        val sent = session("2026-11-20-06-steam", 1_000, now - 1000)
        val files = sent.walkTopDown().filter { it.isFile && !it.name.endsWith(".bin") }.toList()
        val plan = SessionLogShare.plan(app, sent, files, null, soft = 5_000_000, hard = 20_000_000)
        val how = plan.sessions.associate { it.first.name to it.second }
        assertTrue(how.toString(), how.getValue(b.name).startsWith("compact"))
        val names = plan.entries.map { it.name }
        val log = plan.entries.firstOrNull { it.name == "${b.name}/games/${failed.name}/steam-311210.log" }
        assertNotNull(names.toString(), log)
        assertTrue(names.toString(), "${b.name}/games/${failed.name}/launch.txt" in names)
        assertFalse(names.toString(), names.any { it.startsWith("${b.name}/games/${fine.name}/") })
        // over the soft size the session shrinks to its core, and the failed start's log stays in it
        val small = SessionLogShare.plan(app, sent, files, null, soft = 1_000, hard = 20_000_000)
        assertTrue(small.sessions.toString(), small.sessions.first { it.first.name == b.name }.second.startsWith("core only"))
        assertTrue(small.entries.map { it.name }.toString(), small.entries.any { it.name == "${b.name}/games/${failed.name}/steam-311210.log" })
    }

    /* A player log (12-01): two Black Ops III starts in earlier sessions each had Proton's crash report copied
     * (session.log 'Proton crash reports from /tmp/proton_crashreports: 1 text file(s) copied ... proton-crash'), but those
     * sessions came compact and the report was not in the zip; 43 sessions in the players' uploads lost theirs the same way.
     * An earlier session brings its proton-crash/ text (never a dump), each file cut to its end, compact AND core only. */
    @Test fun anEarlierSessionsProtonCrashReportComesCompactAndCore() {
        val now = System.currentTimeMillis()
        val b = session("2026-12-01-02-steam", 3_000, now - 2000)
        val crash = File(b, "proton-crash").apply { mkdirs() }
        File(crash, "2026-12-01_07_55_04_appid-311210_crash.log").writeText("Unhandled exception: page fault on read access\nBacktrace:\n=>0 0x1400 in BlackOps3 (+0x1400)\n")
        File(crash, "big_crash.log").writeText("Unhandled exception: start\n" + "t".repeat(99).plus('\n').repeat(2_000) + "Backtrace: end\n")
        File(crash, "1234.dmp").writeBytes(ByteArray(5000))
        b.walkTopDown().forEach { it.setLastModified(now - 2000) }
        val sent = session("2026-12-01-03-steam", 1_000, now - 1000)
        val files = sent.walkTopDown().filter { it.isFile && !it.name.endsWith(".bin") }.toList()
        for ((soft, form) in listOf(5_000_000L to "compact", 1_000L to "core only")) {
            val plan = SessionLogShare.plan(app, sent, files, null, soft = soft, hard = 20_000_000)
            assertTrue(plan.sessions.toString(), plan.sessions.first { it.first.name == b.name }.second.startsWith(form))
            val names = plan.entries.map { it.name }
            assertTrue("$form: $names", "${b.name}/proton-crash/2026-12-01_07_55_04_appid-311210_crash.log" in names)
            val big = plan.entries.firstOrNull { it.name == "${b.name}/proton-crash/big_crash.log" }
            assertNotNull("$form: $names", big)
            assertTrue("$form: ${big!!.keep}", big.keep <= 64 * 1024)
            assertFalse("$form: $names", names.any { it.endsWith(".dmp") })
        }
    }

    /* STALL-LOGS (11-21, L9): Slay the Spire stalled 110-116 s on 5 installs and every one of those sessions came compact,
     * so no upload held its Proton/FEX game log (a player log 2026-11-20-06: 'hitch: frame=2 ms=116282 ... comm=javaw.exe'). An earlier
     * session's runs of a title whose report shows a frame of 10 s or more (ft_max) come along like a failed start's: newest 2,
     * each file cut to STALL_LOG_MAX_BYTES, kept in the core; a title without such a frame does not. */
    @Test fun aStalledGamesLogComesWithACompactEarlierSession() {
        val now = System.currentTimeMillis()
        val b = session("2026-11-20-06-steam", 3_000, now - 2000)
        File(b, "malibridge-report.md").writeText("# MaliBridge session report\n\n## Summary: 0 issues\n\n## Processes\n\n" +
            "### javaw.exe (steam646570) - pid 19221 (running)\n\n- frames: `pid=19221 comm=javaw.exe presents=1705 fps_avg=8.1 ft_p50=18 ft_max=116282 hitch1000=12`\n\n" +
            "### Mewgenics.exe (steam686060) - pid 10166\n\n- frames: `pid=10166 comm=Mewgenics.exe presents=12332 fps_avg=64.0 ft_p50=15 ft_max=900 hitch1000=0`\n")
        val stalled = File(b, "games/20261120-013130-abcd1234-646570").apply { mkdirs() }
        File(stalled, "steam-646570.log").writeText("FEX: start\n" + "j".repeat(99).plus('\n').repeat(30_000))
        File(stalled, "launch.txt").writeText("app: 646570\n")
        val fine = File(b, "games/20261120-014000-efgh5678-686060").apply { mkdirs() }
        File(fine, "steam-686060.log").writeText("fine\n")
        b.walkTopDown().forEach { it.setLastModified(now - 2000) }
        val sent = session("2026-11-21-02-steam", 1_000, now - 1000)
        val files = sent.walkTopDown().filter { it.isFile && !it.name.endsWith(".bin") }.toList()
        val plan = SessionLogShare.plan(app, sent, files, null, soft = 8_000_000, hard = 20_000_000)
        val how = plan.sessions.associate { it.first.name to it.second }
        assertTrue(how.toString(), how.getValue(b.name).startsWith("compact"))
        val names = plan.entries.map { it.name }
        val log = plan.entries.firstOrNull { it.name == "${b.name}/games/${stalled.name}/steam-646570.log" }
        assertNotNull(names.toString(), log)
        assertTrue("kept ${log!!.keep}", log.keep <= SessionLogShare.STALL_LOG_MAX_BYTES)
        assertFalse(names.toString(), names.any { it.startsWith("${b.name}/games/${fine.name}/") })
        val small = SessionLogShare.plan(app, sent, files, null, soft = 1_000, hard = 20_000_000)
        assertTrue(small.entries.map { it.name }.toString(), small.entries.any { it.name == "${b.name}/games/${stalled.name}/steam-646570.log" })
    }

    @Test fun theSyntheticWorstCaseStaysUnderTheHardLimitAndTheIndexSaysWhatWasCut() {
        val now = System.currentTimeMillis()
        (1..4).forEach { session("2026-11-08-0$it-x", 9_000_000, now - (10 - it) * 1000L) }
        // over the hard limit whatever it is (25 MB releases, 32 MB test builds): 30 MB on releases as before
        val sent = session("2026-11-08-05-x", maxOf(30_000_000L, SessionLogShare.HARD_RAW + (5L shl 20)).toInt(), now)
        val zip = SessionLogShare.zipFolder(app, sent)!!
        ZipFile(zip).use { z ->
            val entries = z.entries().toList()
            assertEquals("INDEX.txt", entries.first().name)
            assertTrue(entries.none { it.name.endsWith(".bin") })
            val raw = entries.sumOf { it.size }
            // the hard raw limit: 25 MB on releases, 32 MB on test builds (DIAG-EVERYTHING R10)
            assertTrue("raw $raw", raw <= SessionLogShare.HARD_RAW + 64 * 1024)
            assertTrue("zip ${zip.length()}", zip.length() <= SessionLogShare.HARD_RAW)
            val log = z.getInputStream(z.getEntry("${sent.name}/session.log")).bufferedReader().readText()
            assertTrue(log.startsWith("first line of ${sent.name}\n"))
            assertTrue(log.trimEnd().endsWith("last line of ${sent.name}"))
            assertTrue(log.contains(" bytes left out]\n"))
            val index = z.getInputStream(z.getEntry("INDEX.txt")).bufferedReader().readText()
            assertTrue(index, index.contains("${sent.name}: full (the session sent)"))
            assertTrue(index, index.contains("Cut to their start and end for size"))
            val mb = String.format(java.util.Locale.US, "%.1f", File(sent, "session.log").length() / 1048576.0)
            assertTrue(index, index.contains("${sent.name}/session.log: $mb -> "))
            // the newest SINCE_FIRST earlier sessions (no Send yet: 3 on releases, 5 on test builds) bring their exit diagnostics,
            // whatever else is cut; older ones stay out
            val first = maxOf(1, 5 - SessionLogShare.SINCE_FIRST)
            (first..4).forEach { assertTrue(it.toString(), z.getEntry("2026-11-08-0$it-x/exit-diag/1-1-at-exit.txt") != null) }
            (1 until first).forEach { n -> assertTrue(entries.none { it.name.startsWith("2026-11-08-0$n-x/") }) }
        }
    }

    private fun file(dir: File, name: String, bytes: Int) = File(dir, name).apply {
        parentFile?.mkdirs()
        writeBytes(ByteArray(bytes) { if (it % 100 == 99) '\n'.code.toByte() else 'y'.code.toByte() })
    }

    /* Ledger 341 / row 337 note (T53 pass 11-11, S10+ test53, Send logs ML-?: INDEX '23-steam core only (12.6 MB, exit-diag 6 files)',
     * 22/21/20/19/18 core only): one earlier session's big exit-diag Proton log (steam-400.log 12.3 MB + its .head and .before-cut
     * 4 MB each) took the soft room, so it and every session before it went in as 'core only' and their app.log and pictures (run 1's
     * evidence) were left out. Its largest files are cut (start and end kept) instead, and the sessions before it stay compact. */
    @Test fun oneBigFileIsCutInsteadOfDroppingEarlierSessionsToTheirCore() {
        val now = System.currentTimeMillis()
        fun dir(name: String) = File(logs, name).apply { mkdirs() }
        val s21 = dir("2026-11-11-21-steam").also { file(it, "session.log", 1_000_000); file(it, "app.log", 400_000) }
        val s22 = dir("2026-11-11-22-steam").also {
            file(it, "session.log", 533_000); file(it, "app.log", 400_000); file(it, "seh-digest.txt", 29_000)
            file(it, "exit-diag/400-0-at-exit.txt", 3_000)
        }
        val s23 = dir("2026-11-11-23-steam").also {
            file(it, "session.log", 70_000); file(it, "app.log", 324_000); file(it, "exit-diag/hl2_d3d9.log", 13_000)
            file(it, "exit-diag/steam-400.log", 12_300_000); file(it, "exit-diag/steam-400.log.head", 4_194_000)
            file(it, "exit-diag/steam-400.log.before-cut", 4_194_000); file(it, "exit-diag/steam-400.log.seh-digest.txt", 95_000)
        }
        val s24 = dir("2026-11-11-24-steam").also { file(it, "session.log", 503_000); file(it, "app.log", 300_000) }
        val sent = dir("2026-11-11-25-steam").also { file(it, "session.log", 200_000); file(it, "app.log", 200_000) }
        listOf(s21, s22, s23, s24, sent).forEachIndexed { i, d -> d.walkTopDown().forEach { it.setLastModified(now - 5000 + i * 1000L) } }
        val files = sent.walkTopDown().filter { it.isFile }.toList()
        val plan = SessionLogShare.plan(app, sent, files, null)
        val how = plan.sessions.associate { it.first.name to it.second }
        val names = plan.entries.map { it.name }.toSet()
        listOf(s21, s22, s23, s24).forEach { d ->
            assertTrue("${d.name}: ${how[d.name]}", how.getValue(d.name).startsWith("compact"))
            assertTrue("${d.name}/app.log left out: $how", "${d.name}/app.log" in names)
        }
        assertTrue("2026-11-11-23-steam/exit-diag/steam-400.log" in names)
        assertTrue(plan.entries.filter { it.group == sent.name }.all { it.keep == it.length })
        assertTrue("raw ${plan.raw}", plan.raw <= SessionLogShare.HARD_RAW)
    }

    /* Ledger 341, second real case (a player log torba, POCO X7 Pro, test build 5060, INDEX: '21-steam: full ... 9.6 MB', then 20..13 all
     * 'core only (over the soft size)' at 2.8/0.4/0.4/0.4/0.4/0.2/0.5/0.8 MB): the session sent alone (with its Steam copies) filled the
     * soft size, so every earlier session lost its app.log although the zip stayed far under the hard limit. The soft size is the
     * earlier sessions' own room now. */
    @Test fun aLargeSessionSentDoesNotPushEveryEarlierSessionToItsCore() {
        val now = System.currentTimeMillis()
        val sizes = listOf(800_000, 500_000, 200_000, 400_000, 400_000, 400_000, 400_000, 2_800_000)
        val earlier = sizes.mapIndexed { i, size ->
            File(logs, "2026-11-11-%02d-steam".format(13 + i)).apply { mkdirs() }.also { file(it, "session.log", size / 2); file(it, "app.log", size / 2) }
        }
        val sent = File(logs, "2026-11-11-21-steam").apply { mkdirs() }.also {
            file(it, "session.log", 6_000_000); file(it, "app.log", 1_600_000); file(it, "vkbridge-server.log", 2_000_000)
            file(it, "steam/compat_log.txt", 3_900_000); file(it, "steam/console_log.txt", 1_600_000)
        }
        (earlier + sent).forEachIndexed { i, d -> d.walkTopDown().forEach { it.setLastModified(now - 20_000 + i * 1000L) } }
        val plan = SessionLogShare.plan(app, sent, sent.walkTopDown().filter { it.isFile }.toList(), null)
        val how = plan.sessions.associate { it.first.name to it.second }
        val names = plan.entries.map { it.name }.toSet()
        val came = plan.sessions.map { it.first.name }.filter { it != sent.name }
        assertEquals(SessionLogShare.SINCE_FIRST, came.size)
        came.forEach { n ->
            assertTrue("$n: $how", how.getValue(n).startsWith("compact"))
            assertTrue("$n/app.log left out: $how", "$n/app.log" in names)
        }
        assertTrue("raw ${plan.raw}", plan.raw <= SessionLogShare.HARD_RAW)
    }

    /* 11-17 (a G925 tablet, Cities: Skylines: the Paradox notice's 'Show' gave a blank page): the Steam UI's own logs
     * (cef_log 5.5 MB, webhelper_js 2.6 MB, steamui_html 0.5 MB) were 'Left out for size' because the Steam logs were taken newest
     * modified first and gamescope's polls touch the others every 5 s; every Steam UI or overlay problem was blind. They come first
     * now, on top of the same budget for the others: no log that came before is pushed out. */
    @Test fun theSteamUiLogsAlwaysComeAndPushNothingOut() {
        val now = System.currentTimeMillis()
        val sent = File(logs, "2026-11-17-05-steam").apply { mkdirs() }.also { file(it, "session.log", 100_000) }
        val ui = listOf("cef_log.txt", "webhelper_js.txt", "steamui_html.txt")
        ui.forEach { file(sent, "steam/$it", 2_000_000) }
        (1..40).forEach { file(sent, "steam/other_%02d_log.txt".format(it), 1_000_000) }
        sent.walkTopDown().forEach { it.setLastModified(now - 60_000) }
        (1..40).forEach { File(sent, "steam/other_%02d_log.txt".format(it)).setLastModified(now - it * 10L) }
        val plan = SessionLogShare.plan(app, sent, sent.walkTopDown().filter { it.isFile }.toList(), null)
        val steam = plan.entries.filter { it.name.startsWith("${sent.name}/steam/") }
        ui.forEach { n ->
            val e = steam.firstOrNull { it.name == "${sent.name}/steam/$n" }
            assertTrue("$n left out: ${steam.map { it.name }}", e != null)
            assertEquals(SessionLogShare.STEAM_LOG_KEEP, e!!.keep)
        }
        val others = steam.count { it.name.contains("/steam/other_") }
        assertEquals((SessionLogShare.STEAM_LOGS_MAX / SessionLogShare.STEAM_LOG_KEEP).toInt(), others)
        assertTrue("raw ${plan.raw}", plan.raw <= SessionLogShare.HARD_RAW)
    }

    @Test fun theIndexCarriesWhatThePhoneDidNotLetUsRead() {
        val sent = session("2026-11-08-01-x", 100)
        File(sent, "device.txt").writeText("DroidDeck session report\n\nWhat this phone did not let us read\n-----\nthermal zones: refused (x)\nRead: cpufreq\n")
        val zip = SessionLogShare.zipFolder(app, sent)!!
        val index = ZipFile(zip).use { z -> z.getInputStream(z.getEntry("INDEX.txt")).bufferedReader().readText() }
        assertTrue(index, index.contains("What this phone did not let us read:\n  thermal zones: refused (x)\n  Read: cpufreq"))
    }
}
