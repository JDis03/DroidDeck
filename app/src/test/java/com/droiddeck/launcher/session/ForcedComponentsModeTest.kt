package com.droiddeck.launcher.session

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * The automatic DXVK and forced component rules run at the start of every session that can launch a Proton game.
 * A player log (Xclipse 530, Silksong): the game was started straight from its tile ('mode=run'), the rule
 * ran only in Steam and desktop sessions (SessionService 'if (steamHere)'), and the launch loaded DroidDeck-Proton
 * 11-11.10's own DXVK 3.1.1, which refused the GPU ('Skipping: Device does not support 256 of push data').
 */
class ForcedComponentsModeTest {
    @Test fun aGameStartedStraightFromItsTileGetsTheRules() {
        assertTrue(SessionService.forcedComponentsHere(SessionService.MODE_RUN))
    }

    @Test fun steamAndDesktopSessionsStillGetThem() {
        assertTrue(SessionService.forcedComponentsHere(SessionService.MODE_STEAM))
        assertTrue(SessionService.forcedComponentsHere(SessionService.MODE_DESKTOP))
    }

    @Test fun anUnknownModeDoesNot() {
        assertEquals(false, SessionService.forcedComponentsHere("unknown"))
    }
}
