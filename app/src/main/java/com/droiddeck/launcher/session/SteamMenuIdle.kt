package com.droiddeck.launcher.session

import kotlin.math.abs

/**
 * Frame limit for the Steam client while nobody is using it (off by default until a device A/B; hidden pref
 * steamMenuIdleCap=true or the line DD_STEAM_MENU_IDLE_CAP=1 in droiddeck-env).
 *
 * Big Picture draws only when something moves, so a menu left alone sits near 1 fps. What does cost is the menu
 * animating on its own (start-up and loading animations, spinners, trailer previews): Steam then draws at the
 * panel's rate (~100 fps on a 120 Hz tablet) through the web helper, the bridge, gamescope and the
 * compositor. With the Steam client (not a game) focused and no touch, key or stick input for [IDLE_MS], the
 * compositor releases buffers at [FPS], which paces Steam's drawing; the first input lifts the limit again.
 * It never applies while a game has focus, and it only ever lowers a limit that is above [FPS].
 */
object SteamMenuIdle {
    const val FPS = 60
    const val IDLE_MS = 2000L

    /** Stick or trigger travel (0..1) that counts as input; a resting stick's noise is below it. */
    const val STICK_DEADZONE = 0.2f

    /** Whether the limit applies now. [lastInputMs] and [nowMs] are on the same clock (uptime). */
    fun capped(enabled: Boolean, steamClientFocused: Boolean, nowMs: Long, lastInputMs: Long): Boolean =
        enabled && steamClientFocused && nowMs - lastInputMs >= IDLE_MS

    /** A joystick motion event counts as input when one of its axes is out of the dead zone. */
    fun stickActive(vararg axes: Float): Boolean = axes.any { abs(it) >= STICK_DEADZONE }
}
