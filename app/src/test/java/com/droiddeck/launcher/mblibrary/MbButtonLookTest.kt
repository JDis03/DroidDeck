package com.droiddeck.launcher.mblibrary

import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.compositeOver
import org.junit.Assert.assertTrue
import org.junit.Test

class MbButtonLookTest {
    private val sheet = Color(0xFF121417)          // the report sheet's surface (dark themes)
    private val onBackground = Color(0xFFF2F4F7)
    private val accent = Color(0xFFF2A33A)          // MB_ACCENT
    private val onAccent = Color(0xFF1C1003)        // MB_ON_ACCENT

    @Test fun oldDisabledSendWasUnreadable() {
        // what DEV56 saw: the primary's dark ink, no fill, at half alpha, on the dark sheet
        val old = onAccent.copy(alpha = 0.5f)
        assertTrue(MbButtonLook.contrast(old, sheet) < 1.5)
    }

    @Test fun disabledSendReadsOnTheSheet() {
        val bg = MbButtonLook.disabledFill(onBackground).compositeOver(sheet)
        val ink = MbButtonLook.ink(primary = true, enabled = false, onPrimary = onAccent, onBackground = onBackground)
        assertTrue("disabled ink contrast ${MbButtonLook.contrast(ink, bg)}", MbButtonLook.contrast(ink, bg) >= 4.5)
    }

    @Test fun enabledSendIsHighContrastAndFilled() {
        val ink = MbButtonLook.ink(primary = true, enabled = true, onPrimary = onAccent, onBackground = onBackground)
        assertTrue(MbButtonLook.contrast(ink, accent) >= 7.0)
        // and the fill stands out from the sheet
        assertTrue(MbButtonLook.contrast(accent, sheet) >= 7.0)
    }
}
