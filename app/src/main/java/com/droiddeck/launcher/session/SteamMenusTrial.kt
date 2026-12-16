package com.droiddeck.launcher.session

import android.graphics.Bitmap
import android.os.Handler
import android.os.HandlerThread
import android.os.Looper
import android.os.Process
import android.os.SystemClock
import android.util.Log
import android.view.PixelCopy
import android.widget.Toast
import com.droiddeck.launcher.R
import com.droiddeck.launcher.agent.AgentGuest
import com.droiddeck.launcher.core.SessionPart
import com.droiddeck.launcher.gpu.FrameGen
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit

/**
 * Steam's menus on the GPU, tried once per (GPU, Vulkan driver) on every older Mali without a proof row (11-24;
 * the menus self-test). A synthetic test frame would only show the driver path, not that Chromium's GPU process
 * draws Steam right (the black-menu reports were Chromium-specific), so the trial runs the REAL menus and watches them:
 *  - the key is the GPU name + Vulkan driver_version (Arm's r38p1 = "38.1.0"): a new driver is a new trial. An unreadable driver
 *    has no key and keeps software (SessionPrefs.steamMenusPlan).
 *  - a trial session passes DD_VKBRIDGE_CEF_TRIAL=1; droiddeck-session writes [FILE] in the launch dir: 'gpu' when the menus
 *    really start on the GPU ('skipped ...' when its own guards keep software: under 4 GB of RAM, a GPU process that failed in the
 *    last two sessions), and 'crash' at once when Steam's browser GPU process fails in this trial (Steam's own
 *    'Disabled/CrashCount' line; Steam draws the rest of that run in software itself).
 *  - [MenusTrialWatch] adds the picture: with Steam's own window focused (gamescope's focus, no game running), the session surface
 *    is copied at +20 s and again 20 s later; both one colour ([uniform]: a black screen, or black with only the cursor) =
 *    'picture blank', one copy with content = 'picture ok'. Blank: the player is told once, the result is stored at once and
 *    droiddeck-session restarts Steam with the menus in software (never under a running game: then software from the next start).
 *  - [after]: a crash or a blank picture stores software for that key at once; two trial sessions with 'gpu' + 'picture ok' and no
 *    crash store gpu; anything else (no picture of Steam taken, the GPU not used) leaves the trial as it was. A killed session's
 *    file is read at the next start ([finishLeftover]), so a failure is never lost.
 * Left out on purpose: the design's '< 2 fps over 20 s' frame check. Chromium draws only when something changes, so an idle Steam
 * home legitimately presents almost no frames: that check would move working phones to software.
 */
object SteamMenusTrial {
    private const val TAG = "SteamMenusTrial"
    const val PASSES_NEEDED = 2
    /** In the launch dir (DD_LAUNCH_DIR), shared with droiddeck-session. */
    const val FILE = "menus-trial"
    const val SOFTWARE_NOW = "menus-software-now"
    const val RESTARTING = "menus-restarting"
    const val CRASHED = "the browser's GPU process crashed"
    const val BLANK = "the menus drew nothing"

    enum class Kind { NONE, TRIAL, GPU, SOFTWARE }
    enum class Outcome { PASS, CRASH, BLANK, INCONCLUSIVE }
    data class Stored(val kind: Kind, val passes: Int = 0, val reason: String = "", val date: String = "")

    private val DRIVER = Regex("^\\d+(\\.\\d+)*$")

    /** null: the driver is unreadable, so a result could not be told apart from another driver's. */
    fun key(device: String, driverVersion: String?): String? {
        val d = driverVersion?.trim().orEmpty()
        if (device.isBlank() || !DRIVER.matches(d)) return null
        return "${device.trim()}|$d"
    }

    /** A damaged value reads as no result: a new trial, never the GPU without one. */
    fun parse(value: String?): Stored {
        val p = value?.split('|') ?: return Stored(Kind.NONE)
        return when (p.firstOrNull()) {
            "trial" -> p.getOrNull(1)?.toIntOrNull()?.takeIf { p.size == 2 && it in 0 until PASSES_NEEDED }
                ?.let { Stored(Kind.TRIAL, passes = it) } ?: Stored(Kind.NONE)
            "gpu" -> if (p.size == 2) Stored(Kind.GPU, date = p[1]) else Stored(Kind.NONE)
            "software" -> if (p.size == 3) Stored(Kind.SOFTWARE, reason = p[1], date = p[2]) else Stored(Kind.NONE)
            else -> Stored(Kind.NONE)
        }
    }

    fun format(s: Stored): String = when (s.kind) {
        Kind.NONE -> ""
        Kind.TRIAL -> "trial|${s.passes}"
        Kind.GPU -> "gpu|${s.date}"
        Kind.SOFTWARE -> "software|${s.reason.replace('|', '/')}|${s.date}"
    }

    fun after(stored: Stored, outcome: Outcome, date: String): Stored {
        if (stored.kind == Kind.GPU || stored.kind == Kind.SOFTWARE) return stored
        return when (outcome) {
            Outcome.CRASH -> Stored(Kind.SOFTWARE, reason = CRASHED, date = date)
            Outcome.BLANK -> Stored(Kind.SOFTWARE, reason = BLANK, date = date)
            Outcome.PASS -> (stored.passes + 1).let { if (it >= PASSES_NEEDED) Stored(Kind.GPU, date = date) else Stored(Kind.TRIAL, passes = it) }
            Outcome.INCONCLUSIVE -> stored
        }
    }

    /** What a trial file says about [key]: a failure wins; a pass needs the GPU really used and a right picture of Steam. */
    fun outcome(lines: List<String>, key: String): Outcome {
        val l = lines.map { it.trim() }
        if (l.firstOrNull { it.startsWith("key ") } != "key $key") return Outcome.INCONCLUSIVE
        if ("skipped" in l.map { it.substringBefore(' ') }) return Outcome.INCONCLUSIVE
        if ("gpu" !in l) return Outcome.INCONCLUSIVE
        return when {
            "crash" in l -> Outcome.CRASH
            "picture blank" in l -> Outcome.BLANK
            "picture ok" in l -> Outcome.PASS
            else -> Outcome.INCONCLUSIVE
        }
    }

    /**
     * The picture is one colour: at least [share] of the pixels within [spread] (per channel) of the most common colour. A cursor
     * (32x16 on a 320-wide copy: 0.9 %) does not count as content; Steam's start logo (~3 %) and its home (tiles, clock) do.
     */
    fun uniform(pixels: IntArray, spread: Int = 16, share: Double = 0.99): Boolean {
        if (pixels.isEmpty()) return false
        val bins = IntArray(4096)
        for (p in pixels) bins[((p shr 12) and 0xF00) or ((p shr 8) and 0xF0) or ((p shr 4) and 0xF)]++
        var top = 0
        for (i in bins.indices) if (bins[i] > bins[top]) top = i
        var r = 0L; var g = 0L; var b = 0L; var n = 0
        for (p in pixels) {
            if ((((p shr 12) and 0xF00) or ((p shr 8) and 0xF0) or ((p shr 4) and 0xF)) != top) continue
            r += (p shr 16) and 0xFF; g += (p shr 8) and 0xFF; b += p and 0xFF; n++
        }
        val mr = (r / n).toInt(); val mg = (g / n).toInt(); val mb = (b / n).toInt()
        var near = 0
        for (p in pixels) {
            if (Math.abs(((p shr 16) and 0xFF) - mr) <= spread && Math.abs(((p shr 8) and 0xFF) - mg) <= spread &&
                Math.abs((p and 0xFF) - mb) <= spread) near++
        }
        return near >= share * pixels.size
    }

    fun today(): String = SimpleDateFormat("yyyy-MM-dd", Locale.US).format(Date())

    /** A trial starts: a fresh file naming its key (the guest and [MenusTrialWatch] append to it). */
    fun begin(launchDir: File, key: String) {
        clear(launchDir)
        runCatching { File(launchDir, FILE).writeText("key $key\n") }
    }

    fun append(launchDir: File, line: String) {
        runCatching { File(launchDir, FILE).appendText(line + "\n") }
    }

    /** Applies a trial file (this session's, or one a killed session left) to the stored result, then removes it. */
    @Synchronized
    fun finish(context: android.content.Context, launchDir: File, why: String) {
        val f = File(launchDir, FILE)
        if (!f.exists()) return
        val lines = runCatching { f.readLines() }.getOrDefault(emptyList())
        clear(launchDir)
        val key = lines.firstOrNull { it.startsWith("key ") }?.removePrefix("key ")?.trim() ?: return
        val before = parse(SessionPrefs.steamMenusTrialState(context, key))
        val outcome = outcome(lines, key)
        val now = after(before, outcome, today())
        if (now != before) SessionPrefs.setSteamMenusTrialState(context, key, format(now))
        val line = "Steam menus trial ($why): $key ${outcome.name.lowercase()} -> ${format(now).ifEmpty { "no result yet" }} (${lines.drop(1).joinToString(", ")})"
        Log.i(TAG, line)
        SessionEvents.record("menus.trial", mapOf("key" to key, "outcome" to outcome.name.lowercase(), "state" to format(now), "lines" to lines.drop(1).joinToString(",")))
    }

    /** A file left by a session that was killed before it finished: its result is applied before the next decision. */
    fun finishLeftover(context: android.content.Context, launchDir: File) = finish(context, launchDir, "left by the last session")

    private fun clear(launchDir: File) {
        for (n in listOf(FILE, SOFTWARE_NOW, RESTARTING)) runCatching { File(launchDir, n).delete() }
    }
}

/**
 * When the trial's copies of Steam's menus are taken and what they add up to (host-tested): Steam's window shown for the first time
 * starts the clock; the first copy at least [firstMs] after that, Steam shown for at least [settleMs] without a break (never a
 * switch-over frame after a game), and the second at least [gapMs] after a one-colour first. One copy with content = OK, two
 * one-colour copies = BLANK. No verdict [giveUpMs] after Steam was first shown = GAVE_UP (the session counts for nothing).
 */
internal class MenusPictureCheck(
    private val firstMs: Long = 20_000L,
    private val settleMs: Long = 10_000L,
    private val gapMs: Long = 20_000L,
    private val giveUpMs: Long = GIVE_UP_MS,
) {
    enum class Verdict { PENDING, OK, BLANK, GAVE_UP }
    private var steamSince: Long? = null
    private var shownSince: Long? = null
    private var blankAt: Long? = null
    private var verdict = Verdict.PENDING

    fun due(now: Long, steamShown: Boolean): Boolean {
        if (verdictAt(now) != Verdict.PENDING) return false
        if (!steamShown) { shownSince = null; return false }
        val since = steamSince ?: now.also { steamSince = it }
        val shown = shownSince ?: now.also { shownSince = it }
        if (now - since < firstMs) return false
        // the first time Steam is seen counts as settled from then (its first frame starts the clock)
        if (shown != since && now - shown < settleMs) return false
        return blankAt?.let { now - it >= gapMs } ?: true
    }

    fun result(now: Long, uniform: Boolean): Verdict {
        if (verdict != Verdict.PENDING) return verdict
        verdict = when {
            !uniform -> Verdict.OK
            blankAt != null -> Verdict.BLANK
            else -> { blankAt = now; Verdict.PENDING }
        }
        return verdict
    }

    fun verdictAt(now: Long): Verdict {
        if (verdict == Verdict.PENDING) steamSince?.let { if (now - it > giveUpMs) verdict = Verdict.GAVE_UP }
        return verdict
    }

    companion object { const val GIVE_UP_MS = 300_000L }
}

/**
 * The trial session's picture detector, on a background thread of its own (never the UI, compositor, bridge or game threads):
 * every [TICK_MS] it reads gamescope's focus (the guest agent's focus.json) and whether a Steam game runs; with Steam's window
 * focused and the session shown, [MenusPictureCheck] says when to copy the session surface (PixelCopy into a [MAX_EDGE]-wide
 * bitmap, the same copy DiagShots makes) and the focus is asked again after the copy (Steam still focused, no game started), so
 * a game frame or a switch-over is never judged. Blank: 'picture blank' in the trial file, software stored at once, one notice
 * to the player, menus-software-now for droiddeck-session (it restarts Steam in software). Cost: at most a few copies and scans
 * of a 320x180 picture in the trial session only (the ~1-2 ms copy measured for DiagShots on a G57), then the thread ends.
 */
class MenusTrialWatch(private val launchDir: File, private val key: String) : SessionPart() {
    private var thread: HandlerThread? = null
    @Volatile private var handler: Handler? = null
    private val check = MenusPictureCheck()
    private val game = SteamGameProcess.Tracker()
    private var bitmap: Bitmap? = null
    private var steamSeen = false

    override fun start() {
        val t = HandlerThread("menus-trial", Process.THREAD_PRIORITY_BACKGROUND).apply { start() }
        thread = t
        handler = Handler(t.looper).also { it.postDelayed(::tick, TICK_MS) }
    }

    override fun stop() {
        val h = handler
        handler = null
        val done = CountDownLatch(1)
        if (h != null) h.post { done.countDown() } else done.countDown()
        runCatching { done.await(1, TimeUnit.SECONDS) }
        thread?.quitSafely()
        thread = null
        bitmap?.recycle()
        bitmap = null
        runCatching { SteamMenusTrial.finish(app(), launchDir, "session end") }
    }

    private fun tick() {
        val h = handler ?: return
        var again = true
        try {
            val now = SystemClock.elapsedRealtime()
            val shown = steamShown()
            if (shown && !steamSeen) {
                steamSeen = true
                Log.i(TAG, "Steam menus trial: Steam's window is shown; copies at +20 s and +40 s")
            }
            if (check.due(now, shown)) {
                val uniform = copyUniform()
                if (uniform != null) when (check.result(now, uniform)) {
                    MenusPictureCheck.Verdict.OK -> {
                        SteamMenusTrial.append(launchDir, "picture ok")
                        Log.i(TAG, "Steam menus trial: Steam's menus drew right on the GPU")
                    }
                    MenusPictureCheck.Verdict.BLANK -> blank()
                    else -> Log.i(TAG, "Steam menus trial: one copy of Steam's window was one colour; one more in 20 s")
                }
            }
            when (check.verdictAt(now)) {
                MenusPictureCheck.Verdict.PENDING -> {}
                MenusPictureCheck.Verdict.GAVE_UP -> {
                    Log.i(TAG, "Steam menus trial: no picture of Steam's menus could be judged; this session counts for nothing")
                    again = false
                }
                else -> again = false
            }
        } catch (e: Exception) {
            Log.w(TAG, "menus trial tick", e)
        } finally {
            if (again) h.postDelayed(::tick, TICK_MS)
        }
    }

    private fun blank() {
        SteamMenusTrial.append(launchDir, "picture blank")
        val ctx = app()
        SessionPrefs.setSteamMenusTrialState(ctx, key,
            SteamMenusTrial.format(SteamMenusTrial.Stored(SteamMenusTrial.Kind.SOFTWARE, reason = SteamMenusTrial.BLANK, date = SteamMenusTrial.today())))
        runCatching { File(launchDir, SteamMenusTrial.SOFTWARE_NOW).writeText("blank\n") }
        Log.w(TAG, "Steam menus trial: two copies of Steam's window 20 s apart were one colour: software for $key, Steam restarts")
        SessionEvents.record("menus.trial_blank", mapOf("key" to key))
        Handler(Looper.getMainLooper()).post {
            runCatching { Toast.makeText(ctx, R.string.steam_menus_trial_software, Toast.LENGTH_LONG).show() }
        }
    }

    /** Steam's own window is what gamescope draws, no Steam game runs and the session is on screen. */
    private fun steamShown(): Boolean {
        if (DiagShots.surface?.isValid != true || SessionState.suspended || SessionState.manualPause) return false
        if (onDisplayLayer()) return false
        val f = runCatching { DiagShots.focusOf(AgentGuest.focus(app()), keyboard = false, seqFromFile = true) }.getOrNull() ?: return false
        if (f.app != FrameGen.STEAM_CLIENT_APP) return false
        return !game.running()
    }

    private fun onDisplayLayer(): Boolean = runCatching {
        val black = com.droiddeck.launcher.wayland.WaylandCompositor.nativeBaseBlackAgeMs()
        val zero = com.droiddeck.launcher.wayland.WaylandCompositor.nativeZeroCopyLastFrameAgeMs()
        black in 0..DiagShots.LAYER_RECENT_MS || zero in 0..DiagShots.LAYER_RECENT_MS
    }.getOrDefault(true)

    /** null: no copy could be judged (no surface, the copy failed, Steam lost the focus during it). */
    private fun copyUniform(): Boolean? {
        val s = DiagShots.surface ?: return null
        val (w, hgt) = DiagShots.size ?: return null
        if (w <= 0 || hgt <= 0) return null
        val scale = minOf(1f, MAX_EDGE / maxOf(w, hgt).toFloat())
        val bw = maxOf(1, (w * scale).toInt())
        val bh = maxOf(1, (hgt * scale).toInt())
        val b = bitmap?.takeIf { it.width == bw && it.height == bh } ?: try {
            bitmap?.recycle()
            Bitmap.createBitmap(bw, bh, Bitmap.Config.ARGB_8888).also { bitmap = it }
        } catch (_: OutOfMemoryError) {
            bitmap = null
            return null
        }
        val done = CountDownLatch(1)
        var ok = false
        try {
            PixelCopy.request(s, b, { r -> ok = r == PixelCopy.SUCCESS; done.countDown() }, callbacks)
        } catch (_: IllegalArgumentException) {
            return null
        }
        if (!done.await(COPY_TIMEOUT_MS, TimeUnit.MILLISECONDS) || !ok) return null
        // asked again after the copy: still Steam, still no game
        val after = runCatching {
            val r = AgentGuest.call(app(), org.json.JSONObject().put("kind", "focus"), ASK_MS, trusted = true)
            if (r.optBoolean("ok")) DiagShots.focusOf(r, keyboard = false, seqFromFile = false) else null
        }.getOrNull() ?: return null
        if (after.app != FrameGen.STEAM_CLIENT_APP || game.running()) return null
        val px = IntArray(bw * bh)
        b.getPixels(px, 0, bw, 0, 0, bw, bh)
        return SteamMenusTrial.uniform(px)
    }

    companion object {
        private const val TAG = "SteamMenusTrial"
        const val TICK_MS = 5_000L
        private const val MAX_EDGE = 320f
        private const val COPY_TIMEOUT_MS = 2_000L
        private const val ASK_MS = 1_500L
        private val callbacks: Handler by lazy { Handler(HandlerThread("menus-trial-cb").apply { start() }.looper) }
    }
}
