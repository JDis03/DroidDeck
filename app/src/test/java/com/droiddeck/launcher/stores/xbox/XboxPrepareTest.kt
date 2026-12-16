package com.droiddeck.launcher.stores.xbox

import org.junit.Assert.*
import org.junit.Test
import java.io.File
import java.nio.file.Files

/**
 * a player log (Forza Horizon 6, 160 GB): the launch was refused with "Xbox account service is unavailable. Sign in again
 * and retry." 92-93 s after it started, every time. The real failure (the backend's launch preparation still running when the
 * fixed 90 s wait ended) was swallowed by StoreLaunchRequests and never logged.
 */
class XboxPrepareTest {
    // ---- the reason and the log line ----

    @Test fun aCheckMessageFromThePreparationIsTheReasonAsItIs() {
        for (message in listOf("Wait for Xbox content downloads to finish", "Xbox game is not installed", "Xbox launch was cancelled",
                               "Xbox account service did not become ready. Check your sign-in and network connection.")) {
            assertEquals(message, XboxPrepareErrors.failure(IllegalStateException(message), 1200).reason)
        }
    }

    @Test fun signInIsAskedForOnlyWhenTheCauseIsTheAccount() {
        assertTrue(XboxPrepareErrors.failure(IllegalStateException("Sign in to Xbox before playing"), 10).reason.contains("Sign in"))
        val stalled = XboxPrepareWait.Stalled("The Xbox backend made no progress for 90 s while preparing the game")
        for (error in listOf(stalled, java.util.concurrent.TimeoutException(), java.io.EOFException("Xbox backend disconnected"),
                             RuntimeException("boom"), OutOfMemoryError())) {
            val reason = XboxPrepareErrors.failure(error, 10).reason
            assertFalse(reason, reason.contains("sign in", ignoreCase = true))
            assertTrue(reason, reason.isNotBlank())
        }
    }

    @Test fun aWrappedFailureIsNamedByItsCause() {
        val wrapped = java.util.concurrent.ExecutionException(java.io.EOFException("Xbox backend disconnected"))
        val failure = XboxPrepareErrors.failure(wrapped, 10)
        assertTrue(failure.reason, failure.reason.contains("Xbox backend disconnected"))
        assertFalse(failure.reason.contains("ExecutionException"))
    }

    @Test fun theReasonIsOneShortLine() {
        val reason = XboxPrepareErrors.failure(IllegalStateException("first line\nsecond line " + "x".repeat(600)), 10).reason
        assertFalse(reason.contains('\n'))
        assertTrue(reason.length <= 240)
        assertTrue(reason.startsWith("first line"))
    }

    @Test fun theLogLineHasTheClassMessageCauseChainShortStackAndTime() {
        val root = java.net.SocketTimeoutException("read timed out")
        val error = IllegalStateException("outer", RuntimeException("middle", root))
        val line = XboxPrepareErrors.failure(error, 92_400).log
        assertTrue(line, line.contains("after 92.4 s"))
        assertTrue(line, line.contains("IllegalStateException: outer"))
        assertTrue(line, line.contains("caused by RuntimeException: middle"))
        assertTrue(line, line.contains("caused by SocketTimeoutException: read timed out"))
        assertTrue(line, line.contains("at com.droiddeck.launcher.stores.xbox.XboxPrepareTest."))
        assertTrue(line, line.split(" at ").size - 1 <= XboxPrepareErrors.FRAMES)
    }

    // ---- the wait: progress, not a fixed 90 s ----

    private class Clock { var t = 0L }

    private fun waiter(clock: Clock) = XboxPrepareWait(now = { clock.t }, idleLimitMs = 90_000, capMs = 600_000, reportEveryMs = 30_000)

    @Test fun aBackendStillWorkingAfter90sIsWaitedFor() {
        val clock = Clock()
        var cpu = 0L
        val reports = mutableListOf<String>()
        var renewals = 0
        val result = waiter(clock).await(
            poll = { ms -> clock.t += ms; if (clock.t >= 240_000) "ready" else null },
            sample = { cpu += 900; XboxPrepareWait.Progress(cpu, cpu * 1000) },
            keepAlive = { renewals++; true },
            report = { reports += it },
        )
        assertEquals("ready", result)
        assertTrue(renewals > 200)   // the lease is renewed while it waits (it starts with 180 s)
        assertTrue(reports.toString(), reports.size in 6..9)
        assertTrue(reports.first(), reports.first().contains("still preparing"))
    }

    @Test fun aBackendThatDoesNothingFailsAtTheOldLimitAndSaysSo() {
        val clock = Clock()
        val error = assertThrows(XboxPrepareWait.Stalled::class.java) {
            waiter(clock).await<String>(poll = { ms -> clock.t += ms; null },
                sample = { XboxPrepareWait.Progress(1500, 4_000_000) }, keepAlive = { true }, report = {})
        }
        assertEquals(90_000, clock.t)
        assertTrue(error.message, error.message!!.contains("no progress for 90 s"))
        assertTrue(error.message, error.message!!.contains("1.5 s"))  // the CPU time it used
    }

    @Test fun withoutProgressReadingsTheOld90sLimitStays() {
        val clock = Clock()
        assertThrows(XboxPrepareWait.Stalled::class.java) {
            waiter(clock).await<String>(poll = { ms -> clock.t += ms; null }, sample = { null }, keepAlive = { true }, report = {})
        }
        assertEquals(90_000, clock.t)
    }

    @Test fun progressHasACapAndACancelledLaunchStopsAtOnce() {
        val clock = Clock()
        var cpu = 0L
        val capped = assertThrows(XboxPrepareWait.Stalled::class.java) {
            waiter(clock).await<String>(poll = { ms -> clock.t += ms; null },
                sample = { cpu += 1000; XboxPrepareWait.Progress(cpu, 0) }, keepAlive = { true }, report = {})
        }
        assertEquals(600_000, clock.t)
        assertTrue(capped.message, capped.message!!.contains("after 600 s"))
        val cancelled = Clock()
        val error = assertThrows(IllegalStateException::class.java) {
            waiter(cancelled).await<String>(poll = { ms -> cancelled.t += ms; null },
                sample = { XboxPrepareWait.Progress(0, 0) }, keepAlive = { cancelled.t < 5_000 }, report = {})
        }
        assertEquals("Xbox launch was cancelled", error.message)
        assertTrue(cancelled.t <= 6_000)
    }

    @Test fun tinyIdleTicksAreNotProgress() {
        val clock = Clock()
        var cpu = 0L
        assertThrows(XboxPrepareWait.Stalled::class.java) {
            waiter(clock).await<String>(poll = { ms -> clock.t += ms; null },
                sample = { cpu += 10; XboxPrepareWait.Progress(cpu, 0) }, keepAlive = { true }, report = {})
        }
        assertEquals(90_000, clock.t)
    }

    // ---- the readings: the backend's process tree from /proc ----

    @Test fun theProcessTreeSumsCpuAndReadsOfTheRootAndItsDescendantsOnly() {
        val proc = Files.createTempDirectory("proc").toFile()
        fun process(pid: Int, ppid: Int, utime: Long, stime: Long, rchar: Long?, name: String = "xodus cli") {
            val dir = File(proc, pid.toString()).apply { mkdirs() }
            // comm may hold spaces and parentheses; fields after it are counted from the last ')'
            dir.resolve("stat").writeText("$pid ($name) S $ppid 1 1 0 -1 4194560 0 0 0 0 $utime $stime 0 0 20 0 1 0 100 0 0\n")
            if (rchar != null) dir.resolve("io").writeText("rchar: $rchar\nwchar: 5\nsyscr: 1\n")
        }
        process(100, 1, 10, 5, 1000, name = "pro)ot")    // the root (proot)
        process(101, 100, 200, 100, 50_000_000)           // the guest backend
        process(102, 101, 50, 50, null)                   // its child; io unreadable
        process(200, 1, 999, 999, 999_999_999)            // unrelated
        File(proc, "self").mkdirs()
        val sample = XboxProcessTree.sample(100, proc, ticksPerSecond = 100)!!
        assertEquals((15 + 300 + 100) * 10L, sample.cpuMs)
        assertEquals(50_001_000L, sample.readBytes)
        assertNull(XboxProcessTree.sample(999, proc, ticksPerSecond = 100))
        proc.deleteRecursively()
    }

    // ---- the backend's own failure texts reach the stores log; nothing else does ----

    @Test fun theBackendsFixedPreparationFailuresAreReportedButNoFreeText() {
        for (line in listOf("Microsoft device-ticket request failed. Check your connection and sign-in.",
                            "Microsoft content licensing timed out. Check your connection and try again.",
                            "Microsoft content licensing returned a server error (HTTP 503). Try again later.",
                            "Stored device license has no decryption key. Sign in again in Settings.",
                            "unexpected number of content keys 2", "NEXUS_CONTENT_LICENSE_DIAGNOSTIC_V1 content-parsed 200",
                            "Microsoft content licensing rejected sign-in (HTTP 401). Sign in again in Settings."))
            assertTrue(line, Xodus.reported(line))
        for (line in listOf("Microsoft returned eyJhbGciOiJSUzI1NiIsInR5cCI6IkpXVCJ9eyJzdWIiOiIxMjM0NTY3ODkw",
                            "Microsoft returned https://example.com/x?token=abc", "failed to prepare launch: /data/user/0/x",
                            "created a temporary launch view with 2 decrypted executables (5 bytes) at /data/x"))
            assertFalse(line, Xodus.reported(line))
    }
}
