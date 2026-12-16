package com.droiddeck.launcher.stores

/**
 * One line per store sign-in attempt in the stores log, which Send logs carries (a player's a player log: two sessions, no game, and
 * nothing saying whether the Epic sign-in had worked; the web sign-in told only logcat about a failure and nothing about a
 * success or a window closed). Reasons are short categories ("code exchange failed (invalid_grant)", "http 403"); anything
 * that does not look like one (an address, a long text) is written as "unreadable", never as it came.
 */
internal object SignInLog {
    private val CATEGORY = Regex("^[A-Za-z0-9 _.:()/,+-]{1,80}$")

    fun reason(raw: String?): String {
        val r = raw?.trim().orEmpty()
        return when {
            r.isEmpty() -> "no reason given"
            CATEGORY.matches(r) -> r
            else -> "unreadable"
        }
    }

    fun write(line: String, warn: Boolean) = StoresState.logLine(line, warn)
}

/** One attempt (one sign-in window): its result is written once; closing the window after a result adds nothing. */
internal class SignInAttempt(private val label: String, private val sink: (String, Boolean) -> Unit = SignInLog::write) {
    private var signedIn = false
    private var startFailed = false
    private var closedSaid = false

    @Synchronized fun signedIn() {
        signedIn = true
        sink("$label: signed in", false)
    }

    @Synchronized fun failed(reason: String?) = sink("$label: sign-in failed: ${SignInLog.reason(reason)}", true)

    @Synchronized fun pageError(reason: String?) = sink("$label: sign-in page error: ${SignInLog.reason(reason)}", true)

    @Synchronized fun couldNotStart(reason: String?) {
        startFailed = true
        sink("$label: sign-in could not start: ${SignInLog.reason(reason)}", true)
    }

    @Synchronized fun closed() {
        if (signedIn || startFailed || closedSaid) return
        closedSaid = true
        sink("$label: sign-in closed before it finished", false)
    }
}
