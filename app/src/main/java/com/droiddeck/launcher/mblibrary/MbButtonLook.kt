package com.droiddeck.launcher.mblibrary

import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.compositeOver
import androidx.compose.ui.graphics.luminance

/**
 * How the tab's buttons are inked (11-12, DEV56 k7b: the report sheet's Send showed dark accent ink on the dark sheet with no
 * fill whenever it was disabled or sending, so it read as missing). Enabled primary = the accent fill with its own ink;
 * disabled = a faint neutral fill with readable dimmed ink, never the primary's dark ink without its fill.
 */
internal object MbButtonLook {
    fun ink(primary: Boolean, enabled: Boolean, onPrimary: Color, onBackground: Color): Color = when {
        primary && enabled -> onPrimary
        enabled -> onBackground
        else -> onBackground.copy(alpha = 0.62f)
    }

    /** Fill under a disabled button (primary or not), so its outline reads on any sheet. */
    fun disabledFill(onBackground: Color): Color = onBackground.copy(alpha = 0.10f)

    /** WCAG contrast of [fg] drawn over [bg] (alpha composited over [bg]). */
    fun contrast(fg: Color, bg: Color): Double {
        val a = fg.compositeOver(bg).luminance() + 0.05
        val b = bg.luminance() + 0.05
        return if (a > b) (a / b).toDouble() else (b / a).toDouble()
    }
}
