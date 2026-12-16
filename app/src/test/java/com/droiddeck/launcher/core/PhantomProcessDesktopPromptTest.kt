package com.droiddeck.launcher.core

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** H91, part 2: the prompt before a desktop start, once per state of the child-process limit. */
class PhantomProcessDesktopPromptTest {
    private val all = PhantomProcessStatus.values().toList()

    @Test
    fun limitOffOrOldAndroidNeverPrompts() {
        for (seen in listOf(null, "ENABLED", "UNSET", "DISABLED")) {
            assertFalse(PhantomProcessLimit.desktopPromptDue(PhantomProcessStatus.DISABLED, seen))
            assertFalse(PhantomProcessLimit.desktopPromptDue(PhantomProcessStatus.NOT_APPLICABLE, seen))
        }
    }

    @Test
    fun limitOnPromptsOnceThenNotAgain() {
        // a player log (Xiaomi 2311DRK48G): device.txt "Phantom proc monitor ENABLED".
        var seen: String? = null
        val first = PhantomProcessLimit.desktopPromptDue(PhantomProcessStatus.ENABLED, seen)
        seen = PhantomProcessLimit.desktopPromptSeen(PhantomProcessStatus.ENABLED, seen, first)
        assertTrue(first)
        assertFalse(PhantomProcessLimit.desktopPromptDue(PhantomProcessStatus.ENABLED, seen))
        assertEquals("ENABLED", PhantomProcessLimit.desktopPromptSeen(PhantomProcessStatus.ENABLED, seen, false))
    }

    @Test
    fun notSetPromptsToo() {
        // a player log (Galaxy A16, Android 16): "Phantom proc monitor not set".
        assertTrue(PhantomProcessLimit.desktopPromptDue(PhantomProcessStatus.UNSET, null))
        assertTrue(PhantomProcessLimit.desktopPromptDue(PhantomProcessStatus.UNREADABLE, null))
    }

    @Test
    fun aStateChangeAsksAgain() {
        assertTrue(PhantomProcessLimit.desktopPromptDue(PhantomProcessStatus.UNSET, "ENABLED"))
        // Turned off: the record is cleared, so turning it on later asks again.
        assertNull(PhantomProcessLimit.desktopPromptSeen(PhantomProcessStatus.DISABLED, "ENABLED", false))
        assertTrue(PhantomProcessLimit.desktopPromptDue(PhantomProcessStatus.ENABLED,
            PhantomProcessLimit.desktopPromptSeen(PhantomProcessStatus.DISABLED, "ENABLED", false)))
    }

    @Test
    fun promptStatesAreExactlyTheOnesSteamIsGatedOn() {
        for (status in all) assertEquals(status.name, PhantomProcessLimit.blocksSteam(status),
            PhantomProcessLimit.desktopPromptDue(status, null))
    }
}
