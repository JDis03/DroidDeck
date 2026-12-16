package com.droiddeck.launcher.ui

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner

@RunWith(RobolectricTestRunner::class)
class MbLibraryRailTest {
    @Suppress("UNUSED_PARAMETER") private fun state(picker: Boolean = false, stores: Boolean = true, home: Boolean = false) = FrontEndState(
        installed = "x", ready = true, available = null, busy = false, stage = "", percent = 0, desktopInstalled = true,
        offlineAccount = null, offline = false, frameGenLabel = "", romsDir = null, logsEnabled = true,
        steamGames = emptyList(), emulators = emptyList(), running = null, shortcutPicker = picker, isHomeApp = home,
    )

    @Test fun libraryAppearsOnceRightAfterGames() {
        for (stores in listOf(true, false)) for (home in listOf(true, false)) {
            val keys = navigationKeys(state(stores = stores, home = home))
            assertEquals(keys.toString(), 1, keys.count { it == "library" })
            assertEquals(keys.indexOf("games") + 1, keys.indexOf("library"))
        }
    }

    @Test fun everyBottomBarItemFitsOnAPhone() {
        for (width in listOf(360f, 412f)) for (home in listOf(false, true)) {
            val n = navigationKeys(state(home = home)).size
            val w = bottomItemWidth(width, n)
            assertTrue("$n items at $width dp: $w each, never under 48", w >= 48f)
            if (n * 48f <= width) assertTrue("$n items fit in $width dp at $w each", w * n <= width + 0.01f)
        }
        assertEquals(88f, bottomItemWidth(1200f, 8), 0.01f)
        assertEquals(60f, bottomItemWidth(480f, 8), 0.01f)
        assertEquals("412 dp, 8 items: all on screen", 51.5f, bottomItemWidth(412f, 8), 0.01f)
        assertEquals("360 dp, 7 items: all on screen (was 56 each, 392 dp)", 51.43f, bottomItemWidth(360f, 7), 0.01f)
    }

    @Test fun notInTheShortcutPicker() {
        assertTrue("library" !in navigationKeys(state(picker = true)))
    }
}
