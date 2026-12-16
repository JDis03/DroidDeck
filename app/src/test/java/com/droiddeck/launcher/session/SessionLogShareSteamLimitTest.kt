package com.droiddeck.launcher.session

import java.io.File
import java.nio.file.Files
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * a player log (Tab S10+, Deadpool and BioShock 2 flat at 30 fps, GPU ~35 % busy): the report named no limiter, while Steam's own
 * client log said 'CGamescopeController: set app target framerate: 30' with the limiter on (steam/steamui_system.previous.txt), Steam's
 * per-game frame limit. The Send logs copy of the report now says it as a Summary item when a game sits at that limit.
 */
class SessionLogShareSteamLimitTest {
    private val dir: File = Files.createTempDirectory("steamlimit").toFile()

    @After fun clean() { dir.deleteRecursively() }

    private val report = """
        |# MaliBridge session report
        |
        |## Summary: 1 issue
        |
        |1. DP.exe: a device for 70 s and no frame presented
        |
        |## Notes (not problems)
        |""".trimMargin()

    private fun steam(name: String, vararg lines: String) {
        File(dir, "steam").mkdirs()
        File(dir, "steam/$name").writeText(lines.joinToString("\n") + "\n")
    }

    private fun frames(pid: Int, comm: String, p50: String) =
        File(dir, "vkbridge-frames-$pid.txt").writeText(
            "pid=$pid comm=$comm presents=24265 t_first=10.000 t_last=800.000 fps_avg=30.5 fps_p50=$p50 ft_p50=34 ft_p90=35 ft_p99=40 " +
                "ft_max=4765 hitch100=48 hitch1000=1 swapchains=1 external=0\n")

    private val limit30 = arrayOf(
        "[2026-11-17 22:17:40] CGamescopeController: set app target framerate: 30",
        "[2026-11-17 22:17:40] CGamescopeController: set app target refresh cycle: 30 - 0x3",
        "[2026-11-17 22:17:40] CGamescopeController: set framerate limit disabled: 0",
    )

    @Test fun aGameAtSteamsOwnFrameLimitIsNamedInTheSummary() {
        steam("steamui_system.previous.txt", *limit30)
        frames(26673, "DP.exe", "29.4")
        val out = SessionLogShare.reportWithSteamLimit(report, dir)
        assertTrue(out, out.contains("## Summary: 2 issues"))
        val item = out.lines().first { it.startsWith("2. ") }
        assertTrue(item, item.contains("30 fps"))
        assertTrue(item, item.contains("DP.exe"))
        assertTrue(item, item.contains("29.4"))
        assertTrue(item, item.contains("steam/steamui_system.previous.txt"))
        assertTrue(item, item.contains("set app target framerate: 30"))
    }

    @Test fun theNewestTargetCounts() {
        steam("steamui_system.previous.txt", *limit30)
        steam("steamui_system.txt", "[2026-11-18 09:00:00] CGamescopeController: set app target framerate: 60",
            "[2026-11-18 09:00:00] CGamescopeController: set framerate limit disabled: 0")
        frames(26673, "DP.exe", "29.4")
        assertEquals("a 60 limit does not hold a game at 29.4", report, SessionLogShare.reportWithSteamLimit(report, dir))
    }

    @Test fun noItemWhenTheLimiterIsOffOrTheGameIsNotAtIt() {
        steam("steamui_system.txt", "[2026-11-17 22:17:40] CGamescopeController: set app target framerate: 30",
            "[2026-11-17 22:17:40] CGamescopeController: set framerate limit disabled: 1")
        frames(26673, "DP.exe", "29.4")
        assertEquals("limiter off", report, SessionLogShare.reportWithSteamLimit(report, dir))
        steam("steamui_system.txt", *limit30)
        frames(26673, "DP.exe", "44.8")
        assertEquals("game above the limit's value: not held by it", report, SessionLogShare.reportWithSteamLimit(report, dir))
    }

    @Test fun noSteamLogsNoItem() {
        frames(26673, "DP.exe", "29.4")
        assertEquals(report, SessionLogShare.reportWithSteamLimit(report, dir))
    }
}
