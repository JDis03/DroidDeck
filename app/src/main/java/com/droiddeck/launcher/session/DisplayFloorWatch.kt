package com.droiddeck.launcher.session

import android.util.Log
import java.io.File

/**
 * Applies and learns [DisplayModeFloor] while a session runs: once a second (every 250 ms while a floor is kept and no game runs) the Steam game process ([SteamGameProcess.Tracker]: one
 * cmdline read while a game is known, a walk of the app's own /proc only while none is) is looked at. A game with a learned floor sets
 * [SessionState.displayFloor] and [onChange] resizes the output before Proton has started Wine (Proton's start takes seconds); when the
 * game is gone its logs are read for a refusal ([DisplayModeFloor.learn], so a second start in the same session already gets the
 * floor) and the floor is taken off again. [stop] reads the last game's logs once more. Players with no refusal: nothing changes.
 */
class DisplayFloorWatch(
    private val store: File,
    private val guest: File?,
    private val panel: () -> Pair<Int, Int>,
    private val onChange: () -> Unit,
) {
    @Volatile private var running = false
    private var thread: Thread? = null
    private var app: String? = null
    private var since = 0L
    private var output: Pair<Int, Int>? = null

    fun start() {
        if (running) return
        running = true
        thread = Thread({ loop() }, "display-floor-watch").apply { isDaemon = true; start() }
    }

    fun stop() {
        running = false
        thread?.interrupt()
        thread = null
    }

    private fun loop() {
        val tracker = SteamGameProcess.Tracker()
        runCatching { DisplayModeFloor.mirror(store, guest) }.onFailure { Log.w(TAG, "display floor copy", it) }
        try {
            while (running) {
                runCatching { poll(tracker) }.onFailure { Log.w(TAG, "display floor watch", it) }
                try { Thread.sleep(pollMs(store.length() > 0, app != null)) } catch (e: InterruptedException) { break }
            }
        } finally {
            app?.let { ended(it) }
        }
    }

    private fun poll(tracker: SteamGameProcess.Tracker) {
        val now = if (tracker.running()) tracker.appId()?.toString() else null
        if (now == app) {
            if (now != null) output = SessionState.outputSize
            return
        }
        app?.let { ended(it) }
        app = now
        if (now == null) return
        since = System.currentTimeMillis()
        val floor = outputFloor(store, now)
        if (floor != SessionState.displayFloor) {
            SessionState.displayFloor = floor
            if (floor != null) Log.i(TAG, "display floor: app $now was refused ${floor.first}x${floor.second} on a smaller screen before; " +
                "output ${SessionState.outputSize.first}x${SessionState.outputSize.second} -> " +
                DisplayModeFloor.lift(SessionState.outputSize, floor).let { "${it.first}x${it.second}" } + " while it runs")
            onChange()
        }
        output = SessionState.outputSize
    }

    private fun ended(gone: String) {
        val dir = SessionState.logDirectory
        val screen = output ?: SessionState.outputSize
        if (dir != null) DisplayModeFloor.learn(store, dir, gone, screen, panel(), since, guest)?.let { Log.i(TAG, "display floor: " + DisplayModeFloor.note(it)) }
        app = null
        output = null
        if (SessionState.displayFloor != null) {
            SessionState.displayFloor = null
            Log.i(TAG, "display floor: app $gone ended; output back to the Resolution setting")
            onChange()
        }
    }

    companion object {
        private const val TAG = "DisplayFloorWatch"
        private const val POLL_MS = 1_000L

        /** Once a second, as before: the watch only learns at game end (no output lift to land before Wine starts). */
        @Suppress("UNUSED_PARAMETER")
        fun pollMs(floors: Boolean, game: Boolean): Long = POLL_MS

        /** The output floor the app applies while [app] runs (SessionState.displayFloor; the session start uses it too): none. The
         *  guest launcher asks gamescope to give the game's own Xwayland server the floor (steam-compatibility dd_display_floor; S10+
         *  11-18: the game drew without any output change), and an output lift only resized Steam's own screen during the game. */
        @Suppress("UNUSED_PARAMETER")
        fun outputFloor(store: File, app: String?): Pair<Int, Int>? = null
    }
}
