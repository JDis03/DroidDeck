package com.droiddeck.launcher.input

import org.junit.Assert.*
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class GesturePrefsTest {
    @Test fun relativeMouseModeSurvivesSerializationAndRejectsUnknownValues() {
        val on = TouchGestureConfig(relativeMouseMode = TouchGestureConfig.RELATIVE_MOUSE_ON)
        assertEquals(TouchGestureConfig.RELATIVE_MOUSE_ON, TouchGestureConfig.fromJson(on.toJson()).relativeMouseMode)
        assertEquals(TouchGestureConfig.RELATIVE_MOUSE_AUTO, TouchGestureConfig.fromJson("""{"relativeMouseMode":9}""").relativeMouseMode)
        assertEquals(TouchGestureConfig.RELATIVE_MOUSE_AUTO, TouchGestureConfig.fromJson("{}").relativeMouseMode)
    }

    @Test fun autoNeverGoesRelativeForDirectTouchWithoutAMouse() {
        val auto = TouchGestureConfig.RELATIVE_MOUSE_AUTO
        assertEquals(TouchGestureConfig.RELATIVE_MOUSE_OFF, TouchGestureConfig.gamescopeRelativeMouse(auto, mouseAttached = false, touchpad = false))
        assertEquals(auto, TouchGestureConfig.gamescopeRelativeMouse(auto, mouseAttached = true, touchpad = false))
        assertEquals(auto, TouchGestureConfig.gamescopeRelativeMouse(auto, mouseAttached = false, touchpad = true))
    }

    @Test fun aChosenRelativeMouseModeIsSentAsIs() {
        for (mode in listOf(TouchGestureConfig.RELATIVE_MOUSE_ON, TouchGestureConfig.RELATIVE_MOUSE_OFF))
            for (mouse in listOf(false, true)) for (pad in listOf(false, true))
                assertEquals(mode, TouchGestureConfig.gamescopeRelativeMouse(mode, mouse, pad))
    }

    @Test fun removedOptionsAreIgnoredWhenLoadingExistingSettings() {
        val old = """{"holdMouseButtonWhileTouchingEnabled":true,"holdMouseButtonWhileTouchingAction":"right_click",
            "showClickHighlight":true,"showCursorInTouchscreenMode":true,"tapAction":"key_E","longPressDelay":650}"""
        val config = TouchGestureConfig.fromJson(old)
        assertEquals("key_E", config.tapAction)
        assertEquals(650, config.longPressDelay)
        assertFalse(config.toJson().contains("holdMouseButtonWhileTouching"))
        assertFalse(config.toJson().contains("showClickHighlight"))
        assertFalse(config.toJson().contains("showCursorInTouchscreenMode"))
    }

    @Test fun gameOverridesFallBackToDefaultsAndSurviveSerialization() {
        val context = RuntimeEnvironment.getApplication()
        val defaults = TouchGestureConfig(tapAction = "key_E", mouseDragMovementMode = "relative")
        GesturePrefs.save(context, null, defaults)
        assertEquals(defaults, GesturePrefs.read(context, "123"))
        val game = defaults.copy(twoFingerTapAction = "show_keyboard", longPressDelay = 650)
        GesturePrefs.save(context, "123", game)
        assertEquals(game, GesturePrefs.read(context, "123"))
        assertEquals(defaults, GesturePrefs.read(context, "456"))
        GesturePrefs.clear(context, "123")
        assertEquals(defaults, GesturePrefs.read(context, "123"))
    }

    @Test fun aTouchUnderLockGameHoldsTheLeftButtonUnlessThePlayerChoseForIt() {
        val context = RuntimeEnvironment.getApplication()
        context.getSharedPreferences("touch_gestures", 0).edit().clear().commit()
        val none = TouchGestureConfig.MOUSE_BEHAVIOR_NONE
        assertEquals(none, GesturePrefs.read(context, "1629520", knownTouchGame = true).directHoldBehavior)
        assertEquals(TouchGestureConfig.MOUSE_BEHAVIOR_CLICK, GesturePrefs.read(context, "1629520").directHoldBehavior)
        // the player's own all-games hold choice other than the default stays
        GesturePrefs.save(context, null, TouchGestureConfig(directHoldBehavior = TouchGestureConfig.MOUSE_BEHAVIOR_HOLD))
        assertEquals(TouchGestureConfig.MOUSE_BEHAVIOR_HOLD, GesturePrefs.read(context, "1629520", knownTouchGame = true).directHoldBehavior)
        GesturePrefs.clear(context, null)
        // a choice saved for this game wins, whatever it is
        GesturePrefs.save(context, "1629520", TouchGestureConfig(directHoldBehavior = TouchGestureConfig.MOUSE_BEHAVIOR_CLICK))
        assertEquals(TouchGestureConfig.MOUSE_BEHAVIOR_CLICK, GesturePrefs.read(context, "1629520", knownTouchGame = true).directHoldBehavior)
        GesturePrefs.clear(context, "1629520")
        // Relative mouse Off for a game is touch under the lock, known or not; On is the camera swipe even for a known game
        GesturePrefs.save(context, "1332010", TouchGestureConfig(relativeMouseMode = TouchGestureConfig.RELATIVE_MOUSE_OFF))
        assertEquals(none, GesturePrefs.read(context, "1332010").directHoldBehavior)
        GesturePrefs.save(context, "1629520", TouchGestureConfig(relativeMouseMode = TouchGestureConfig.RELATIVE_MOUSE_ON))
        assertEquals(TouchGestureConfig.MOUSE_BEHAVIOR_CLICK, GesturePrefs.read(context, "1629520", knownTouchGame = true).directHoldBehavior)
        assertEquals(TouchGestureConfig.MOUSE_BEHAVIOR_CLICK, GesturePrefs.readSavedFor(context, "1332010").directHoldBehavior)
        context.getSharedPreferences("touch_gestures", 0).edit().clear().commit()
    }

    @Test fun touchUnderLockFollowsTheRelativeMouseChoiceThenTheTable() {
        for (known in listOf(false, true)) {
            assertTrue(TouchGestureConfig.touchUnderLock(TouchGestureConfig.RELATIVE_MOUSE_OFF, known))
            assertFalse(TouchGestureConfig.touchUnderLock(TouchGestureConfig.RELATIVE_MOUSE_ON, known))
            assertEquals(known, TouchGestureConfig.touchUnderLock(TouchGestureConfig.RELATIVE_MOUSE_AUTO, known))
        }
    }
}
