package com.droiddeck.launcher.session

import com.droiddeck.launcher.core.BootInfo
import com.droiddeck.launcher.core.Readability
import com.droiddeck.launcher.runtime.LinuxRuntime
import java.io.File
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

/** a player log: an abandoned session's note says the phone restarted when the boot changed (S1), and device.txt gains the end section. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class SessionArtifactsRebootTest {
    private val app get() = RuntimeEnvironment.getApplication()
    private val real = BootInfo.reader

    @After fun restore() {
        BootInfo.reader = real
        Readability.reset()
    }

    @Test fun anAbandonedSessionFromAnEarlierBootSaysThePhoneRestarted() {
        val dir = File(LinuxRuntime.logDir(app), "2026-11-07-01-steam").apply { mkdirs() }
        File(dir, "session.log").writeText("x\n")
        BootInfo.write(dir, BootInfo.Boot("old-boot", 412, 1_000L))
        BootInfo.reader = { BootInfo.Boot("new-boot", 413, 2_000_000L) }
        SessionArtifacts.finishAbandoned(app)
        val note = File(dir, "ended-without-teardown.txt").readText()
        assertTrue(note, note.contains("The phone restarted while this session ran: its boot id changed."))
        assertTrue(note, note.contains("boot count 412 -> 413"))
    }

    /*
     * a player log 2026-11-09-12 (GTA V, app swiped away, recovered at the next start): "The phone restarted while this session
     * ran: its boot id changed ... phone booted again at 2026-11-04 23:41:24.4 (boot count 69 -> 69)". The phone had not restarted:
     * the folder's boot.txt had been scrubbed in place ('boot_id=<redacted:guid>', so on the S10+ after every collection) and the
     * redaction mark was compared as an id. Its 'last write 13:24:04.3' was the recovery's own last-log-write.txt.
     */
    @Test fun aScrubbedBootIdIsNotTakenForANewBoot() {
        val dir = File(LinuxRuntime.logDir(app), "2026-11-09-12-grand-theft-auto-v").apply { mkdirs() }
        File(dir, "session.log").writeText("x\n")
        File(dir, "boot.txt").writeText("boot_id=<redacted:guid>\nboot_count=69\nbooted_at_ms=1793815884454\n")
        BootInfo.reader = { BootInfo.Boot("0d3c8f0e-6a8b-4c55-9d21-8f2b6a1e4c77", 69, 1793815884455L) }
        SessionArtifacts.finishAbandoned(app)
        val note = File(dir, "ended-without-teardown.txt").readText()
        assertFalse(note, note.contains("restarted"))
        assertTrue(note, note.contains("this session's boot (no restart)"))
    }

    @Test fun theRestartNoteNamesTheSessionsOwnLastWriteNotTheRecoverys() {
        val dir = File(LinuxRuntime.logDir(app), "2026-11-09-05-steam").apply { mkdirs() }
        val log = File(dir, "session.log").apply { writeText("x\n") }
        BootInfo.write(dir, BootInfo.Boot("old-boot", 68, 1_000L))
        val ended = (System.currentTimeMillis() - 3L * 3600 * 1000) / 1000 * 1000
        log.setLastModified(ended)
        File(dir, "boot.txt").setLastModified(ended - 60_000)
        BootInfo.reader = { BootInfo.Boot("new-boot", 69, ended + 60_000) }
        SessionArtifacts.finishAbandoned(app)
        val note = File(dir, "ended-without-teardown.txt").readText()
        val f = java.text.SimpleDateFormat("yyyy-MM-dd HH:mm:ss.S", java.util.Locale.US)
        assertTrue(note, note.contains("last write to these logs ${f.format(java.util.Date(ended))}"))
    }

    @Test fun theNewestAbandonedSessionGetsWhatLogdStillHolds() {
        val dir = File(LinuxRuntime.logDir(app), "2026-11-07-04-steam").apply { mkdirs() }
        File(dir, "session.log").writeText("x\n")
        SessionArtifacts.finishAbandoned(app)
        val after = File(dir, "logcat-after.txt").readText()
        assertTrue(after, after.startsWith("Android's log of this app's processes as it stood when the app next started"))
    }

    @Test fun anAbandonedSessionFromThisBootDoesNotClaimARestart() {
        val dir = File(LinuxRuntime.logDir(app), "2026-11-07-02-steam").apply { mkdirs() }
        File(dir, "session.log").writeText("x\n")
        BootInfo.write(dir, BootInfo.Boot("same", 412, 1_000L))
        BootInfo.reader = { BootInfo.Boot("same", 412, 1_000L) }
        SessionArtifacts.finishAbandoned(app)
        val note = File(dir, "ended-without-teardown.txt").readText()
        assertFalse(note, note.contains("restarted"))
        assertTrue(note, note.contains("this session's boot (no restart)"))
    }

    @Test fun theEndOfASessionAddsFreeStorageAndWhatCouldNotBeRead() {
        val dir = File(LinuxRuntime.logDir(app), "2026-11-07-03-steam").apply { mkdirs() }
        File(dir, "device.txt").writeText("DroidDeck session report\n")
        File(dir, "wayland.log").writeText("compositor\n") // so collect does not ask the (native) compositor for its log
        Readability.refused("thermal zones", "/sys/class/thermal: EACCES")
        SessionArtifacts.collect(app, dir, "session stopped")
        val text = File(dir, "device.txt").readText()
        assertTrue(text, text.startsWith("DroidDeck session report\n"))
        assertTrue(text, text.contains("At the session's end"))
        assertTrue(text, text.contains("App storage free"))
        assertTrue(text, text.contains("thermal zones: refused (/sys/class/thermal: EACCES)"))
        assertTrue(File(dir, "exits.txt").readText().startsWith("Android recorded no exit"))
    }

    @Test fun theExitsDuringASessionAreKeptAndOlderOnesLeftOut() {
        val exits = listOf(
            SessionArtifacts.Exit(1_000L, 1, "p", 2, 9, 100, 0, 0, null),
            SessionArtifacts.Exit(5_000L, 2, "p:xboxlogin", 3, 9, 400, 0, 0, null),
        )
        assertEquals(listOf(2), SessionArtifacts.exitsBetween(exits, 4_000L, 9_000L).map { it.pid })
    }
}
