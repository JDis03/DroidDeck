package com.droiddeck.launcher.session

import android.graphics.Bitmap
import android.os.Handler
import android.os.HandlerThread
import android.os.Process
import android.os.SystemClock
import android.util.Log
import android.view.PixelCopy
import android.view.Surface
import com.droiddeck.launcher.agent.AgentGuest
import com.droiddeck.launcher.core.SessionPart
import com.droiddeck.launcher.wayland.WaylandCompositor
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit

/**
 * DIAG-EVERYTHING R3 + R4 (test builds), on one background thread of its own (never the UI, compositor, bridge or game threads):
 *  - Game screenshots: every TICK_MS, while a Steam game process runs, its frames move and the session is shown (not paused, surface
 *    alive), the session's SurfaceView surface (the compositor's output only: the drawer, HUD and keyboard are Android views, not in it)
 *    is copied with PixelCopy into a small bitmap kept in memory (ShotClock): the first copy FIRST_SHOT_MS after the game's first frame
 *    (HL-OPENGL-2, a player log: a copy in the game's first second was black), then every TICK_MS; the first and every EVERY_TICKS-th go to
 *    shots/shot-HHmmss.jpg (newest KEEP kept); when the session stops while the game still runs and draws, a fresh copy goes to
 *    shots/exit-HHmmss.jpg; when the game's process is gone, only the held game copy when it was never saved (never a duplicate, and
 *    never a fresh copy then: it would be Steam's library with the avatar, clock and battery, a player log);
 *    Send logs from a running session takes one more (send-HHmmss.jpg). Off with the Diagnostics switch; the Send dialog says pictures
 *    of the game are included. SHOT-FIX: every copy is kept only when gamescope says the running game's window is what it draws (no
 *    Steam library, splash, overlay menu or keyboard), checked before and after the read ([ShotCore]); else one 'diag.shot_skipped' line.
 *    Cost: one GPU copy+scale of the last frame per 30 s and one at the game's end (~1-2 ms on a G57, on the app's RenderThread), a JPEG
 *    encode every 2 min here; nothing per frame.
 *  - In-game hangs: every HANG_TICK_MS the compositor's game-frame counter is read (one JNI call); 20 s without a game frame after the
 *    game had frames, while it runs and is shown, writes hang-<n>.txt (HangSnapshot), again every 60 s while it lasts, at most 5.
 *    Before its first frame (LOGS-056 item 3, SENDLOGS A7: players were asked to "wait a minute, then Send logs"): a game that runs and
 *    is shown with the counter not moved for HangClock.PRE_FRAME_MS gets one hang-<n>.txt, once per session.
 */
class DiagShots(private val dir: File, private val enabled: () -> Boolean) : SessionPart() {
    private var thread: HandlerThread? = null
    @Volatile private var handler: Handler? = null
    /* PixelCopy goes into [spare]; only [ShotCore] decides that it becomes the [held] picture (ShotIo.keep). */
    private var held: Bitmap? = null
    private var spare: Bitmap? = null
    private var written: File? = null

    enum class ExitSource { FRESH, HELD, NONE }
    private val hang = HangClock()
    private var hangs = 0
    private var framesNoted = false
    private val game = SteamGameProcess.Tracker()

    private val io = object : ShotIo {
        override fun enabled() = this@DiagShots.enabled()
        override fun shown() = surface?.isValid == true && !SessionState.suspended && !SessionState.manualPause
        override fun gameRunning() = game.running()
        override fun copy() = copySpare()
        override fun keep() { val b = held; held = spare; spare = b }
        override fun write(kind: String): Boolean = writeHeld(kind)?.also { written = it } != null
        override fun gameAppId() = game.appId()
        override fun displayLayer(): Boolean = runCatching {
            val black = com.droiddeck.launcher.wayland.WaylandCompositor.nativeBaseBlackAgeMs()
            val zero = com.droiddeck.launcher.wayland.WaylandCompositor.nativeZeroCopyLastFrameAgeMs()
            black in 0..LAYER_RECENT_MS || zero in 0..LAYER_RECENT_MS
        }.getOrDefault(false)
        override fun focus(): ShotFocus? = runCatching {
            focusOf(AgentGuest.focus(app()), keyboardShown(), seqFromFile = true)
        }.getOrNull()
        override fun focusNow(): ShotFocus? = runCatching {
            val r = AgentGuest.call(app(), org.json.JSONObject().put("kind", "focus"), askMs, trusted = true)
            if (r.optBoolean("ok")) focusOf(r, keyboardShown(), seqFromFile = false) else null
        }.getOrNull()
        override fun skipped(kind: String, why: String) {
            Log.i(TAG, "$kind picture not kept: $why")
            SessionEvents.record("diag.shot_skipped", mapOf("kind" to kind, "why" to why))
        }
        override fun note(event: String, fields: Map<String, Any?>) {
            Log.i(TAG, "$event $fields")
            SessionEvents.record(event, fields)
        }
    }
    /* How long the after-copy focus question may take: the session's stop has 1 s for everything. */
    @Volatile private var askMs = ASK_MS

    private fun keyboardShown(): Boolean =
        runCatching { org.json.JSONObject(File(AgentGuest.dir(app()), "keyboard.json").readText()).optBoolean("steamKeyboard") }.getOrDefault(false)
    private val core = ShotCore(io)

    override fun start() {
        val t = HandlerThread("diag-shots", Process.THREAD_PRIORITY_BACKGROUND).apply { start() }
        thread = t
        handler = Handler(t.looper).also { it.postDelayed(::tick, HANG_TICK_MS) }
        current = this
    }

    override fun stop() {
        if (current === this) current = null
        val h = handler ?: return
        handler = null
        val done = CountDownLatch(1)
        askMs = STOP_ASK_MS
        h.post {
            runCatching { core.stop(runCatching { gameFrames() }.getOrNull()) }
            done.countDown()
        }
        runCatching { done.await(1, TimeUnit.SECONDS) }
        thread?.quitSafely()
        thread = null
    }

    private fun tick() {
        val h = handler ?: return
        try {
            val now = SystemClock.elapsedRealtime()
            val frames = runCatching { gameFrames() }.getOrNull()
            core.look(now, frames)
            val watching = surface?.isValid == true && !SessionState.suspended && !SessionState.manualPause
            val due = hang.feed(now, frames, core.gameRunning, watching)
            // A12: once per session, "a game drew here", so a later Send that saw no game packs this session too (SessionLogShare)
            if (!framesNoted && hang.moved) {
                framesNoted = true
                SessionEvents.record("game.frames")
            }
            if (due) {
                hangs++
                val stalled = hang.stalledSeconds(now)
                val early = hang.beforeFirstFrame
                SessionEvents.record("game.stalled", mapOf("after_s" to stalled, "n" to hangs, "before_first_frame" to early))
                HangSnapshot.write(dir, hangs, stalled, extra = HangSnapshot.extras(dir, app()), beforeFirstFrame = early)
            }
        } catch (e: Exception) {
            Log.w(TAG, "diag tick", e)
        } finally {
            h.postDelayed(::tick, HANG_TICK_MS)
        }
    }

    /** The compositor's count of GPU frames from games (FirstFrameWatchdog.Compositor.gpuFrames). */
    private fun gameFrames(): Int? {
        val v = IntArray(8)
        val n = WaylandCompositor.nativeFirstFrameProbe(v)
        return if (n >= 2) v[1] else null
    }

    /* PixelCopy into the spare bitmap; on Android 8-13 the request blocks this thread until the copy is done (our thread, never the UI). */
    private fun copySpare(): Boolean {
        val s = surface ?: return false
        val (w, hgt) = size ?: return false
        if (w <= 0 || hgt <= 0) return false
        val scale = minOf(1f, MAX_EDGE / maxOf(w, hgt).toFloat())
        val bw = maxOf(1, (w * scale).toInt())
        val bh = maxOf(1, (hgt * scale).toInt())
        val b = spare?.takeIf { it.width == bw && it.height == bh } ?: try {
            spare?.recycle()
            Bitmap.createBitmap(bw, bh, Bitmap.Config.ARGB_8888).also { spare = it }
        } catch (_: OutOfMemoryError) {
            spare = null
            return false
        }
        val done = CountDownLatch(1)
        var ok = false
        try {
            // the listener on its own thread: this one waits for it (on Android 14+ the request returns at once)
            PixelCopy.request(s, b, { r -> ok = r == PixelCopy.SUCCESS; done.countDown() }, callbacks)
        } catch (e: IllegalArgumentException) {
            return false
        }
        if (!done.await(COPY_TIMEOUT_MS, TimeUnit.MILLISECONDS)) return false
        return ok
    }

    private fun writeHeld(kind: String): File? {
        val b = held ?: return null
        val out = File(dir, SessionLogShare.SHOTS_DIR).apply { mkdirs() }
        val f = File(out, name(kind, System.currentTimeMillis()))
        val ok = runCatching { f.outputStream().buffered().use { b.compress(Bitmap.CompressFormat.JPEG, QUALITY, it) } }.getOrDefault(false)
        if (!ok) { f.delete(); return null }
        if (kind == "shot") keepNewest(out)
        return f
    }

    /** Send logs from a running session: one picture of the game as it is now, at most [timeoutMs]; null when none could be taken. */
    private fun snapForSend(timeoutMs: Long): File? {
        val h = handler ?: return null
        val done = CountDownLatch(1)
        var f: File? = null
        h.post { runCatching { written = null; if (core.snapForSend()) f = written }; done.countDown() }
        done.await(timeoutMs, TimeUnit.MILLISECONDS)
        return f
    }

    companion object {
        private const val TAG = "DiagShots"
        const val TICK_MS = 30_000L
        const val HANG_TICK_MS = 5_000L
        /** A base surface kept black (or a zero-copy frame) this recently = the game is on the display layer (QF10). */
        const val LAYER_RECENT_MS = 2_000
        const val EVERY_TICKS = 4
        const val FIRST_SHOT_MS = 5_000L
        const val KEEP = 10
        private const val MAX_EDGE = 960f
        private const val QUALITY = 70
        private const val COPY_TIMEOUT_MS = 2_000L
        private const val ASK_MS = 1_500L
        private const val STOP_ASK_MS = 600L

        /** The session's output surface and its size, set by SessionActivity (surfaceChanged / surfaceDestroyed). */
        @Volatile var surface: Surface? = null
        @Volatile var size: Pair<Int, Int>? = null
        @Volatile private var current: DiagShots? = null
        private val callbacks: Handler by lazy { Handler(HandlerThread("diag-shots-cb").apply { start() }.looper) }

        fun publish(s: Surface?, width: Int, height: Int) {
            surface = s
            size = if (s == null) null else width to height
        }

        fun snapForSend(timeoutMs: Long = 2_000L): File? = current?.snapForSend(timeoutMs)

        /**
         * gamescope's focus from the guest agent's JSON (focus.json or a focus answer); null when it lacks what the check needs
         * (no 'steamOverlay' = the overlay state is unknown, so no picture).
         */
        internal fun focusOf(j: org.json.JSONObject?, keyboard: Boolean, seqFromFile: Boolean): ShotFocus? {
            if (j == null || !j.has("steamOverlay")) return null
            if (seqFromFile && !j.has("seq")) return null
            fun id(k: String): Long? = if (!j.has(k) || j.isNull(k)) null else j.optLong(k).takeIf { it != 0L }
            val window = id("focusedWindow")
            // the focused window's entry in the first display's window list (droiddeck-agent windows(): geometry, name)
            val entry = window?.let { w ->
                val displays = j.optJSONObject("displays")
                val first = displays?.keys()?.asSequence()?.firstOrNull()?.let { displays.optJSONArray(it) }
                (0 until (first?.length() ?: 0)).mapNotNull { first?.optJSONObject(it) }.firstOrNull { it.optLong("window") == w }
            }
            val geo = entry?.optJSONArray("geometry")
            return ShotFocus(j.optInt("seq"), id("focusedApp"), window, j.optBoolean("steamOverlay", true), keyboard,
                title = entry?.optString("name")?.takeIf { it.isNotEmpty() }?.take(120),
                width = geo?.optInt(2) ?: 0, height = geo?.optInt(3) ?: 0)
        }

        internal fun shouldShoot(enabled: Boolean, gameRunning: Boolean, framesNow: Int?, framesBefore: Int?, suspended: Boolean, surfaceValid: Boolean): Boolean =
            enabled && gameRunning && !suspended && surfaceValid && framesNow != null && framesBefore != null && framesNow != framesBefore

        /** A fresh exit copy shows the game only while its process runs, its frames moved since the last look and the session is shown. */
        internal fun exitFresh(gameRunning: Boolean, framesMoved: Boolean, shown: Boolean): Boolean = gameRunning && framesMoved && shown

        internal fun exitSource(freshCopied: Boolean, held: Boolean, heldWritten: Boolean): ExitSource = when {
            freshCopied -> ExitSource.FRESH
            held && !heldWritten -> ExitSource.HELD
            else -> ExitSource.NONE
        }

        internal fun name(kind: String, ms: Long): String = "$kind-${SimpleDateFormat("HHmmss", Locale.US).format(Date(ms))}.jpg"

        /** The newest KEEP periodic shots stay; exit and send shots are never deleted here. */
        internal fun keepNewest(dir: File, keep: Int = KEEP) {
            val shots = dir.listFiles { f -> f.isFile && f.name.startsWith("shot-") && f.name.endsWith(".jpg") }.orEmpty()
                .sortedWith(compareBy({ it.lastModified() }, { it.name }))
            shots.dropLast(keep).forEach { it.delete() }
        }
    }
}

/**
 * When a game picture is due (HL-OPENGL-2): the game's first frame is the first look at which a Steam game process runs and the
 * compositor's GPU-frame count moved (inside gamescope the count also has Steam's own frames, so this is "the game runs and something
 * draws"); the first copy [firstAfterMs] after it (WRITE), then one every [copyMs] while frames move (HOLD), every [every]-th from the
 * first one saved (WRITE). The game gone: the clock starts again for the next one.
 */
class ShotClock(
    private val firstAfterMs: Long = DiagShots.FIRST_SHOT_MS,
    private val copyMs: Long = DiagShots.TICK_MS,
    private val every: Int = DiagShots.EVERY_TICKS,
) {
    enum class Shot { NONE, HOLD, WRITE }
    private var firstFrameAt: Long? = null
    private var lastCopy = 0L
    private var prevCopy = 0L
    private var copies = 0

    fun hadGame(): Boolean = firstFrameAt != null

    /** The game's first frame is at least [firstAfterMs] old (a copy taken earlier was black: HL-OPENGL-2). */
    fun ready(now: Long): Boolean = firstFrameAt?.let { now - it >= firstAfterMs } == true

    fun tick(now: Long, gameRunning: Boolean, moved: Boolean, shootable: Boolean): Shot {
        if (!gameRunning) {
            firstFrameAt = null
            copies = 0
            return Shot.NONE
        }
        val first = firstFrameAt ?: run {
            if (moved) firstFrameAt = now
            return Shot.NONE
        }
        if (!shootable || now - first < firstAfterMs) return Shot.NONE
        if (copies > 0 && now - lastCopy < copyMs) return Shot.NONE
        prevCopy = lastCopy
        lastCopy = now
        copies++
        return if (copies % every == 1 || every == 1) Shot.WRITE else Shot.HOLD
    }

    /** The copy [tick] asked for could not be taken: the next look tries again. */
    fun failed() {
        if (copies == 0) return
        copies--
        lastCopy = prevCopy
    }
}

/**
 * When an in-game hang snapshot is due (DIAG-EVERYTHING R4): the game-frame counter unchanged for [stallMs] after it moved at least once,
 * a game running and the session shown; then every [repeatMs] while it lasts, at most [cap] per session. Before the counter ever moved
 * (LOGS-056 item 3, SENDLOGS A7): one snapshot when it stayed unchanged for [preFrameMs] with the game running and shown, once per
 * session ([beforeFirstFrame] says which kind the last one was). [preFrameMs] is 60 s, the first-frame watchdog's own limit
 * (FirstFrameWatchdog.LIMIT_S): the in-game 20 s would fire on normal loads (a first DXVK/vkd3d start compiles shaders for tens of
 * seconds before its first frame). Hidden, paused or no game: the clock starts again.
 */
class HangClock(private val stallMs: Long = 20_000L, private val repeatMs: Long = 60_000L, private val cap: Int = 5,
                private val preFrameMs: Long = PRE_FRAME_MS, private val preFrameRepeatMs: Long = PRE_FRAME_REPEAT_MS,
                private val preFrameCap: Int = PRE_FRAME_CAP) {
    private var lastFrames: Int? = null
    private var lastChange = 0L
    private var everMoved = false
    private var lastSnap = 0L
    private var count = 0
    private var preFrameCount = 0
    /** The last snapshot [feed] asked for came before the game's first frame. */
    var beforeFirstFrame = false
        private set

    fun feed(now: Long, frames: Int?, gameRunning: Boolean, watching: Boolean): Boolean {
        if (frames == null || !gameRunning || !watching) {
            lastChange = now
            lastSnap = 0L
            if (frames != null) lastFrames = frames
            return false
        }
        if (frames != lastFrames) {
            if (lastFrames != null) everMoved = true
            lastFrames = frames
            lastChange = now
            lastSnap = 0L
            return false
        }
        if (!everMoved) {
            // A player log (Slay the Spire black 7 min, one look at +60 s): while it still draws nothing, a look every
            // preFrameRepeatMs, preFrameCap at most, apart from the in-game snapshots' cap
            if (preFrameCount >= preFrameCap || now - lastChange < preFrameMs) return false
            if (lastSnap != 0L && now - lastSnap < preFrameRepeatMs) return false
            lastSnap = now
            preFrameCount++
            beforeFirstFrame = true
            return true
        }
        if (count >= cap || now - lastChange < stallMs) return false
        if (lastSnap != 0L && now - lastSnap < repeatMs) return false
        lastSnap = now
        count++
        beforeFirstFrame = false
        return true
    }

    /** The game's frames moved at least once while it ran and was shown. */
    val moved: Boolean get() = everMoved

    fun stalledSeconds(now: Long): Int = ((now - lastChange) / 1000).toInt()

    companion object {
        const val PRE_FRAME_MS = FirstFrameWatchdog.LIMIT_S * 1000L
        const val PRE_FRAME_REPEAT_MS = 120_000L
        const val PRE_FRAME_CAP = 4
    }
}
