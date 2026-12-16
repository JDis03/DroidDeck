package com.droiddeck.launcher.session

import java.io.File

/**
 * OUTLASTFIX B: a game whose Easy Anti-Cheat launcher still starts on an ARM64 Proton (the offline-only switch off, or the game
 * not skippable) stops at the launcher's own error box, and nothing told the player why. droiddeck-game-env prints [LINE] in
 * session.log before that launch's header and writes [MARKER] into the session folder; the session screen shows a notice once
 * per launch (the marker's time) and the end screen a hint when the session's last launch was such a one.
 */
object AntiCheatNotice {
    const val LINE = "droiddeck-game-env: Easy Anti-Cheat cannot run on this ARM64 Proton"
    const val MARKER = "eac-arm.notice"
    private const val HEADER = "droiddeck-game-env: launch header: "

    /** Whether the last launch in [lines] (each launch ends its game-env lines with a launch header) carried [LINE]. */
    fun lastLaunchCannotRun(lines: Sequence<String>): Boolean {
        var pending = false
        var last = false
        for (line in lines) {
            if (line.contains(LINE)) pending = true
            if (line.contains(HEADER)) {
                last = pending
                pending = false
            }
        }
        return last || pending
    }

    /** wayland.log: a window took the title of the Easy Anti-Cheat launcher's error box (compositor.c 'renamed A -> B'). The
     *  box shows whether the launcher came from game-env's launch or from the game relaunching it inside Wine (The Outlast
     *  Trials: its exe started without EAC, then started start_protected_game.exe itself), so this covers both. */
    const val BOX_TITLE = "-> \"Easy Anti-Cheat Launch Error\""
    /** A box within this long after a notice belongs to the same launch (game-env's marker comes first, the box ~10 s later). */
    private const val SAME_LAUNCH_MS = 30_000L

    fun isBoxTitle(line: String): Boolean = line.contains(" renamed ") && line.contains(BOX_TITLE)

    /** Whether the end screen gets the eac_arm hint: game-env's line on the session's last launch, or the box as the session's
     *  last game window in wayland.log ([boxWasLastGameWindow]): a game played after the box ends without this text. */
    fun endHintDue(sessionLog: Sequence<String>, waylandLog: Sequence<String>): Boolean =
        lastLaunchCannotRun(sessionLog) || boxWasLastGameWindow(waylandLog)

    private val OPENED = Regex(""" window\s+opened "(.*)" \([^()]*\) """)
    private val RENAMED = Regex(""" window\s+renamed "(.*)" \([^()]*\) -> "(.*)" \([^()]*\)\s*$""")
    private const val BOX = "Easy Anti-Cheat Launch Error"

    /** The box's title came last among the titles gamescope's window took, not counting its home titles: the title it opened
     *  with and the one it had just before the box (Steam's Big Picture, in the client's language) and "gamescope". Any other
     *  title after the box is another game's window (Resident Evil Village, Ubisoft Connect, a setup box...). */
    fun boxWasLastGameWindow(waylandLog: Sequence<String>): Boolean {
        val home = mutableSetOf("gamescope")
        var last = false
        for (line in waylandLog) {
            OPENED.find(line)?.let { home += it.groupValues[1] }
            val m = RENAMED.find(line) ?: continue
            val to = m.groupValues[2]
            if (to == BOX) {
                home += m.groupValues[1]
                last = true
            } else if (to !in home) {
                last = false
            }
        }
        return last
    }

    /** The session screen's live check (every 2 s while a Steam session runs): true once per launch that needs the notice,
     *  from game-env's marker or from a new box title in wayland.log (read on from where the last poll stopped). */
    class Watch(val dir: File?, private val startedAtWall: Long) {
        private var markerSeen = 0L
        private var waylandRead = 0L
        private var shownAt = Long.MIN_VALUE / 2

        fun poll(nowMs: Long = System.currentTimeMillis()): Boolean {
            val marker = newLaunch(dir, markerSeen)?.let { stamp ->
                val first = markerSeen != 0L || stamp > startedAtWall
                markerSeen = stamp
                first
            } == true
            val box = newBoxTitles() > 0
            if (marker || (box && nowMs - shownAt >= SAME_LAUNCH_MS)) {
                shownAt = nowMs
                return true
            }
            return false
        }

        private fun newBoxTitles(): Int = runCatching {
            val log = File(dir ?: return 0, "wayland.log")
            val size = log.length()
            if (size < waylandRead) waylandRead = 0L
            if (size <= waylandRead) return 0
            val bytes = java.io.RandomAccessFile(log, "r").use { f ->
                f.seek(waylandRead)
                ByteArray(minOf(size - waylandRead, READ_MAX).toInt()).also { f.readFully(it) }
            }
            val end = bytes.lastIndexOf('\n'.code.toByte())
            if (end < 0) {
                if (bytes.size.toLong() >= READ_MAX) waylandRead += bytes.size
                return 0
            }
            waylandRead += end + 1
            String(bytes, 0, end + 1, Charsets.ISO_8859_1).lineSequence().count { isBoxTitle(it) }
        }.getOrDefault(0)
    }

    private const val READ_MAX = 256L * 1024

    /** The marker's time in [dir] when it is newer than [seen] (a launch not yet shown), else null. Never throws. */
    fun newLaunch(dir: File?, seen: Long): Long? = runCatching {
        val stamp = File(dir ?: return null, MARKER).lastModified()
        if (stamp > seen) stamp else null
    }.getOrNull()
}
