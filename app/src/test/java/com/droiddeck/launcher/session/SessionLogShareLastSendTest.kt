package com.droiddeck.launcher.session

import android.content.Context
import com.droiddeck.launcher.runtime.LinuxRuntime
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import org.junit.After
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

/** TEST22 S10+ (G4): INDEX.txt said "last Send logs never" on a phone that had sent a player log the day before from a build without
 *  sent.json; the last code's time (LogUpload.LastCode) stands in, else "not recorded". */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class SessionLogShareLastSendTest {
    private val app get() = RuntimeEnvironment.getApplication()
    private val logs get() = LinuxRuntime.logDir(app)

    @After fun clean() {
        SessionLogShare.clear(app)
        logs.listFiles()?.forEach { it.deleteRecursively() }
        app.getSharedPreferences("log_upload", Context.MODE_PRIVATE).edit().clear().commit()
    }

    private fun session(name: String): File = File(logs, name).apply { mkdirs(); File(this, "session.log").writeText("ran\n") }

    @Test fun theLastSendFallsBackToTheLastCodesTimeAndSaysNotRecordedWithoutOne() {
        val dir = session("2026-11-08-10-steam")
        val plan = SessionLogShare.Plan(emptyList(), listOf(dir to "full (the session sent)"), emptyList())
        assertTrue(SessionLogShare.indexText(app, dir, plan).contains("; last Send logs never\n"))
        val at = System.currentTimeMillis() - 86_400_000L
        LogUpload.LastCode.save(app, "ML-T006", at)
        val day = SimpleDateFormat("yyyy-MM-dd HH:mm", Locale.US).format(Date(at))
        val text = SessionLogShare.indexText(app, dir, plan)
        assertTrue(text, text.contains("; last Send logs $day (ML-T006)\n"))
        app.getSharedPreferences("log_upload", Context.MODE_PRIVATE).edit().remove("last_code_at").commit()
        val text2 = SessionLogShare.indexText(app, dir, plan)
        assertTrue(text2, text2.contains("; last Send logs not recorded (last code ML-T006)\n"))
        LogSent.mark(app, at + 60_000, dir.name)
        val text3 = SessionLogShare.indexText(app, dir, plan)
        assertTrue(text3, text3.contains("; last Send logs ${SimpleDateFormat("yyyy-MM-dd HH:mm", Locale.US).format(Date(at + 60_000))}\n"))
    }
}
