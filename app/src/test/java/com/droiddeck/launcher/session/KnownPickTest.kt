package com.droiddeck.launcher.session

import android.app.Application
import android.app.NotificationManager
import com.droiddeck.launcher.runtime.LinuxRuntime
import java.io.File
import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.Shadows.shadowOf
import org.robolectric.annotation.Config

/** KNOWN-GAME-PICK: steam-compatibility's compat-notice kind "known_pick" (a known game closed at start on the player's own tool
 *  while the table's tool is installed) becomes one notification with [Use <tool>] and [Keep mine]; each tap writes one file the
 *  guest reads, and nothing changes without a tap. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class KnownPickTest {
    private val app: Application get() = RuntimeEnvironment.getApplication()
    private val compat get() = File(LinuxRuntime.rootDir(app), "root/.local/share/droiddeck-compat")
    private val note = """{"kind": "known_pick", "app": "21690", "title": "Resident Evil 5", "from": "GE-Proton11-12",
        |"to": "DroidDeck-Proton-11-11.10", "dir": "DroidDeck-Proton 11-11.10", "valve": false}""".trimMargin()

    @Before fun clean() {
        compat.deleteRecursively()
        compat.mkdirs()
    }

    private fun offer() = KnownPick.parse(note)!!

    @Test fun theNoticeIsParsedAndOtherKindsAreNot() {
        val offer = offer()
        assertEquals("21690", offer.app)
        assertEquals("Resident Evil 5", offer.title)
        assertEquals("GE-Proton11-12", offer.mine)
        assertEquals("DroidDeck-Proton-11-11.10", offer.tool)
        assertEquals("DroidDeck-Proton 11-11.10", offer.dir)
        assertFalse(offer.valve)
        assertNull(KnownPick.parse("""{"kind": "picked", "app": "21690", "title": "x"}"""))
        assertNull(KnownPick.parse(note.replace("\"21690\"", "\"../x\"")))
        assertNull(KnownPick.parse(note.replace("\"DroidDeck-Proton 11-11.10\"", "\"\"")))
    }

    @Test fun aKnownPickIsANotificationWithTwoActions() {
        assertTrue(KnownPick.show(app, offer()))
        val shown = shadowOf(app.getSystemService(NotificationManager::class.java)).getNotification(KnownPick.NOTIFICATION_ID)
        assertNotNull(shown)
        assertEquals(2, shown.actions.size)
        assertEquals("Use DroidDeck-Proton-11-11.10", shown.actions[0].title.toString())
        assertEquals("Keep mine", shown.actions[1].title.toString())
        val text = shown.extras.getCharSequence("android.text").toString()
        assertTrue(text, text.contains("Resident Evil 5") && text.contains("GE-Proton11-12") && text.contains("DroidDeck-Proton-11-11.10"))
    }

    // Ledger 403 (DS2 on a G925 tablet): the prefix guard kept a game off its known tool and it showed only black there; the
    // notice says so ("held"), not "closed at start".
    @Test fun aHeldOfferSaysTheGameShowsNoPictureNotThatItClosed() {
        val held = KnownPick.parse(note.replace("\"valve\": false}", "\"valve\": false, \"held\": true}"))!!
        assertTrue(held.held)
        assertFalse(offer().held)
        assertTrue(KnownPick.show(app, held))
        val shown = shadowOf(app.getSystemService(NotificationManager::class.java)).getNotification(KnownPick.NOTIFICATION_ID)
        val text = shown.extras.getCharSequence("android.text").toString()
        assertTrue(text, text.contains("no picture") && !text.contains("closed at start"))
        assertTrue(text, text.contains("Resident Evil 5") && text.contains("GE-Proton11-12") && text.contains("DroidDeck-Proton-11-11.10"))
    }

    @Test fun useWritesTheRequestFileWithTheGameAndTheTool() {
        KnownPick.show(app, offer())
        val shown = shadowOf(app.getSystemService(NotificationManager::class.java)).getNotification(KnownPick.NOTIFICATION_ID)
        val intent = shadowOf(shown.actions[0].actionIntent).savedIntent
        assertEquals(KnownPick.ACTION_USE, intent.action)
        assertTrue(KnownPick.answer(app, intent))
        val request = JSONObject(File(compat, "known-pick-use.json").readText())
        assertEquals(1, request.getInt("version"))
        assertEquals("21690", request.getString("app"))
        assertEquals("DroidDeck-Proton 11-11.10", request.getString("dir"))
        assertFalse(request.getBoolean("valve"))
        assertFalse(File(compat, "known-pick-kept.json").exists())
    }

    @Test fun keepWritesTheMemoryForThatGameAndTool() {
        KnownPick.show(app, offer())
        val shown = shadowOf(app.getSystemService(NotificationManager::class.java)).getNotification(KnownPick.NOTIFICATION_ID)
        val intent = shadowOf(shown.actions[1].actionIntent).savedIntent
        assertEquals(KnownPick.ACTION_KEEP, intent.action)
        assertTrue(KnownPick.answer(app, intent))
        assertTrue(KnownPick.answer(app, intent))
        assertTrue(KnownPick.keep(app, "21690", "GE-Proton11-13"))
        assertTrue(KnownPick.keep(app, "7670", "GE-Proton11-12"))
        val kept = JSONObject(File(compat, "known-pick-kept.json").readText())
        assertEquals(1, kept.getInt("version"))
        val games = kept.getJSONObject("kept")
        assertEquals(listOf("GE-Proton11-12", "GE-Proton11-13"), (0 until games.getJSONArray("21690").length()).map { games.getJSONArray("21690").getString(it) })
        assertEquals("GE-Proton11-12", games.getJSONArray("7670").getString(0))
        assertFalse(File(compat, "known-pick-use.json").exists())
    }
}
