package com.droiddeck.launcher.input

import com.droiddeck.launcher.input.KeyboardPolicy.Action
import org.junit.Assert.assertEquals
import org.junit.Test

/** When a focused text field opens (or closes) a keyboard, and which one (android-free). Defaults = today's behaviour. */
class KeyboardPolicyTest {
    private fun desktop(auto: Boolean = true, pc: Boolean = false, focused: Boolean = true, tapped: Boolean = true, resumed: Boolean = true,
                        pcOpen: Boolean = false, noHardware: Boolean = true, androidShown: Boolean = false, pcByField: Boolean = false) =
        KeyboardPolicy.desktopField(auto, pc, focused, tapped, resumed, pcOpen, noHardware, androidShown, pcByField)

    @Test fun todaysBehaviourStaysTheDefault() {
        assertEquals(Action.SHOW_ANDROID, desktop())
        assertEquals(Action.HIDE_ANDROID, desktop(focused = false, androidShown = true))
        assertEquals(Action.NONE, desktop(focused = false, androidShown = false))
    }

    @Test fun todaysGuardsStillApply() {
        assertEquals(Action.NONE, desktop(tapped = false))
        assertEquals(Action.NONE, desktop(resumed = false))
        assertEquals(Action.NONE, desktop(pcOpen = true))
        assertEquals(Action.NONE, desktop(noHardware = false))
    }

    @Test fun autoPopupOffNeverOpensAKeyboardButStillClosesOne() {
        assertEquals(Action.NONE, desktop(auto = false))
        assertEquals(Action.NONE, desktop(auto = false, pc = true))
        assertEquals(Action.HIDE_ANDROID, desktop(auto = false, focused = false, androidShown = true))
    }

    @Test fun pcDefaultOpensThePcKeyboardAndClosesItOnlyIfTheFieldOpenedIt() {
        assertEquals(Action.SHOW_PC, desktop(pc = true))
        assertEquals(Action.CLOSE_PC, desktop(pc = true, focused = false, pcOpen = true, pcByField = true))
        assertEquals(Action.NONE, desktop(pc = true, focused = false, pcOpen = true, pcByField = false))
        assertEquals(Action.NONE, desktop(pc = true, pcOpen = true))
    }

    @Test fun aGuestKeyboardRequestFollowsTheSameTwoSettings() {
        assertEquals(KeyboardPolicy.Request.ANDROID, KeyboardPolicy.guestRequest(auto = true, pc = false))
        assertEquals(KeyboardPolicy.Request.PC, KeyboardPolicy.guestRequest(auto = true, pc = true))
        assertEquals(KeyboardPolicy.Request.IGNORE, KeyboardPolicy.guestRequest(auto = false, pc = false))
        assertEquals(KeyboardPolicy.Request.IGNORE, KeyboardPolicy.guestRequest(auto = false, pc = true))
    }

    @Test fun theKeyboardButtonOpensTheDefaultKind() {
        assertEquals(true, KeyboardPolicy.buttonOpensPc("pc"))
        assertEquals(false, KeyboardPolicy.buttonOpensPc("android"))
        assertEquals(false, KeyboardPolicy.buttonOpensPc("anything else"))
    }
}
