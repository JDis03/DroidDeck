package com.droiddeck.launcher.session

import android.content.Context
import com.droiddeck.launcher.agent.AgentGuest
import com.droiddeck.launcher.wayland.CompositorHost
import com.droiddeck.launcher.wayland.WaylandCompositor
import org.json.JSONObject

/**
 * One line over a game that takes long to its first picture (T75 longboot): two players left Slay the Spire during its 60-73 s
 * Java start on black, while the screen showed only Steam's own launch picture and nothing from us. [feed] it every [TICK_MS]
 * with the game in front (gamescope's focused app, never the Steam client), the compositor's count of GPU frames and whether
 * frames reach the display layer: [AFTER_MS] with that game in front and the count not moved since it came = shown, until its
 * first frame. A game that drew once in the session never shows it again (a later loading screen or a paused, still picture is
 * not a start), and nothing shows while the counters cannot be read. Cost: one small file read and one counter read per tick.
 */
class GameStartCue(private val afterMs: Long = AFTER_MS) {
    private var game: Long? = null
    private var since = 0L
    private var base: Int? = null
    private val drew = HashSet<Long>()

    fun feed(now: Long, game: Long?, frames: Int?, layer: Boolean): Boolean {
        if (game == null) { this.game = null; base = null; return false }
        if (game != this.game) { this.game = game; since = now; base = frames }
        if (frames == null || game in drew) return false
        val b = base ?: frames.also { base = it }
        if (frames != b || layer) { drew += game; return false }
        return now - since >= afterMs
    }

    /** One tick from the session screen (a background thread): reads the focus snapshot and the compositor's counters. */
    fun look(context: Context, now: Long): Boolean {
        if (!SessionState.running || SessionState.mode != SessionService.MODE_STEAM || !CompositorHost.isStarted)
            return feed(now, null, null, false)
        val game = runCatching { gameInFront(AgentGuest.focus(context)) }.getOrNull()
        if (game == null) return feed(now, null, null, false)
        val frames = runCatching {
            val v = IntArray(8)
            if (WaylandCompositor.nativeFirstFrameProbe(v) >= 2) v[1] else null
        }.getOrNull()
        val layer = runCatching {
            WaylandCompositor.nativeBaseBlackAgeMs() in 0..LAYER_RECENT_MS || WaylandCompositor.nativeZeroCopyLastFrameAgeMs() in 0..LAYER_RECENT_MS
        }.getOrDefault(true)
        return feed(now, game, frames, layer)
    }

    companion object {
        const val AFTER_MS = 20_000L
        const val TICK_MS = 2_000L
        private const val LAYER_RECENT_MS = 2_000
        private const val STEAM_CLIENT = 769L
        private var session: String? = null
        private var shared: GameStartCue? = null

        /** The session's one clock: kept while the session runs, so a screen made again (or a picture-in-picture round) does
         *  not forget which games already drew. */
        @Synchronized fun forSession(id: String?): GameStartCue {
            val cue = shared
            if (cue != null && id == session) return cue
            session = id
            return GameStartCue().also { shared = it }
        }

        /** The Steam game gamescope has in front: its focused app when that is a game, else null (the client, or no snapshot). */
        internal fun gameInFront(snapshot: JSONObject?): Long? {
            if (snapshot == null || !snapshot.has("focusedApp") || snapshot.isNull("focusedApp")) return null
            return snapshot.optLong("focusedApp").takeIf { it > 0 && it != STEAM_CLIENT }
        }
    }
}
