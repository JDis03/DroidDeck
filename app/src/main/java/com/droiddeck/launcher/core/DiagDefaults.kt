package com.droiddeck.launcher.core

import android.content.Context

/**
 * DIAG-EVERYTHING: every build records everything a player could be
 * asked for, with nothing to turn on. SENDLOGS-ONCE A0: no build flag decides it any more (a test-build constant used to, and a release would have flipped it off), so the
 * defaults below are the same on test lines and releases (ReleaseDiagDefaultsTest). At run time `DD_DIAG_ALL=0` in the device switch file (droiddeck-env) turns the whole set off for a
 * logging-cost A/B, `DD_DIAG_ALL=1` on; read once at each session start ([refresh]) and logged as "diag all: on|off (source)". The app
 * passes the result to the guest as DD_DIAG_ALL=1/0 (droiddeck-game-env: the wider Wine set, Proton crash reports, the launch header);
 * the app's own recorders (game screenshots, hang snapshots, the extra clocks fields and device.txt lines) read [on].
 * Nothing it turns on works per frame.
 */
object DiagDefaults {
    /** On unless droiddeck-env says DD_DIAG_ALL=0 (a logging-cost A/B); the same on every build. */
    private const val DEFAULT_ON = true

    /** Session folders kept (newest first): enough history that the next Send logs still has the run that failed. */
    const val KEEP_SESSIONS = 6

    @Volatile var on: Boolean = DEFAULT_ON
        private set
    @Volatile var source: String = "build default"
        private set

    /** (on, source) from the switch file's lines: the last DD_DIAG_ALL= wins; none or an unknown value: the build's default. */
    fun decide(envLines: List<String>): Pair<Boolean, String> {
        val v = envLines.map { it.trim() }.lastOrNull { it.startsWith("DD_DIAG_ALL=") }?.substringAfter('=')?.trim()?.lowercase()
        return when (v) {
            "0", "off", "false", "no" -> false to "droiddeck-env DD_DIAG_ALL=$v"
            "1", "on", "true", "yes" -> true to "droiddeck-env DD_DIAG_ALL=$v"
            else -> DEFAULT_ON to "build default"
        }
    }

    /** At session start: reads the switch file, sets [on]/[source], returns the log line. */
    fun refresh(context: Context): String {
        val lines = runCatching {
            com.droiddeck.launcher.session.SessionService.envSwitchFile(context)?.takeIf { it.isFile }?.readLines()
        }.getOrNull().orEmpty()
        set(decide(lines))
        return line()
    }

    internal fun set(value: Pair<Boolean, String>) {
        on = value.first
        source = value.second
    }

    fun line(): String = "diag all: ${if (on) "on" else "off"} ($source)"
}
