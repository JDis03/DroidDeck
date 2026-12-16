package com.droiddeck.launcher.input

import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

/** What a key event becomes as evdev presses when a non-US guest layout is on (android-free). */
class LayoutKeysTest {
    private val fr = KeyLayouts.parseTable(File("src/main/assets/wayland/layouts/fr.keys").readLines())
    private val de = KeyLayouts.parseTable(File("src/main/assets/wayland/layouts/de.keys").readLines())
    private fun p(code: Int, down: Boolean) = LayoutKeys.Press(code, down)
    private val SHIFT = 42
    private val ALTGR = 100

    @Test fun hardwareKeysGoByPositionSoTheGuestLayoutDoesTheMapping() {
        // Android already turned this key into KEYCODE_A on an AZERTY board; its scan code is still the Q position (16)
        assertEquals(listOf(p(16, true)), LayoutKeys.translate(fr, virtual = false, scanCode = 16, ch = 'a'.code, keyEvdev = 30, shiftKey = false, down = true))
        assertEquals(listOf(p(16, false)), LayoutKeys.translate(fr, virtual = false, scanCode = 16, ch = 'a'.code, keyEvdev = 30, shiftKey = false, down = false))
    }

    @Test fun hardwareShiftIsSentAsItIs() {
        assertEquals(listOf(p(SHIFT, true)), LayoutKeys.translate(fr, virtual = false, scanCode = SHIFT, ch = 0, keyEvdev = SHIFT, shiftKey = true, down = true))
    }

    @Test fun softKeyboardCharactersGoThroughTheLayoutTable() {
        assertEquals(listOf(p(16, true)), LayoutKeys.translate(fr, true, 0, 'a'.code, -1, false, true))
        assertEquals(listOf(p(2, false)), LayoutKeys.translate(fr, true, 0, '&'.code, -1, false, false))
        assertEquals(listOf(p(SHIFT, true), p(2, true)), LayoutKeys.translate(fr, true, 0, '1'.code, -1, false, true))
        assertEquals(listOf(p(2, false), p(SHIFT, false)), LayoutKeys.translate(fr, true, 0, '1'.code, -1, false, false))
        assertEquals(listOf(p(ALTGR, true), p(11, true)), LayoutKeys.translate(fr, true, 0, '@'.code, -1, false, true))
        assertEquals(listOf(p(44, true)), LayoutKeys.translate(de, true, 0, 'y'.code, -1, false, true))
        assertEquals(listOf(p(21, true)), LayoutKeys.translate(de, true, 0, 'z'.code, -1, false, true))
    }

    @Test fun theSoftKeyboardsOwnShiftIsDroppedBecauseTheTableAddsItsOwn() {
        assertEquals(emptyList<LayoutKeys.Press>(), LayoutKeys.translate(fr, true, 0, 0, SHIFT, true, true))
    }

    @Test fun nonPrintingSoftKeysKeepTheirEvdevCode() {
        assertEquals(listOf(p(28, true)), LayoutKeys.translate(fr, true, 0, '\n'.code, 28, false, true))
        assertEquals(listOf(p(14, false)), LayoutKeys.translate(fr, true, 0, 0, 14, false, false))
    }

    @Test fun aCharTheLayoutCannotTypeIsNotHandled() {
        assertNull(LayoutKeys.translate(fr, true, 0, 0x4e2d, -1, false, true))
    }

    @Test fun anUnknownKeyWithNoCodeIsNotHandled() {
        assertNull(LayoutKeys.translate(fr, true, 0, 0, -1, false, true))
        assertNull(LayoutKeys.translate(fr, false, 0, 0, -1, false, true))
    }
}
