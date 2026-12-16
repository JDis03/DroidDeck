package com.droiddeck.launcher.session

import android.content.Context
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

/** t107 quick input settings: defaults are today's behaviour, choices are kept, a reset puts them back. NOT run on the PC (Robolectric needs a gradle build); run at the next compile. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class KeyboardPrefsTest {
    private val app get() = RuntimeEnvironment.getApplication()

    @Before fun clear() { app.getSharedPreferences("session", Context.MODE_PRIVATE).edit().clear().commit() }

    @Test fun defaultsAreTodaysBehaviour() {
        assertEquals("us", SessionPrefs.keyboardLayout(app))
        assertTrue(SessionPrefs.keyboardAutoPopup(app))
        assertEquals(SessionPrefs.KEYBOARD_ANDROID, SessionPrefs.keyboardDefaultType(app))
        assertFalse(SessionPrefs.touchQuickButton(app))
        assertEquals(SessionPrefs.TOUCH_AUTO, SessionPrefs.touchBeforeOff(app))
    }

    @Test fun choicesAreKeptAndBadValuesFallBack() {
        SessionPrefs.setKeyboardLayout(app, "fr")
        assertEquals("fr", SessionPrefs.keyboardLayout(app))
        SessionPrefs.setKeyboardLayout(app, "auto")
        assertEquals("auto", SessionPrefs.keyboardLayout(app))
        app.getSharedPreferences("session", Context.MODE_PRIVATE).edit().putString("keyboardLayout", "klingon").commit()
        assertEquals("us", SessionPrefs.keyboardLayout(app))
        SessionPrefs.setKeyboardDefaultType(app, SessionPrefs.KEYBOARD_PC)
        assertEquals(SessionPrefs.KEYBOARD_PC, SessionPrefs.keyboardDefaultType(app))
        SessionPrefs.setKeyboardAutoPopup(app, false)
        assertFalse(SessionPrefs.keyboardAutoPopup(app))
    }

    @Test fun resettingSettingsPutsThemBack() {
        SessionPrefs.setKeyboardLayout(app, "de")
        SessionPrefs.setKeyboardAutoPopup(app, false)
        SessionPrefs.setKeyboardDefaultType(app, SessionPrefs.KEYBOARD_PC)
        SessionPrefs.setTouchQuickButton(app, true)
        assertTrue(SettingsReset.resetAll(app, gameProfiles = false))
        assertEquals("us", SessionPrefs.keyboardLayout(app))
        assertTrue(SessionPrefs.keyboardAutoPopup(app))
        assertEquals(SessionPrefs.KEYBOARD_ANDROID, SessionPrefs.keyboardDefaultType(app))
        assertFalse(SessionPrefs.touchQuickButton(app))
    }

    @Test fun touchToggleNamesMatchThePrefs() {
        assertEquals(SessionPrefs.TOUCH_OFF, com.droiddeck.launcher.input.TouchToggle.OFF)
        assertEquals(SessionPrefs.TOUCH_AUTO, com.droiddeck.launcher.input.TouchToggle.AUTO)
    }
}
