package com.droiddeck.launcher.session

/**
 * The return-after-game watch's decisions (SessionService.watchGameExit), fed every poll with whether a Steam game process runs
 * ([SteamGameProcess.matches]: Steam's install-script evaluator and service helper are not the game, F9): [Action.STARTED] the first
 * time one runs, [Action.CLOSED] once it has been gone for [graceMs] after that (launchers that restart the game), [Action.GAVE_UP]
 * when none ran within [startTimeoutMs] of the first poll (an install, an update or a failed launch: the session is left be).
 */
class GameExitWatch(private val startTimeoutMs: Long, private val graceMs: Long) {
    enum class Action { NONE, STARTED, CLOSED, GAVE_UP }

    private var startBy = -1L
    private var seen = false
    private var goneSince = -1L

    fun feed(now: Long, running: Boolean): Action {
        if (startBy < 0) startBy = now + startTimeoutMs
        if (running) {
            goneSince = -1L
            if (seen) return Action.NONE
            seen = true
            return Action.STARTED
        }
        if (!seen) return if (now > startBy) Action.GAVE_UP else Action.NONE
        if (goneSince < 0) { goneSince = now; return Action.NONE }
        return if (now - goneSince >= graceMs) Action.CLOSED else Action.NONE
    }
}
