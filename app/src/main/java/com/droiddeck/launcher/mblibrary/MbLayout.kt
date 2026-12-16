package com.droiddeck.launcher.mblibrary

import kotlin.math.roundToInt

/**
 * How the MaliBridge tab lays out on a screen. Width and height are dp after the app's UI scale.
 * short: under 420 tall. bottom: portrait (navigation at the bottom). iconRail: under 600 wide with a rail.
 * twoPane: wider than tall with at least 600dp after the rail (games on the left, their page on the right); otherwise one pane at a time.
 * small: short side 480 or less (phones, handhelds): everything inside the tab drawn smaller.
 * listWidthDp: the left pane. listPaneDp: the width the game list gets (the left pane, or the whole pane). tier: the detail page's width class, 0 full, 1 under 760 (card two columns), 2 under 470 (card one column).
 */
data class MbLayout(val short: Boolean, val bottom: Boolean, val iconRail: Boolean, val twoPane: Boolean, val listWidthDp: Int, val tier: Int, val small: Boolean = false, val listPaneDp: Int = 0) {
    /** Compact = small and under 420 tall: the whole game page on one screen. */
    val compact: Boolean get() = small && short
    /** The filter row (two pills, the filter menu, the sync chip): one line from 420 dp of list width, else pills over the rest. */
    val filterRowLines: Int get() = if (listPaneDp in 1 until 420) 2 else 1
    companion object {
        fun railFor(widthDp: Int, heightDp: Int) = if (heightDp > widthDp) 0 else if (widthDp < 600) 64 else 92

        fun of(widthDp: Int, heightDp: Int, paneWidthDp: Int = widthDp - railFor(widthDp, heightDp)): MbLayout {
            val bottom = heightDp > widthDp
            val short = heightDp < 420
            val twoPane = widthDp > heightDp && paneWidthDp >= 600
            val small = minOf(widthDp, heightDp) <= 480
            val list = if (small && short) 204 else if (small) 224 else if (short) 226 else if (widthDp < 1000) 250 else 286
            val detail = if (twoPane) paneWidthDp - list else paneWidthDp
            return MbLayout(short, bottom, !bottom && widthDp < 600, twoPane, list, if (detail < 470) 2 else if (detail < 760) 1 else 0, small, if (twoPane) list else paneWidthDp)
        }

        /** Dp width or height after the app's UI scale (percent), the same rounding as scaledAppConfiguration. */
        fun scaled(dp: Int, scalePercent: Int): Int = (dp / (scalePercent / 100f)).roundToInt()
    }
}
