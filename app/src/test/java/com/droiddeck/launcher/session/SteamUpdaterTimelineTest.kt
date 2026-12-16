package com.droiddeck.launcher.session

import java.time.LocalDateTime
import java.time.ZoneOffset
import java.time.format.DateTimeFormatter
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * a player log (Galaxy S21, first run): Steam's updater downloaded 23:19:59-23:20:53, unpacked 23:20:54-23:22:07 and
 * installed until 23:22:27 with no window on our screen. The loading screen's first-frame clock kept running through
 * the unpack, said "Steam's interface has not started ... cancel" at 23:21:53, and the player cancelled at 23:22:19,
 * eight seconds before the updater finished. The fixtures are that run's bootstrap_log.txt and the updater's own
 * progress lines (the same ones session.log carries), thinned.
 */
class SteamUpdaterTimelineTest {
    private fun resource(name: String) = javaClass.classLoader!!.getResource("steam_updater/$name")!!.readText()
    private val bootstrap = resource("h6g4_bootstrap_log.txt").lines().filter { it.isNotBlank() }
    private val progress = resource("h6g4_updater_progress.txt").lines().filter { it.isNotBlank() }
    private val stamp = DateTimeFormatter.ofPattern("yyyy-MM-dd HH:mm:ss")

    private fun ms(text: String) = LocalDateTime.parse(text, stamp).toInstant(ZoneOffset.UTC).toEpochMilli()
    private fun at(line: String) = ms(line.substring(1, 20))
    private fun upTo(lines: List<String>, now: Long) = lines.filter { at(it) <= now }.joinToString("\n", postfix = "\n")

    /** What the loading screen holds at [now], as LoadingState.update does: the install line wins, else the update's percent. */
    private class Screen(val percent: Int, val installing: Boolean)

    private fun screen(now: Long): Screen {
        val phase = SteamDownloadMonitor.installingUpdate(upTo(bootstrap, now))
        if (phase) return Screen(-1, true)
        return Screen(LoadingState.scan(upTo(progress, now)).downloadPercent, false)
    }

    /** The first-frame clock replayed every 500 ms from the updater's start; the seconds it reports at each step (HELD / NOT_STARTED included). */
    private fun replay(from: String, until: String): List<Pair<Long, Int>> {
        val clock = FirstFrameClock()
        var installingAt = 0L
        val out = ArrayList<Pair<Long, Int>>()
        var now = ms(from)
        while (now <= ms(until)) {
            val s = screen(now)
            if (s.installing && installingAt == 0L) installingAt = now
            if (!s.installing) installingAt = 0L
            val installSeconds = if (s.installing) (now - installingAt) / 1000 else -1L
            out += now to clock.advance(now, starting = true, held = FirstFrameWatchdog.clockHeld(s.percent, installSeconds))
            now += 500
        }
        return out
    }

    @Test fun theUnpackIsNotMistakenForAStalledStart() {
        val run = replay("2026-11-07 23:19:59", "2026-11-07 23:22:26")
        val worst = run.maxOf { it.second }
        assertTrue("the clock reached $worst s while the updater was still unpacking and installing", worst < FirstFrameWatchdog.LIMIT_S)
        val unpackStart = ms("2026-11-07 23:20:54")
        assertTrue("unpack seen as installing", run.filter { it.first in unpackStart..ms("2026-11-07 23:22:26") }.all { it.second == FirstFrameClock.HELD })
    }

    @Test fun afterTheUpdaterShutsDownTheRealClientGetsItsOwnSixtySeconds() {
        val run = replay("2026-11-07 23:19:59", "2026-11-07 23:23:40")
        val shutdown = ms("2026-11-07 23:22:27")
        val after = run.filter { it.first > shutdown }
        assertTrue("the clock never ran after the updater ended (percent stays at 100 in the log)", after.any { it.second >= 0 })
        val first60 = after.first { it.second >= FirstFrameWatchdog.LIMIT_S }.first
        assertTrue("diagnosis ${(first60 - shutdown) / 1000} s after Shutdown", first60 - shutdown in 59_000L..62_000L)
    }

    @Test fun downloadingStillHoldsTheClock() {
        val run = replay("2026-11-07 23:20:01", "2026-11-07 23:20:50")
        assertTrue(run.all { it.second == FirstFrameClock.HELD })
    }

    @Test fun anUpdaterStuckInTheInstallIsDiagnosedAfterFifteenMinutes() {
        assertTrue(FirstFrameWatchdog.clockHeld(-1, 0))
        assertTrue(FirstFrameWatchdog.clockHeld(-1, FirstFrameWatchdog.INSTALL_QUIET_MAX_S - 1))
        assertFalse(FirstFrameWatchdog.clockHeld(-1, FirstFrameWatchdog.INSTALL_QUIET_MAX_S))
    }

    @Test fun anOrdinaryStartHoldsNothing() {
        assertFalse(FirstFrameWatchdog.clockHeld(-1, -1))
        assertFalse(FirstFrameWatchdog.clockHeld(100, -1))
    }

    @Test fun theClockWaitsForTheClientToStart() {
        val clock = FirstFrameClock()
        assertEquals(FirstFrameClock.NOT_STARTED, clock.advance(1_000, starting = false, held = false))
        assertEquals(0, clock.advance(2_000, starting = true, held = false))
        assertEquals(5, clock.advance(7_000, starting = false, held = false))
        assertEquals(FirstFrameClock.HELD, clock.advance(8_000, starting = false, held = true))
        assertEquals(2, clock.advance(10_000, starting = false, held = false))
    }
}
