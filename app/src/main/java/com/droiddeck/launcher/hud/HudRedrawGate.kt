package com.droiddeck.launcher.hud

/**
 * Decides when the HUD's refresh loop redraws. Every HUD redraw is a frame of the app's own UI on the GPU; while the
 * game's GPU work is stalled such a frame cannot finish, and the frames queued behind it end up blocking the app's main
 * thread (Android then kills the session when an input event waits 5 s). So the loop redraws only when the game
 * delivered new frames since the last redraw, plus one more redraw after the frames stop (the last values before the
 * stop), and never again on the timer alone until new frames come. The values then wait like an overlay that draws
 * on every present (MangoHud): with no present there is nothing new to show.
 */
internal class HudRedrawGate {
    private var seenFrames = Long.MIN_VALUE
    private var stoppedShown = false

    /** [frameCount] = the game frames counted so far ([FrameStats.count]); true = redraw now. */
    fun next(frameCount: Long): Boolean {
        if (frameCount != seenFrames) {
            seenFrames = frameCount
            stoppedShown = false
            return true
        }
        if (stoppedShown) return false
        stoppedShown = true
        return true
    }
}
