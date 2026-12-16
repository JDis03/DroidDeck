package com.droiddeck.launcher.session

import android.app.ActivityManager
import android.app.ActivityManager.RunningAppProcessInfo
import android.app.ApplicationExitInfo
import com.droiddeck.launcher.runtime.LinuxRuntime
import java.io.File
import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.Shadows.shadowOf
import org.robolectric.annotation.Config
import org.robolectric.shadows.ShadowActivityManager.ApplicationExitInfoBuilder

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class SessionArtifactsExitDetailTest {
    private val app get() = RuntimeEnvironment.getApplication()
    private val exitAt = 1_761_400_000_000L

    private fun exit(time: Long = exitAt) =
        SessionArtifacts.Exit(time, 4242, "com.droiddeck.launcher", ApplicationExitInfo.REASON_OTHER, 0,
            RunningAppProcessInfo.IMPORTANCE_CACHED, 1024L, 2048L, null)

    private fun addExit(time: Long) = shadowOf(app.getSystemService(ActivityManager::class.java)).addApplicationExitInfo(
        ApplicationExitInfoBuilder.newBuilder().setPid(4242).setProcessName(app.packageName)
            .setReason(ApplicationExitInfo.REASON_OTHER).setStatus(0)
            .setImportance(RunningAppProcessInfo.IMPORTANCE_CACHED)
            .setPss(1024L).setRss(2048L).setTimestamp(time).build())

    private fun recoveredEvent(dir: File): JSONObject =
        File(dir, "events.jsonl").readLines().map { JSONObject(it) }.last { it.getString("event") == "session.artifacts_recovered" }

    @Test fun theEventNamesTheRecordsTimePidAndProcess() {
        val f = SessionArtifacts.exitEventFields(exit(), sessionStartMs = exitAt - 600_000, lastLogWriteMs = exitAt - 1_000)
        assertEquals("killed by the system (other)", f["android_exit"])
        assertEquals("2025-10-25T13:46:40.000Z", f["android_exit_time"])
        assertEquals(4242, f["android_exit_pid"])
        assertEquals("com.droiddeck.launcher", f["android_exit_process"])
        assertEquals("at_session_end", f["android_exit_relation"])
    }

    @Test fun aRecordBeforeTheSessionStartedIsSaidToBeOlder() {
        val f = SessionArtifacts.exitEventFields(exit(), sessionStartMs = exitAt + 5_000, lastLogWriteMs = exitAt + 60_000)
        assertEquals("before_session", f["android_exit_relation"])
    }

    @Test fun aRecordAfterTheLastLogLineIsNotTheSessionsEnd() {
        val f = SessionArtifacts.exitEventFields(exit(), sessionStartMs = exitAt - 600_000, lastLogWriteMs = exitAt - 11 * 60_000)
        assertEquals("after_session", f["android_exit_relation"])
        assertEquals("after the session (not its end)", f["android_exit_note"])
    }

    @Test fun theExitLineCarriesTheSameLabel() {
        val text = SessionArtifacts.exitText(listOf(exit()), lastLogWriteMs = exitAt - 11 * 60_000)
        assertTrue(text, text.contains("after the session (not its end)"))
        assertFalse(SessionArtifacts.exitText(listOf(exit()), lastLogWriteMs = exitAt - 1_000).contains("not its end"))
    }

    @Test fun theRecoveredEventCarriesTheDetailAndLabel() {
        val dir = File(LinuxRuntime.logDir(app), "2026-10-25-04-steam").apply { mkdirs() }
        File(dir, "session.log").apply { writeText("x\n"); setLastModified(exitAt - 11 * 60_000) }
        addExit(exitAt)
        SessionArtifacts.finishAbandoned(app)
        val e = recoveredEvent(dir)
        assertEquals(4242, e.getInt("android_exit_pid"))
        assertEquals("2025-10-25T13:46:40.000Z", e.getString("android_exit_time"))
        assertEquals("after_session", e.getString("android_exit_relation"))
        assertTrue(File(dir, "ended-without-teardown.txt").readText().contains("after the session (not its end)"))
    }

    @Test fun aRecordThatAppearsOnALaterPassIsAddedToTheNoteOnce() {
        val dir = File(LinuxRuntime.logDir(app), "2026-10-25-05-steam").apply { mkdirs() }
        File(dir, "session.log").apply { writeText("x\n"); setLastModified(exitAt - 11 * 60_000) }
        SessionArtifacts.finishAbandoned(app, beforeGuestStart = true)
        val first = File(dir, "ended-without-teardown.txt").readText()
        assertFalse(first, first.contains("pid 4242"))
        addExit(exitAt)
        SessionArtifacts.finishAbandoned(app, beforeGuestStart = true)
        SessionArtifacts.finishAbandoned(app)
        val later = File(dir, "ended-without-teardown.txt").readText()
        assertTrue(later, later.contains("pid 4242"))
        assertEquals(later, 1, Regex("pid 4242").findAll(later).count())
    }
}
