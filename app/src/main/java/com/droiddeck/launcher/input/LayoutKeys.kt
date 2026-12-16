package com.droiddeck.launcher.input

/**
 * Turns one key event into evdev presses while a non-US guest layout is on. The guest layout (the keymap file the compositor
 * sent) turns an evdev position into a character, so nothing here may map characters twice:
 *  - a real keyboard is sent by its scan code (the key position, like on a PC);
 *  - the soft keyboard commits characters, which go through the layout's own char table to the key (+ Shift/AltGr) that makes them.
 * No Android types, so it runs as a plain JVM test.
 */
object LayoutKeys {
    data class Press(val evdev: Int, val down: Boolean)

    private const val KEY_LEFTSHIFT = 42
    private const val KEY_RIGHTALT = 100

    /**
     * [virtual] = the event came from the soft keyboard or another software source (no physical key); [ch] its character (0 none);
     * [keyEvdev] the old Android-keycode -> evdev mapping (-1 none); [shiftKey] it is a Shift key event.
     * Null = not handled (nothing to send).
     */
    fun translate(table: Map<Int, KeyLayouts.Key>, virtual: Boolean, scanCode: Int, ch: Int, keyEvdev: Int, shiftKey: Boolean, down: Boolean): List<Press>? {
        if (!virtual) {
            val code = if (scanCode > 0) scanCode else keyEvdev
            return if (code > 0) listOf(Press(code, down)) else null
        }
        if (shiftKey) return emptyList()
        if (ch >= 32 && ch != 127) {
            val key = table[ch] ?: return null
            val mods = ArrayList<Int>(2)
            if (key.level and 1 != 0) mods.add(KEY_LEFTSHIFT)
            if (key.level and 2 != 0) mods.add(KEY_RIGHTALT)
            return if (down) mods.map { Press(it, true) } + Press(key.evdev, true)
            else listOf(Press(key.evdev, false)) + mods.asReversed().map { Press(it, false) }
        }
        return if (keyEvdev > 0) listOf(Press(keyEvdev, down)) else null
    }
}
