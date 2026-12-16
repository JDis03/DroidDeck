package com.droiddeck.launcher.session

/**
 * The player's Stop asks the running game to close the normal way first, then stops the session as before.
 *
 * Game close (a G720 tablet, Overwatch 2): changed settings were kept only when the game closed itself (in-game Exit: ~15 s);
 * droiddeckctl quit and the session Stop killed it within ~3 s and the changes were gone. A game that saves its
 * settings or progress on its own exit loses them the same way. So Stop first has the guest agent send the game's
 * windows the window manager's close (WM_DELETE_WINDOW; Wine turns it into WM_CLOSE, as Alt+F4) and waits up to
 * [DEFAULT_WAIT_S] (DD_GAME_CLOSE_WAIT in droiddeck-env, 0 = off) for the game to exit. A second Stop stops at once.
 *
 * v2 (r7b, a G720 tablet): the wait runs only while the game is alive and closing. The app drives it in short steps
 * ([run]): the close request and every status step must be answered within [AGENT_ANSWER_MS] (no answer = the guest
 * is frozen, e.g. its proot tracer stopped: 47 s before), the game's windows are pinged again every
 * [STATUS_EVERY_MS] and [HANG_MS] without an answer means it stopped pumping: hung, stop at once.
 * Everything after (Steam's shutdown, the teardown, logs) is the same stop as before.
 */
internal object GameCloseStop {
    const val WAIT_ENV = "DD_GAME_CLOSE_WAIT"
    /** OW2 needed 19-25 s on a G720 tablet (r7b); slower phones need more. */
    const val DEFAULT_WAIT_S = 60
    const val MAX_WAIT_S = 120
    /** Each agent request (the close: its 3 s ping inside; a status step: its 2 s ping inside) is answered in this long. */
    const val AGENT_ANSWER_MS = 5_000L
    const val STATUS_EVERY_MS = 3_000L
    /** No ping answered for this long while closing: the game stopped pumping its messages. */
    const val HANG_MS = 10_000L

    /** The agent's answer to close-game with detach: "asked" (then waited for), or why not (no wait). */
    data class Asked(val result: String, val pids: List<Int>, val windows: List<Long>)
    /** A close-status step: whether the game runs, and whether it answered the ping (null: no window left to ask). */
    data class Status(val running: Boolean, val pumping: Boolean?)

    /** The guest agent; null = no answer within [answerMs]. */
    interface Guest {
        fun ask(waitSeconds: Int, answerMs: Long): Asked?
        fun status(asked: Asked, answerMs: Long): Status?
    }

    enum class Plan { ASK_GAME_TO_CLOSE, STOP_NOW }

    /** DD_GAME_CLOSE_WAIT from droiddeck-env's text (the last line naming it wins); [DEFAULT_WAIT_S] when unset or unreadable. */
    fun waitSeconds(envText: String?): Int {
        val value = envText?.lineSequence()
            ?.map { it.trim() }
            ?.filter { it.startsWith("$WAIT_ENV=") }
            ?.lastOrNull()
            ?.substringAfter('=')
            ?.trim()
            ?: return DEFAULT_WAIT_S
        val seconds = value.toDoubleOrNull()?.takeIf { it.isFinite() } ?: return DEFAULT_WAIT_S
        return seconds.coerceIn(0.0, MAX_WAIT_S.toDouble()).toInt()
    }

    /**
     * Whether this Stop asks the game first. Not when off, when no session runs, while it is still starting (the
     * loading screen's Cancel), while it is paused or pausing (its processes are stopped and cannot answer; the
     * stop resumes them as before), without the guest agent, or when a Steam session runs no game.
     */
    fun plan(
        waitSeconds: Int,
        running: Boolean,
        ready: Boolean,
        suspendedOrSuspending: Boolean,
        agentReady: Boolean,
        steamWithoutGame: Boolean,
    ): Plan = if (waitSeconds > 0 && running && ready && !suspendedOrSuspending && agentReady && !steamWithoutGame)
        Plan.ASK_GAME_TO_CLOSE else Plan.STOP_NOW

    /** What a session switch adds to its wait for the old session to end. */
    fun switchExtraMs(waitSeconds: Int): Long = if (waitSeconds > 0) waitSeconds * 1000L + AGENT_ANSWER_MS else 0L

    /**
     * The close, blocking (on a worker thread): asks, then checks every [STATUS_EVERY_MS] until the game exited
     * ("closed"), stopped pumping for [HANG_MS] ("hung"), the agent stopped answering ("no answer") or the wait
     * ended ("timeout"). An answer other than "asked" ends it at once with that answer. Every decision is logged.
     */
    fun run(guest: Guest, waitSeconds: Int, clock: () -> Long, sleep: (Long) -> Unit, log: (String) -> Unit): String {
        val start = clock()
        val asked = guest.ask(waitSeconds, AGENT_ANSWER_MS)
        if (asked == null) {
            log("game close: the guest agent did not answer the close request within $AGENT_ANSWER_MS ms (guest frozen?): stopping now")
            return "no answer"
        }
        if (asked.result != "asked") {
            log("game close: ${asked.result}: stopping now")
            return asked.result
        }
        log("game close: asked pids ${asked.pids} windows ${asked.windows}; waiting up to $waitSeconds s while it runs and pumps")
        val deadline = start + waitSeconds * 1000L
        var lastPump = clock()
        while (clock() < deadline) {
            sleep(STATUS_EVERY_MS)
            val status = guest.status(asked, AGENT_ANSWER_MS)
            if (status == null) {
                log("game close: the guest agent did not answer a status step within $AGENT_ANSWER_MS ms (guest frozen?): stopping now")
                return "no answer"
            }
            if (!status.running) {
                log("game close: the game exited after ${clock() - start} ms: closed")
                return "closed"
            }
            if (status.pumping != false) {
                lastPump = clock()
            } else if (clock() - lastPump >= HANG_MS) {
                log("game close: no answer to its ping for ${clock() - lastPump} ms: hung, stopping now")
                return "hung"
            }
        }
        log("game close: still running after $waitSeconds s: timeout, stopping now")
        return "timeout"
    }

    /** The agent's result ("closed", "timeout", "hung", "no-window", "no-close", "off"), or why there was none. */
    fun outcome(ok: Boolean?, result: String?, error: String?): String = when {
        ok == true && !result.isNullOrEmpty() -> result
        ok == false -> "agent error: ${error ?: "unknown"}"
        error != null -> "no answer: $error"
        else -> "no answer"
    }
}
