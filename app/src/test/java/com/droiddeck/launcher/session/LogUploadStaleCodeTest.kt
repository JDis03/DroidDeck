package com.droiddeck.launcher.session

import android.app.Activity
import android.app.AlertDialog
import android.app.Application
import android.app.NotificationManager
import android.content.Context
import android.os.Looper
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.Robolectric
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.Shadows.shadowOf
import org.robolectric.android.controller.ActivityController
import org.robolectric.annotation.Config
import org.robolectric.shadows.ShadowAlertDialog
import org.robolectric.shadows.ShadowDialog

/* The 'Logs sent' dialog of an upload came back over the next session's start (seen 5 times on a test tablet): a code dialog
 * that went with its screen (Stop, Home, a new session started from the main screen) stays 'unseen', so every screen that
 * resumed after it showed it again. A session's screen no longer brings back a code that is waiting, and a code whose dialog
 * came back once is seen when it goes with a screen again; it stays the last code and in its notification. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class LogUploadStaleCodeTest {
    private val app: Application get() = RuntimeEnvironment.getApplication()
    private val controllers = mutableListOf<ActivityController<Activity>>()

    private fun open(session: Boolean): ActivityController<Activity> = Robolectric.buildActivity(Activity::class.java).setup().also {
        it.get().setTheme(android.R.style.Theme_DeviceDefault)
        controllers += it
        if (session) LogUpload.attach(it.get(), showWaitingCode = false) else LogUpload.attach(it.get())
    }

    private fun pause(c: ActivityController<Activity>) { LogUpload.detach(c.get()); c.pause() }

    private fun latestDialog(): AlertDialog? = ShadowAlertDialog.getLatestAlertDialog()?.takeIf { it.isShowing }

    private fun notifiedCode(): String? = shadowOf(app.getSystemService(NotificationManager::class.java))
        .getNotification(LogUpload.NOTIFICATION_ID)?.extras?.getCharSequence("android.text")?.toString()

    @Before fun clean() {
        app.getSharedPreferences("log_upload", Context.MODE_PRIVATE).edit().clear().commit()
        if (LogUpload.sendingSince != null) LogUpload.finished(app, Result.failure(Exception("reset")))
        ShadowDialog.reset()
    }

    @After fun close() {
        controllers.forEach { runCatching { LogUpload.detach(it.get()); it.pause().stop().destroy() } }
        LogUploadService.instance?.stopNow(remove = true)
    }

    @Test fun aCodeLeftOpenAtStopDoesNotComeBackOverTheNextSessionStart() {
        val session = open(session = true)
        LogUpload.begin()
        LogUpload.finished(app, Result.success("ML-OLD5"))
        assertTrue(latestDialog()!!.isShowing)
        session.get().finish()                // Stop with the dialog open
        pause(session)
        ShadowDialog.reset()
        val main = open(session = false)      // the main screen shows it once more, as before
        assertTrue(latestDialog()!!.isShowing)
        pause(main)                           // the next session is started from it
        ShadowDialog.reset()
        open(session = true)
        assertNull(latestDialog())
        assertFalse(LogUpload.LastCode.unseen(app))
        assertEquals("ML-OLD5", LogUpload.lastCode(app))
        ShadowDialog.reset()
        open(session = false)                 // nor on the main screen after that session
        assertNull(latestDialog())
    }

    @Test fun aCodeThatCameWhileAwayIsShownOnTheMainScreenNotOverTheNextSessionStart() {
        val session = open(session = true)
        LogUpload.begin()
        pause(session)                        // Stop mid-upload
        ShadowDialog.reset()
        LogUpload.finished(app, Result.success("ML-AWAY"))
        assertEquals("Your code is ML-AWAY", notifiedCode())
        val main = open(session = false)
        assertTrue(latestDialog()!!.isShowing)
        pause(main)                           // a session started with it open
        ShadowDialog.reset()
        val next = open(session = true)
        assertNull(latestDialog())
        assertEquals("Your code is ML-AWAY", notifiedCode())
        pause(next)
        ShadowDialog.reset()
        val back = open(session = false)      // back on the main screen it is there once more; going again = seen
        assertTrue(latestDialog()!!.isShowing)
        pause(back)
        ShadowDialog.reset()
        open(session = false)
        assertNull(latestDialog())
        assertEquals("ML-AWAY", LogUpload.lastCode(app))
    }

    @Test fun theSessionScreenStillShowsTheProgressAndACodeThatComesWhileItIsOpen() {
        open(session = true)
        LogUpload.begin()
        val again = open(session = true)
        val progress = latestDialog()!!
        assertTrue(progress.isShowing)
        LogUpload.finished(app, Result.success("ML-LIVE"))
        val code = latestDialog()!!
        assertTrue(code !== progress && code.isShowing)
        code.getButton(AlertDialog.BUTTON_NEGATIVE).performClick()
        shadowOf(Looper.getMainLooper()).idle()
        assertFalse(LogUpload.LastCode.unseen(app))
        pause(again)
    }
}
