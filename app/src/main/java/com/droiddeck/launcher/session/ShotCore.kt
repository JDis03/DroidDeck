package com.droiddeck.launcher.session

/**
 * What [ShotCore] needs from the device. [DiagShots] implements it with PixelCopy, files and the guest agent; the tests with a fake
 * screen, so the decisions (which copy is taken, which picture is stored) run on the host.
 */
internal interface ShotIo {
    /** The Diagnostics switch. */
    fun enabled(): Boolean
    /** The session's surface is valid, the session is not suspended and not paused. */
    fun shown(): Boolean
    /** A Steam game process runs, read now. */
    fun gameRunning(): Boolean
    /** Copies the session surface into the SPARE picture; the held picture is untouched. */
    fun copy(): Boolean
    /** The spare picture becomes the held one. */
    fun keep()
    /** Writes the held picture as shots/<kind>-HHmmss.jpg (periodic ones pruned to the newest KEEP). */
    fun write(kind: String): Boolean
    /** The running game's Steam AppId (reaper 'AppId=' / SteamAppId), or null when it cannot be read. */
    fun gameAppId(): Long?
    /** gamescope's focus as the guest agent last wrote it (focus.json, rewritten on every change); null = no report. */
    fun focus(): ShotFocus?
    /** gamescope's focus asked from the guest agent now (answered after the request); null = no answer. */
    fun focusNow(): ShotFocus?
    /** The game's picture is on a display layer the screen copy cannot see (HDR / zero-copy sessions keep the session surface black);
     *  a copy now would be black. */
    fun displayLayer(): Boolean = false
    /** A copy was thrown away or not taken: one line saying why (the caller already dropped repeats). */
    fun skipped(kind: String, why: String)
    /** A session event (SessionEvents.record). */
    fun note(event: String, fields: Map<String, Any?>) {}
}

/**
 * gamescope's focus as the guest agent reports it (focus.json / a {"kind":"focus"} answer): [seq] counts the agent's rewrites (0 for a
 * direct answer), [app] = GAMESCOPE_FOCUSED_APP, [window] = GAMESCOPE_FOCUSED_WINDOW, [overlay] = Steam's overlay window drawn (menu,
 * quick access, toast, keyboard), [keyboard] = Steam's on-screen keyboard (keyboard.json).
 */
internal data class ShotFocus(
    val seq: Int, val app: Long?, val window: Long?, val overlay: Boolean, val keyboard: Boolean,
    /** The focused window's title (_NET_WM_NAME, else WM_NAME) and size as the guest agent read them; null / 0 = not reported. */
    val title: String? = null, val width: Int = 0, val height: Int = 0,
)

/**
 * The game-screenshot decisions of [DiagShots] (DIAG-EVERYTHING R3, HL-OPENGL-2, row 272, SHOT-FIX), off the Android classes.
 * [look] runs every [DiagShots.HANG_TICK_MS] on DiagShots' own thread, [stop] once when the session stops, [snapForSend] for Send logs.
 *
 * Game window only (a player log exit-111243 = Steam's library, a player log = Steam's overlay menu, a player log = Steam's launch splash):
 * the surface is gamescope's whole output, and neither "a game process runs" nor "frames moved" says what it shows. So a copy is KEPT
 * only when gamescope itself says the game is what is drawn, both before the copy (focus.json) and after it (asked again, answered
 * after the frame was read): the focused app is the running game (never Steam 769, never none), the same focused window, no Steam
 * overlay or keyboard drawn, no focus/overlay change written in between (same seq), and the game's process alive before and after.
 * Anything else, including no answer, throws the copy away (it only ever went to the spare bitmap) with one 'skipped' line. The held
 * picture, and so every exit picture, is therefore always the last copy that passed.
 *
 * Focus copies (a player log, KOTOR 2: the first shot skipped behind Steam's splash, the game then focused for 20 s with its window
 * still, so no periodic copy - they need frames that move - and the game exited after the focus went back to Steam: no exit picture):
 * once each time the game's window gets the focus (a new focus seq), its first frame [ShotClock] at least FIRST_SHOT_MS old, one copy
 * is taken whether frames move or not. Kept like any other, it is the held picture the exit writes. At the game's exit one
 * 'diag.game_window' event says the game window's title and size at the last kept copy, how long before, and whether the game had
 * lost the focus before it exited.
 */
internal class ShotCore(private val io: ShotIo, private val clock: ShotClock = ShotClock()) {
    var gameRunning = false
        private set
    private var gameCheckedAt = 0L
    private var framesBefore: Int? = null
    private var held = false
    private var heldWritten = false
    private var lastSkip: String? = null
    private var focusSeqTried: Int? = null
    private var lastWindow: ShotFocus? = null
    private var lastWindowAt = 0L
    private var now = 0L

    fun look(now: Long, frames: Int?) {
        this.now = now
        // the game process every 10 s: one cmdline read once it is known, a /proc walk only while none is (test30)
        if (now - gameCheckedAt >= 10_000L) {
            gameRunning = runCatching { io.gameRunning() }.getOrDefault(false)
            gameCheckedAt = now
        }
        // the game is gone: never a fresh copy (it would be Steam's library: avatar, clock, battery; a player log)
        if (clock.hadGame() && !gameRunning) exitShot(freshAllowed = false)
        val moved = frames != null && framesBefore != null && frames != framesBefore
        val shootable = DiagShots.shouldShoot(io.enabled(), gameRunning, frames, framesBefore, suspended = !io.shown(), surfaceValid = true)
        when (clock.tick(now, gameRunning, moved, shootable)) {
            ShotClock.Shot.NONE -> focusCopy(now)
            ShotClock.Shot.HOLD -> if (!copy("shot")) clock.failed()
            ShotClock.Shot.WRITE -> if (copy("shot")) write("shot") else clock.failed()
        }
        framesBefore = frames
    }

    /** Once per focus seq with the game's window focused (see the class comment): a copy held, frames moving or not. */
    private fun focusCopy(now: Long) {
        if (!gameRunning || !clock.ready(now) || !io.enabled() || !io.shown()) return
        val f = runCatching { io.focus() }.getOrNull() ?: return
        if (f.seq == focusSeqTried || notTheGame(f, runCatching { io.gameAppId() }.getOrNull()) != null) return
        focusSeqTried = f.seq
        copy("focus")
    }

    fun stop(frames: Int?) {
        if (!clock.hadGame()) return
        // the session stops: a fresh copy only while the game still runs and draws (checked now, not the 10 s old answer)
        val running = runCatching { io.gameRunning() }.getOrDefault(false)
        val moved = frames != null && framesBefore != null && frames != framesBefore
        exitShot(DiagShots.exitFresh(running, moved, io.shown()))
    }

    fun snapForSend(): Boolean {
        if (!io.enabled() || !io.shown() || !gameRunning) return false
        return copy("send") && write("send")
    }

    /** A copy that becomes the held picture only when it is shown to be the game's window (see the class comment). */
    private fun copy(kind: String): Boolean {
        val why = verifiedCopy()
        if (why == null) {
            io.keep()
            held = true
            heldWritten = false
            lastSkip = null
            lastWindow = verified
            lastWindowAt = now
            verified?.let { focusSeqTried = it.seq } // a copy of this focus is held: no focus copy for it
            return true
        }
        if (why != lastSkip) io.skipped(kind, why)
        lastSkip = why
        return false
    }

    /** The focus report of the last copy that passed (its window's title and size). */
    private var verified: ShotFocus? = null

    /** null = the spare copy shows the game; else why it was not taken or is thrown away. */
    private fun verifiedCopy(): String? {
        if (!runCatching { io.gameRunning() }.getOrDefault(false)) return "the game's process is gone"
        val app = runCatching { io.gameAppId() }.getOrNull()
        val before = runCatching { io.focus() }.getOrNull() ?: return "no focus report from the guest agent"
        notTheGame(before, app)?.let { return it }
        if (runCatching { io.displayLayer() }.getOrDefault(false))
            return "the game is on the display layer (HDR / zero-copy): the screen copy would be black, not taken"
        if (!io.copy()) return "the copy failed"
        val after = runCatching { io.focusNow() }.getOrNull() ?: return "the guest agent did not answer after the copy"
        notTheGame(after.copy(keyboard = after.keyboard || before.keyboard), app)?.let { return "$it (after the copy)" }
        if (after.window != before.window) return "the focused window changed during the copy"
        if (!runCatching { io.gameRunning() }.getOrDefault(false)) return "the game's process ended during the copy"
        val last = runCatching { io.focus() }.getOrNull() ?: return "no focus report from the guest agent after the copy"
        if (last.seq != before.seq || notTheGame(last, app) != null) return "the focus or Steam's overlay changed during the copy"
        verified = if (before.title != null || before.width > 0) before else after.takeIf { it.title != null || it.width > 0 } ?: before
        return null
    }

    private fun write(kind: String): Boolean {
        if (!held) return false
        if (!io.write(kind)) return false
        heldWritten = true
        return true
    }

    /**
     * The game is gone or the session stops: a fresh picture only when [freshAllowed] (the game still runs and draws, see
     * [DiagShots.exitFresh]), else the held game picture only if it was never saved. Never a fresh copy after the game is gone.
     */
    private fun exitShot(freshAllowed: Boolean) {
        if (!io.enabled()) return
        val fresh = freshAllowed && copy("exit")
        if (DiagShots.exitSource(fresh, held, heldWritten) != DiagShots.ExitSource.NONE) write("exit")
        val w = lastWindow ?: return
        lastWindow = null
        val app = runCatching { io.gameAppId() }.getOrNull() ?: w.app
        val focusNow = runCatching { io.focus() }.getOrNull()
        io.note("diag.game_window", mapOf(
            "app" to app, "title" to w.title, "width" to w.width, "height" to w.height,
            "seconds_before_exit" to ((now - lastWindowAt) / 1000).toInt(),
            "focus_lost_before_exit" to (focusNow == null || notTheGame(focusNow, app) != null),
        ))
    }
}

/** null when [f] says the game's own window is what gamescope draws; else what is drawn instead. [app] null: any app but Steam's. */
internal fun notTheGame(f: ShotFocus, app: Long?): String? = when {
    f.app == null || f.app == 0L -> "gamescope reports no focused app"
    f.app == com.droiddeck.launcher.gpu.FrameGen.STEAM_CLIENT_APP -> "Steam has the focus, not the game"
    app != null && f.app != app -> "app ${f.app} has the focus, not the game ($app)"
    f.overlay -> "Steam's overlay is drawn over the game"
    f.keyboard -> "Steam's keyboard is drawn over the game"
    else -> null
}
