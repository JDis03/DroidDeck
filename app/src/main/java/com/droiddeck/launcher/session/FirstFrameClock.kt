package com.droiddeck.launcher.session

/**
 * FirstFrameWatch's clock: how long the Steam client has been starting without a frame on screen.
 * It starts when the loading screen first says "starting the Steam client", and starts again each time
 * [held] is true (Steam updating itself: FirstFrameWatchdog.clockHeld), so the 60 s limit counts the
 * client's own start and not its update. Plain numbers, so the timeline of a real log can be replayed in a test.
 */
internal class FirstFrameClock {
    private var steamAt = 0L

    /** Seconds since the client started or since [held] last ended; [HELD] while held; [NOT_STARTED] before it started. */
    fun advance(now: Long, starting: Boolean, held: Boolean): Int {
        if (held) {
            if (steamAt != 0L) steamAt = now
            return HELD
        }
        if (steamAt == 0L) {
            if (!starting) return NOT_STARTED
            steamAt = now
        }
        return ((now - steamAt) / 1000).toInt()
    }

    companion object {
        const val NOT_STARTED = -1
        const val HELD = -2
    }
}
