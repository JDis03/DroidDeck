package com.droiddeck.launcher.input

/** The touchscreen quick button: off remembers the current touch mode, on brings it back (Auto when nothing usable is remembered). */
object TouchToggle {
    const val OFF = "off"
    const val AUTO = "auto"

    /** [mode] is the touch mode to set now, [saved] what to remember for the way back. */
    data class Step(val mode: String, val saved: String)

    fun next(current: String, saved: String): Step =
        if (current != OFF) Step(OFF, current)
        else Step(if (saved.isNotEmpty() && saved != OFF) saved else AUTO, saved)
}
