package com.droiddeck.launcher.input

/**
 * Which keyboard a focused text field opens, and when. The two settings (automatic pop-up on/off, default keyboard Android/PC)
 * only decide here; their defaults (on, Android) are the behaviour from before they existed. No Android types.
 */
object KeyboardPolicy {
    enum class Action { NONE, SHOW_ANDROID, SHOW_PC, HIDE_ANDROID, CLOSE_PC }
    enum class Request { IGNORE, ANDROID, PC }

    /**
     * A desktop text field gained or lost focus. [noHardware] = no hardware keyboard is attached (a typing keyboard on screen is needed),
     * [pcByField] = the PC keyboard that is open was opened by an earlier field focus (only that one closes on blur).
     */
    fun desktopField(auto: Boolean, pc: Boolean, focused: Boolean, tapped: Boolean, resumed: Boolean, pcOpen: Boolean,
                     noHardware: Boolean, androidShown: Boolean, pcByField: Boolean): Action {
        if (focused) {
            if (!auto || !tapped || !resumed || pcOpen || !noHardware) return Action.NONE
            return if (pc) Action.SHOW_PC else Action.SHOW_ANDROID
        }
        return when {
            pcOpen && pcByField -> Action.CLOSE_PC
            androidShown -> Action.HIDE_ANDROID
            else -> Action.NONE
        }
    }

    /** The guest (Steam) asked for a keyboard for a text field. */
    fun guestRequest(auto: Boolean, pc: Boolean): Request = when {
        !auto -> Request.IGNORE
        pc -> Request.PC
        else -> Request.ANDROID
    }

    /** What the plain keyboard buttons open: the PC keyboard when the default is "pc". */
    fun buttonOpensPc(type: String?): Boolean = type == "pc"
}
