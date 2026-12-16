package com.droiddeck.launcher.ui

import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.composed
import androidx.compose.ui.draw.drawWithContent
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.drawscope.DrawScope
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.ui.input.pointer.PointerEventType
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalLifecycleOwner
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.layout.boundsInWindow
import androidx.compose.runtime.withFrameNanos
import androidx.compose.runtime.rememberUpdatedState
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.PowerManager
import android.util.Log
import com.droiddeck.launcher.mblibrary.MbJankMeter
import com.droiddeck.launcher.mblibrary.MbMeterGate
import com.droiddeck.launcher.mblibrary.MbStarBrake
import com.droiddeck.launcher.mblibrary.MbStarPolicy
import com.droiddeck.launcher.mblibrary.MbStarSeed
import com.droiddeck.launcher.mblibrary.MbStarSky
import com.droiddeck.launcher.mblibrary.MbSyncConfig
import com.droiddeck.launcher.mblibrary.MbTier
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import kotlin.math.sqrt
import kotlinx.coroutines.delay

private val STAR_WARM = Color(0xFFFFD696)
private val STAR_COOL = Color(0xFFEBF0FF)
private val STAR_LINK = Color(0xFFF2B44A)
private val STAR_SHOT = Color(0xFFFFE2AA)
private const val SHOT_SEGMENTS = 6

/** One frame of [sky]: links (worked out at most once a second), the shooting star's fading tail, then the stars. Allocates nothing. */
internal fun DrawScope.drawSky(sky: MbStarSky) {
    sky.layout(size.width, size.height, density)
    val links = sky.links()
    val limit = sky.linkLimit
    val stroke = 1f * density
    for (k in 0 until links) {
        val i = sky.linkA(k)
        val j = sky.linkB(k)
        val dx = sky.x(i) - sky.x(j)
        val dy = sky.y(i) - sky.y(j)
        val d = sqrt(dx * dx + dy * dy)
        if (d >= limit) continue
        drawLine(STAR_LINK, Offset(sky.x(i), sky.y(i)), Offset(sky.x(j), sky.y(j)), strokeWidth = stroke, alpha = 0.16f * (1f - d / limit))
    }
    if (sky.shotLeft > 0f) {
        val k = sky.shotLeft / sky.shotMax
        // the tail: about half a second of its path, in segments that fade out (no gradient object per frame)
        val tx = sky.shotVx * 0.47f / SHOT_SEGMENTS
        val ty = sky.shotVy * 0.47f / SHOT_SEGMENTS
        for (s in 0 until SHOT_SEGMENTS) {
            val x0 = sky.shotX - tx * s
            val y0 = sky.shotY - ty * s
            drawLine(STAR_SHOT, Offset(x0, y0), Offset(x0 - tx, y0 - ty), strokeWidth = 1.6f * density, cap = StrokeCap.Round,
                alpha = 0.9f * k * (1f - s / SHOT_SEGMENTS.toFloat()))
        }
    }
    for (i in 0 until sky.count) drawCircle(if (sky.warm(i)) STAR_WARM else STAR_COOL, sky.radius(i), Offset(sky.x(i), sky.y(i)), alpha = sky.alphaNow(i))
}

/** Battery saver on, kept up to date while the composable is shown. */
@Composable
internal fun rememberPowerSave(): Boolean {
    val ctx = LocalContext.current
    val pm = remember(ctx) { ctx.getSystemService(PowerManager::class.java) }
    var on by remember { mutableStateOf(pm?.isPowerSaveMode == true) }
    DisposableEffect(ctx) {
        val receiver = object : BroadcastReceiver() {
            override fun onReceive(c: Context?, i: Intent?) { on = pm?.isPowerSaveMode == true }
        }
        androidx.core.content.ContextCompat.registerReceiver(ctx, receiver, IntentFilter(PowerManager.ACTION_POWER_SAVE_MODE_CHANGED), androidx.core.content.ContextCompat.RECEIVER_NOT_EXPORTED)
        onDispose { runCatching { ctx.unregisterReceiver(receiver) } }
    }
    return on
}

@Composable
private fun rememberResumed(): Boolean {
    val lifecycle = LocalLifecycleOwner.current.lifecycle
    var resumed by remember { mutableStateOf(lifecycle.currentState.isAtLeast(Lifecycle.State.RESUMED)) }
    DisposableEffect(lifecycle) {
        val observer = LifecycleEventObserver { _, _ -> resumed = lifecycle.currentState.isAtLeast(Lifecycle.State.RESUMED) }
        lifecycle.addObserver(observer)
        onDispose { lifecycle.removeObserver(observer) }
    }
    return resumed
}

/**
 * The tab's device tier (MbTier): RAM and GPU, read once per process, fixed. Weak: stars drawn once, no blur behind the after-play
 * sheet, smaller art decoded at half size. Logged once per process. Missed frames no longer change it (they rest the stars: [brake]).
 */
internal object MbTabTier {
    private var ram = -1L
    private var logged = false

    /** Shared by every star canvas: missed frames slow them all to a drift for a while (MbStarBrake), then full speed again. */
    val brake = MbStarBrake()
    /** The brake's end, as state, so every canvas recomposes when a rest starts and when it ends. */
    var brakeUntil by mutableStateOf(0L)
        private set

    fun weak(ctx: Context, gpu: String?): Boolean {
        if (ram < 0) ram = runCatching {
            val info = android.app.ActivityManager.MemoryInfo()
            ctx.getSystemService(android.app.ActivityManager::class.java)?.getMemoryInfo(info)
            info.totalMem
        }.getOrDefault(0L)
        val w = MbTier.weak(ram, gpu)
        if (!logged && gpu != null) {
            logged = true
            Log.i(MbSyncConfig.TAG, "tab tier: ${if (w) "weak" else "full"} (ram=${ram / 1_000_000} MB, gpu=$gpu, old mali=${MbTier.oldMali(gpu)})")
        }
        return w
    }

    fun jank(why: String) {
        val now = android.os.SystemClock.uptimeMillis()
        if (brake.braked(now)) return
        brake.jank(now)
        brakeUntil = brake.until
        Log.i(MbSyncConfig.TAG, "stars: slow drift for ${(brake.until - now) / 1000} s ($why); full speed again after it")
    }
}

@Composable
internal fun rememberWeakTier(): Boolean {
    val ctx = LocalContext.current
    val gpu = MbLibraryStore.device?.gpu
    return remember(gpu) { MbTabTier.weak(ctx, gpu) }
}

/** True while the stars drift slowly after missed frames; turns false by itself when that ends. */
@Composable
private fun rememberBraked(): Boolean {
    val until = MbTabTier.brakeUntil
    var braked by remember(until) { mutableStateOf(MbTabTier.brake.braked(android.os.SystemClock.uptimeMillis())) }
    LaunchedEffect(until) {
        val left = until - android.os.SystemClock.uptimeMillis()
        if (left > 0) { delay(left); braked = false }
    }
    return braked
}

/**
 * Stars over a results card or the after-play sheet's art (approved prototype, 11-13). A new pattern each time [key]
 * changes (a card opens on a game, a sheet opens). They wander and twinkle the whole time they are on screen, at 15 fps in
 * their own layer (a redraw never re-renders the card or the art), driven by the composition's frame clock; they pause when the
 * canvas is off screen, the app is not resumed, a game session runs ([running] false); battery saver, animations off and light
 * (weak) devices draw one still field. Every pause has a way back: a resume or a return to the tab starts them again (no freeze while
 * moving through tabs). Frames missed while they move, the app resumed and focused and 2 s past
 * the last change (MbMeterGate) slow them to a drift for a while (MbStarBrake, Mode.SLOW), never a frozen frame, never for good. Each change of mode is logged once with why.
 */
@Composable
internal fun StarCanvas(running: Boolean, key: Any?, spec: MbStarSky.Spec = MbStarSky.CARD, modifier: Modifier = Modifier) {
    val sky = remember(key, spec) { MbStarSky(MbStarSeed.next(), spec) }
    var tick by remember { mutableIntStateOf(0) }
    var onScreen by remember { mutableStateOf(true) }
    val resumed = rememberResumed()
    val focused = androidx.compose.ui.platform.LocalWindowInfo.current.isWindowFocused
    val powerSave = rememberPowerSave()
    val reduce = Motion.scale == 0f
    val weak = rememberWeakTier()
    val braked = rememberBraked()
    // a resume puts the canvas back on screen until its next layout says otherwise (a layout may not run on return)
    LaunchedEffect(resumed) { if (resumed) onScreen = true }
    val mode = MbStarPolicy.mode(onScreen, resumed, !running, powerSave, reduce, weak, braked)
    val why = MbStarPolicy.why(onScreen, resumed, !running, powerSave, reduce, weak, braked)
    LaunchedEffect(why, spec) { Log.i(MbSyncConfig.TAG, "stars (${if (spec === MbStarSky.CARD) "card" else "sheet"}): ${mode.name.lowercase()} - $why") }
    val view = LocalView.current
    LaunchedEffect(mode, sky) {
        if (!mode.moving) { tick++; return@LaunchedEffect }
        val slow = mode == MbStarPolicy.Mode.SLOW
        val fps = if (slow) MbStarPolicy.SLOW_FPS else MbStarSky.FPS
        val speed = if (slow) MbStarPolicy.SLOW_SPEED else 1f
        var last = withFrameNanos { it }
        while (true) {
            delay(1000L / fps)
            val now = withFrameNanos { it }
            sky.step(((now - last) / 1e9f).coerceIn(0f, 0.25f) * speed)
            last = now
            tick++
        }
    }
    val gate = remember { MbMeterGate() }
    val meter = remember { MbJankMeter() }
    // any change (stars start or stop, a new game or sheet, a resume, focus back) starts the settle time over and empties the meter
    LaunchedEffect(mode, sky, resumed, focused) {
        gate.changed(android.os.SystemClock.uptimeMillis())
        meter.reset()
    }
    // only full-speed frames count: the slow drift is what missed frames already got
    val gateState = rememberUpdatedState(Triple(mode == MbStarPolicy.Mode.MOVE, resumed, focused))
    DisposableEffect(mode.moving, view, sky) {
        val window = if (mode.moving) view.findWindow() else null
        val listener = window?.let { w ->
            val budget = (1e9 / (view.display?.refreshRate?.takeIf { it > 1f } ?: 60f)).toLong()
            android.view.Window.OnFrameMetricsAvailableListener { _, metrics, _ ->
                val (moving, res, foc) = gateState.value
                if (!gate.counts(android.os.SystemClock.uptimeMillis(), moving, res, foc)) return@OnFrameMetricsAvailableListener
                val missed = MbJankMeter.missed(metrics.getMetric(android.view.FrameMetrics.TOTAL_DURATION),
                    metrics.getMetric(android.view.FrameMetrics.UNKNOWN_DELAY_DURATION))
                if (meter.add(missed)) {
                    meter.reset()
                    MbTabTier.jank("a quarter of ${MbJankMeter.WINDOW} frames slower than a star frame (${MbJankMeter.STAR_FRAME_NS / 1_000_000} ms), ${MbJankMeter.SUSTAIN} windows in a row")
                }
            }.also { runCatching { w.addOnFrameMetricsAvailableListener(it, android.os.Handler(android.os.Looper.getMainLooper())) }.onFailure { e -> Log.w(MbSyncConfig.TAG, "stars: frame meter not added", e) } }
        }
        onDispose { if (listener != null) runCatching { window?.removeOnFrameMetricsAvailableListener(listener) } }
    }
    Canvas(
        modifier.fillMaxSize()
            .onGloballyPositioned { c ->
                val b = c.boundsInWindow()
                val visible = b.width > 0f && b.height > 0f
                if (visible != onScreen) onScreen = visible
            }
            .graphicsLayer(),
    ) {
        tick
        drawSky(sky)
    }
}

private fun android.view.View.findWindow(): android.view.Window? {
    (parent as? androidx.compose.ui.window.DialogWindowProvider)?.let { return it.window }
    var c = context
    while (c is android.content.ContextWrapper) {
        if (c is android.app.Activity) return c.window
        c = c.baseContext
    }
    return null
}

/** The amber ring that follows the pointer or a controller's focus on a card. */
internal fun Modifier.amberRing(cornerRadius: Dp, focused: Boolean, onMove: () -> Unit = {}): Modifier = composed {
    val gold = LocalPalette.current.gold
    var pos by remember { mutableStateOf<Offset?>(null) }
    val visible = pos != null || focused
    val alpha by animateFloatAsState(if (visible) 1f else 0f, Motion.tw(180), label = "amberRing")
    pointerInput(Unit) {
        awaitPointerEventScope {
            while (true) {
                val event = awaitPointerEvent(PointerEventPass.Initial)
                val change = event.changes.firstOrNull() ?: continue
                when (event.type) {
                    PointerEventType.Exit, PointerEventType.Release -> pos = null
                    else -> { pos = change.position; onMove() }
                }
            }
        }
    }.drawWithContent {
        drawContent()
        if (alpha <= 0.01f) return@drawWithContent
        val center = pos ?: Offset(size.width / 2f, 0f)
        val brush = Brush.radialGradient(
            0f to gold.copy(alpha = 0.85f), 0.45f to gold.copy(alpha = 0.22f), 0.75f to Color.Transparent,
            center = center, radius = 200.dp.toPx(),
        )
        val w = 1.5.dp.toPx()
        drawRoundRect(brush, Offset(w / 2f, w / 2f), Size(size.width - w, size.height - w), CornerRadius(cornerRadius.toPx()), style = Stroke(w), alpha = alpha)
    }
}
