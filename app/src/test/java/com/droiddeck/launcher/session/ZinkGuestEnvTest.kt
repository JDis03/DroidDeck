package com.droiddeck.launcher.session

import org.junit.Assert.assertEquals
import org.junit.Test

/**
 * Firefox drew its own frames wrong on the bridge's desktop (text and rounded corners missing, picture
 * tiles black or cyan): on a Mali-G925 tablet (r49p1, Mesa 26.0.8) every run with Zink's
 * render-pass tracking was wrong (11 of 11) and every run without it right (3 of 3, and a whole
 * desktop session with it off). Zink turns the tracking on by itself for Arm's driver.
 */
class ZinkGuestEnvTest {
    @Test fun theBridgeDesktopTurnsZinksRenderPassTrackingOff() {
        assertEquals(listOf("ZINK_DESCRIPTORS=lazy", "ZINK_DEBUG=compact,norp"), ZinkGuestEnv.lines(lazy = true, desktop = true, bridge = true))
    }

    @Test fun withoutLazyDescriptorsTheDesktopStillGetsNorp() {
        assertEquals(listOf("ZINK_DEBUG=norp"), ZinkGuestEnv.lines(lazy = false, desktop = true, bridge = true))
    }

    @Test fun steamSessionsKeepWhatTheyHad() {
        assertEquals(listOf("ZINK_DESCRIPTORS=lazy", "ZINK_DEBUG=compact"), ZinkGuestEnv.lines(lazy = true, desktop = false, bridge = true))
        assertEquals(emptyList<String>(), ZinkGuestEnv.lines(lazy = false, desktop = false, bridge = true))
    }

    @Test fun aDesktopWithoutTheBridgeKeepsWhatItHad() {
        assertEquals(listOf("ZINK_DESCRIPTORS=lazy", "ZINK_DEBUG=compact"), ZinkGuestEnv.lines(lazy = true, desktop = true, bridge = false))
    }
}
