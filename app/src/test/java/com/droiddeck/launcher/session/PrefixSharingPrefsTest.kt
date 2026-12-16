package com.droiddeck.launcher.session

import android.content.Context
import com.droiddeck.launcher.R
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config
import java.io.File

/** The Storage page's prefix sharing switch (a toggle, default on): the guest gets DD_PFX_LINKS=1 or =0 (=0 makes
 *  every prefix real files again at the next session start, droiddeck-pfxlinks revert-all). */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class PrefixSharingPrefsTest {
    private val app get() = RuntimeEnvironment.getApplication()
    private val saved get() = app.getSharedPreferences("session", Context.MODE_PRIVATE)

    @Before fun clear() { saved.edit().clear().commit() }

    @Test fun sharingIsOnUntilTurnedOff() {
        assertTrue(SessionPrefs.prefixSharing(app))
    }

    @Test fun theChoiceIsKept() {
        SessionPrefs.setPrefixSharing(app, false)
        assertFalse(SessionPrefs.prefixSharing(app))
        SessionPrefs.setPrefixSharing(app, true)
        assertTrue(SessionPrefs.prefixSharing(app))
    }

    @Test fun theGuestIsToldBothWays() {
        assertEquals("DD_PFX_LINKS=1", SessionPrefs.prefixSharingEnv(true))
        assertEquals("DD_PFX_LINKS=0", SessionPrefs.prefixSharingEnv(false))
    }

    @Test fun everySessionPassesTheSwitch() {
        var dir: File? = File("").absoluteFile
        while (dir != null && !File(dir, "app/src/main/java/com/droiddeck/launcher/session/SessionService.kt").isFile) dir = dir.parentFile
        val src = File(dir!!, "app/src/main/java/com/droiddeck/launcher/session/SessionService.kt").readText()
        val add = src.indexOf("guest.add(SessionPrefs.prefixSharingEnv(SessionPrefs.prefixSharing(this)))")
        assertTrue("SessionService must pass DD_PFX_LINKS", add > 0)
        assertTrue("before the session script is appended", add < src.indexOf("guest.add(LinuxRuntime.SESSION_SCRIPT)"))
        assertTrue("before the shell/desktop copies of the list", add < src.indexOf("val shellGuest = ArrayList(guest)"))
    }

    @Test fun theStorageRowSaysWhatItDoesInPlainWords() {
        val title = app.getString(R.string.storage_sharing_title)
        val hint = app.getString(R.string.storage_sharing_hint)
        val savedText = app.getString(R.string.storage_sharing_saved, "1.2 GB")
        assertTrue(title.isNotBlank())
        assertTrue(hint.contains("370 MB"))
        assertTrue(savedText.contains("1.2 GB"))
        for (text in listOf(title, hint, savedText, app.getString(R.string.storage_sharing_group))) {
            for (word in listOf("symlink", "link", "prefix", "store", "dedup", "hash"))
                assertFalse("'$word' in '$text'", text.lowercase().contains(word))
        }
    }

    @Test fun resettingSettingsTurnsItBackOn() {
        SessionPrefs.setPrefixSharing(app, false)
        assertTrue(SettingsReset.resetAll(app, gameProfiles = false))
        assertTrue(SessionPrefs.prefixSharing(app))
    }
}
