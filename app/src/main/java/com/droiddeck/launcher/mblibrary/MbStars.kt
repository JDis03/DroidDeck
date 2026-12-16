package com.droiddeck.launcher.mblibrary

import kotlin.math.cos
import kotlin.math.min
import kotlin.math.roundToInt
import kotlin.math.sin
import kotlin.random.Random

/** A new star pattern every time a card or the after-play sheet opens (not the same field on every game). */
object MbStarSeed {
    private val opens = java.util.concurrent.atomic.AtomicLong()

    fun next(nowNanos: Long = System.nanoTime()): Long {
        // splitmix64 of the clock and an open counter: two opens in the same nanosecond still differ
        var z = nowNanos + opens.incrementAndGet() * -0x61c8864680b583ebL
        z = (z xor (z ushr 30)) * -0x40a7b892e31b1a47L
        z = (z xor (z ushr 27)) * -0x6b2fb644ecceee15L
        return z xor (z ushr 31)
    }
}

/**
 * The star field over a results card or the sheet's art, as plain arrays (nothing is allocated per frame).
 * Each star wanders: its heading turns slowly and now and then picks a new turn, so paths curve and point every way.
 * Each star twinkles at its own speed. A shooting star crosses from a random edge at a random angle, 3-10 s after the last one.
 * Which stars are linked is worked out at most once a second; each frame only draws those pairs.
 * Sizes are px; [layout] gets the density. [step] takes seconds.
 */
class MbStarSky(seed: Long, val spec: Spec) {
    /** [max] stars, one per [areaDp2] dp², [speedDp] dp/s typical drift, links under [linkDp]. */
    class Spec(val max: Int, val areaDp2: Float, val speedDp: Float, val linkDp: Float)

    companion object {
        val CARD = Spec(45, 4500f, 7.5f, 110f)
        val POPUP = Spec(26, 3200f, 6.75f, 90f)
        const val FPS = 15
        private const val TAU = 6.2831855f
        private const val LINKS_PER_STAR = 8
    }

    private val rng = Random(seed)
    private val n0 = spec.max
    private val px = FloatArray(n0)
    private val py = FloatArray(n0)
    private val rad = FloatArray(n0)
    private val alpha = FloatArray(n0)
    private val head = FloatArray(n0)
    private val turn = FloatArray(n0)
    private val speed = FloatArray(n0)
    private val tw = FloatArray(n0)
    private val ph = FloatArray(n0)
    private val warm = BooleanArray(n0)
    private val la = IntArray(n0 * LINKS_PER_STAR)
    private val lb = IntArray(n0 * LINKS_PER_STAR)

    var count = 0; private set
    var width = 0f; private set
    var height = 0f; private set
    var density = 1f; private set
    var time = 0f; private set
    var linkPasses = 0; private set
    private var linkCount = 0
    private var linksAt = -1f

    private var nextShot = 0f
    /** Seconds left of the shooting star in flight; 0 = none. */
    var shotLeft = 0f; private set
    var shotMax = 1f; private set
    var shotX = 0f; private set
    var shotY = 0f; private set
    var shotVx = 0f; private set
    var shotVy = 0f; private set
    /** True only for the step that started a shooting star (tests, logs). */
    var shotStarted = false; private set
    /** 0 top, 1 right, 2 bottom, 3 left. */
    var shotEdge = 0; private set

    /** Fills the field for a [w] x [h] px area; the same size again keeps it as it is. */
    fun layout(w: Float, h: Float, d: Float) {
        if (count > 0 && kotlin.math.abs(w - width) < 1f && kotlin.math.abs(h - height) < 1f) return
        width = w; height = h; density = d
        count = min(n0, (w * h / (spec.areaDp2 * d * d)).toInt()).coerceIn(min(8, n0), n0)
        for (i in 0 until count) {
            px[i] = rng.nextFloat() * w
            py[i] = rng.nextFloat() * h
            val big = rng.nextFloat() < 0.25f
            rad[i] = (if (big) 1.6f else 0.9f + rng.nextFloat() * 0.5f) * d
            warm[i] = big
            alpha[i] = 0.35f + rng.nextFloat() * 0.55f
            head[i] = rng.nextFloat() * TAU
            turn[i] = (rng.nextFloat() - 0.5f) * 0.6f
            speed[i] = spec.speedDp * (0.35f + rng.nextFloat()) * d
            tw[i] = 1.2f + rng.nextFloat() * 2.4f
            ph[i] = rng.nextFloat() * TAU
        }
        linksAt = -1f
        if (nextShot <= time) nextShot = time + 1.5f + rng.nextFloat() * 5f
    }

    fun step(dt: Float) {
        time += dt
        shotStarted = false
        val m = 3f * density
        for (i in 0 until count) {
            head[i] += turn[i] * dt
            if (rng.nextFloat() < 0.15f * dt) turn[i] = (rng.nextFloat() - 0.5f) * 0.75f
            px[i] += cos(head[i]) * speed[i] * dt
            py[i] += sin(head[i]) * speed[i] * dt
            if (px[i] < -m) px[i] = width + m else if (px[i] > width + m) px[i] = -m
            if (py[i] < -m) py[i] = height + m else if (py[i] > height + m) py[i] = -m
        }
        if (shotLeft > 0f) {
            shotX += shotVx * dt
            shotY += shotVy * dt
            shotLeft -= dt
            val out = 40f * density
            if (shotLeft <= 0f || shotX < -out || shotX > width + out || shotY < -out || shotY > height + out) {
                shotLeft = 0f
                nextShot = time + 3f + rng.nextFloat() * 7f
            }
        } else if (time >= nextShot && width > 0f) startShot()
    }

    private fun startShot() {
        val e = rng.nextInt(4)
        val along = 0.1f + rng.nextFloat() * 0.8f
        val inward = when (e) { 0 -> TAU / 4f; 1 -> TAU / 2f; 2 -> -TAU / 4f; else -> 0f }
        val a = inward + (rng.nextFloat() - 0.5f) * 1.6f
        val v = (75f + rng.nextFloat() * 60f) * density
        shotX = when (e) { 1 -> width; 3 -> 0f; else -> width * along }
        shotY = when (e) { 0 -> 0f; 2 -> height; else -> height * along }
        shotVx = cos(a) * v
        shotVy = sin(a) * v
        shotMax = 1f + rng.nextFloat() * 0.6f
        shotLeft = shotMax
        shotEdge = e
        shotStarted = true
    }

    /** The linked pairs, worked out again only when a second has passed. Returns how many there are. */
    fun links(): Int {
        if (linksAt >= 0f && time - linksAt < 1f) return linkCount
        linksAt = time
        linkPasses++
        val limit = spec.linkDp * density
        val l2 = limit * limit
        var k = 0
        outer@ for (i in 0 until count) for (j in i + 1 until count) {
            if (k == la.size) break@outer
            val dx = px[i] - px[j]
            val dy = py[i] - py[j]
            if (dx * dx + dy * dy < l2) { la[k] = i; lb[k] = j; k++ }
        }
        linkCount = k
        return k
    }

    fun linkA(k: Int) = la[k]
    fun linkB(k: Int) = lb[k]
    val linkLimit: Float get() = spec.linkDp * density
    fun x(i: Int) = px[i]
    fun y(i: Int) = py[i]
    fun radius(i: Int) = rad[i]
    fun warm(i: Int) = warm[i]
    fun heading(i: Int) = head[i]
    fun twinkleSpeed(i: Int) = tw[i]
    /** This star's alpha now (its own twinkle). */
    fun alphaNow(i: Int) = (alpha[i] * (0.45f + 0.55f * sin(time * tw[i] + ph[i]))).coerceIn(0f, 1f)
}

/** When the stars move. Anything that says stop wins; reduce motion, battery saver and weak devices draw one still field. */
object MbStarPolicy {
    /** SLOW: after missed frames (MbStarBrake) the stars keep drifting at [SLOW_FPS] and [SLOW_SPEED], never a frozen frame (a frozen
     *  mid-motion field looks exactly like the freeze that was reported, 11-15). Each frame moves a star 0.3/10 = 0.03 of its
     *  speed, half the step of full speed (1/15 = 0.067), so the drift never looks choppy; it draws 2/3 of the frames. */
    enum class Mode(val moving: Boolean) { MOVE(true), SLOW(true), STILL(false), PAUSED(false) }

    const val SLOW_FPS = 10
    const val SLOW_SPEED = 0.3f

    /** [braked]: frames were missed while the stars moved (MbStarBrake); they drift slowly for a while, then move as before. */
    fun mode(onScreen: Boolean, resumed: Boolean, sessionRunning: Boolean, powerSave: Boolean, reduceMotion: Boolean, weak: Boolean, braked: Boolean = false): Mode = when {
        reduceMotion || weak || powerSave -> Mode.STILL
        !onScreen || !resumed || sessionRunning -> Mode.PAUSED
        braked -> Mode.SLOW
        else -> Mode.MOVE
    }

    /** Why, for the one log line per change (so a log of stars that stopped says what stopped them). */
    fun why(onScreen: Boolean, resumed: Boolean, sessionRunning: Boolean, powerSave: Boolean, reduceMotion: Boolean, weak: Boolean, braked: Boolean): String = when {
        reduceMotion -> "animations off"
        weak -> "light tab (RAM or GPU)"
        powerSave -> "battery saver"
        !onScreen -> "off screen"
        !resumed -> "app not in front"
        sessionRunning -> "a game runs"
        braked -> "missed frames, drifting slowly"
        else -> "moving"
    }
}

/**
 * The stars froze at random while moving through tabs and stayed still until the app restarted.
 * Cause: missed frames set a process-wide 'weak' flag that nothing ever cleared (dbe1bf358 only made it harder to set). Now missed
 * frames slow the stars for a while ([BACKOFF_MS], longer on repeats, capped; MbStarPolicy.Mode.SLOW, still drifting) and they move
 * as before after it; a calm stretch of [FORGET_MS] forgets earlier strikes. Nothing here can stop them for good.
 */
class MbStarBrake {
    companion object {
        val BACKOFF_MS = longArrayOf(30_000L, 120_000L, 300_000L)
        const val FORGET_MS = 10 * 60_000L
    }

    var until = 0L
        private set
    private var strikes = 0

    fun braked(nowMs: Long): Boolean = nowMs < until

    fun jank(nowMs: Long) {
        if (until > 0 && nowMs - until > FORGET_MS) strikes = 0
        until = nowMs + BACKOFF_MS[minOf(strikes, BACKOFF_MS.size - 1)]
        strikes++
    }
}

/**
 * Which frames the jank meter may count: only while the stars move, the app is resumed and its window has the focus, and
 * [SETTLE_MS] after the last change (stars started, a tab or page opened, a sheet opened or closed, a resume). Frames of a tab switch,
 * a page decode or another window are never the stars' missed frames.
 */
class MbMeterGate {
    companion object { const val SETTLE_MS = 2_000L }

    private var since = Long.MIN_VALUE / 2

    fun changed(nowMs: Long) { since = nowMs }

    fun counts(nowMs: Long, moving: Boolean, resumed: Boolean, focused: Boolean): Boolean =
        moving && resumed && focused && nowMs - since >= SETTLE_MS
}

/**
 * Weak devices get the light tab: stars drawn once, no blur, smaller art. Weak = 6 GB of RAM or less (a 6 GB phone reports
 * about 5.5-5.8e9 bytes, an 8 GB one 7.2-7.6e9) or an older Mali (T-series, G31-G76; G52/G57/G68 are the common ones).
 */
object MbTier {
    const val WEAK_RAM_BYTES = 6_600_000_000L
    private val OLD_MALI = Regex("""\bMali[- ]?(T\d{3}|G(31|51|52|57|68|71|72|76))\b""", RegexOption.IGNORE_CASE)

    fun oldMali(gpu: String?) = gpu != null && OLD_MALI.containsMatchIn(gpu)

    /** Fixed for the device: missed frames no longer make the whole tab light (they rest the stars only: MbStarBrake). */
    fun weak(totalRamBytes: Long, gpu: String?): Boolean =
        (totalRamBytes in 1 until WEAK_RAM_BYTES) || oldMali(gpu)
}

/** Missed frames while the stars move: [SUSTAIN] windows of [WINDOW] frames in a row, each with a quarter of frames slower than a star frame (Rule.missed) = the stars drift slowly for a while (MbStarBrake). */
class MbJankMeter {
    /**
     * Whether a frame was too slow for the stars. They move at MbStarSky.FPS (15), so a frame is missed only when its own work (total
     * minus the wait before it started) takes longer than one star frame (1/15 s): the app is then below the stars' own rate. S10+
     * 11-15: two earlier rules misfired on a healthy 12 GB tablet with an idle card, (1) total over two 120 Hz frame times (16.7 ms,
     * 25 % of frames; framestats work 11 ms median, 19.7 ms p90, max 22.8 ms) and (2) work past FrameMetrics.DEADLINE (about one
     * 120 Hz vsync); both set the stars slow ~15 s after the card opened. A star frame a few ms past a 120 Hz vsync is invisible.
     */
    companion object Rule {
        val STAR_FRAME_NS = 1_000_000_000L / MbStarSky.FPS

        fun missed(totalNs: Long, unknownDelayNs: Long): Boolean = totalNs - unknownDelayNs.coerceAtLeast(0) > STAR_FRAME_NS
        const val WINDOW = 60
        const val SUSTAIN = 4

    }

    // The stars stopped "at random" until the app restarted. One busy moment (opening Recently tested decodes a
    // row of covers, a scroll, a page change) filled a single 60-frame window with misses and marked the device weak for the
    // rest of the process. Now a device is weak only when SUSTAIN windows in a row (about 4 s of drawing) each miss a quarter.
    // (WINDOW and SUSTAIN live in the companion above)

    private var count = 0
    private var misses = 0
    private var badWindows = 0

    fun reset() { count = 0; misses = 0; badWindows = 0 }

    /** Old rule, kept for the tests of the window logic: a frame over two frame times. */
    fun add(frameNs: Long, budgetNs: Long): Boolean = add(frameNs > 2 * budgetNs)

    fun add(missed: Boolean): Boolean {
        if (missed) misses++
        if (++count < WINDOW) return false
        badWindows = if (misses * 4 >= WINDOW) badWindows + 1 else 0
        count = 0; misses = 0
        return badWindows >= SUSTAIN
    }
}

/**
 * The game page's art band (approved prototype 11-13): the art fills the top of the page, the title and buttons sit at its foot,
 * and the results card starts below it. [cue]: the "results below" hint, while the card starts below the middle of the pane.
 * [decodeScale]: the art is decoded at this share of its shown size (weak devices: half).
 */
class MbHero(val artDp: Int, val cardTopDp: Int, val cue: Boolean, val decodeScale: Float) {
    companion object {
        fun of(paneWidthDp: Int, paneHeightDp: Int, compact: Boolean, weak: Boolean): MbHero {
            val full = minOf(paneHeightDp * 0.72f, paneWidthDp * 0.62f)
            var art = maxOf(if (compact) 150f else 200f, full)
            if (weak) art = maxOf(160f, art * 0.7f)
            val a = art.roundToInt()
            return MbHero(a, a, a > paneHeightDp * 0.5f, if (weak) 0.5f else 1f)
        }
    }
}
