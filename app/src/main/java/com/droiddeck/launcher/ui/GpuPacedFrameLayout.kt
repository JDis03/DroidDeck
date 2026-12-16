package com.droiddeck.launcher.ui

import android.app.Activity
import android.content.Context
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.Looper
import android.os.SystemClock
import android.util.Log
import android.view.FrameMetrics
import android.view.View
import android.view.ViewTreeObserver
import android.view.Window
import android.view.animation.AnimationUtils
import android.widget.FrameLayout
import androidx.annotation.RequiresApi

/**
 * The session window's root. Every view of the window (HUD, on-screen controls, the session menus) asks for its
 * redraws through here, and [UiFrameGate] holds a new UI frame while the RenderThread has not committed the previous
 * one (it waits there for the GPU), then replays it once. So a game GPU stall never makes the main thread wait on the
 * app's own UI frame, and input keeps flowing to the game. On a healthy device nothing is held (a UI frame commits
 * within a vsync). FrameMetrics (API 31+) only ends a hold early, never starts one. Below API 29 (no frame-commit
 * callback) it behaves like a plain FrameLayout.
 */
open class GpuPacedFrameLayout(context: Context) : FrameLayout(context) {
    // Null while FrameLayout's constructor runs (it may call requestLayout before this class's fields exist).
    private val gate: UiFrameGate? = if (Build.VERSION.SDK_INT >= 29) UiFrameGate(tracksGpu = Build.VERSION.SDK_INT >= 31) else null
    private val main: Handler? = Handler(Looper.getMainLooper())
    private val recheck = Runnable { recheckAtMs = 0L; replay(gate?.recheck(SystemClock.uptimeMillis())) }
    private var recheckAtMs = 0L
    private var metricsThread: HandlerThread? = null
    private var metricsWindow: Window? = null
    private var metricsListener: Window.OnFrameMetricsAvailableListener? = null
    // Written by the FrameMetrics thread / the main thread; together they make sure a report that lands just as a hold
    // starts is not missed (see [holdStarted]).
    @Volatile private var lastReportedVsyncMs = Long.MIN_VALUE
    @Volatile private var forwardReports = false

    private val drawListener = ViewTreeObserver.OnDrawListener {
        // Inside Choreographer's frame the animation clock is locked to the frame time, the same value FrameMetrics
        // reports as VSYNC_TIMESTAMP (both CLOCK_MONOTONIC).
        gate?.onDraw(AnimationUtils.currentAnimationTimeMillis(), SystemClock.uptimeMillis())
    }

    override fun onDescendantInvalidated(child: View, target: View) {
        val g = gate
        if (g == null || !isAttachedToWindow || width <= 0 || height <= 0) {
            super.onDescendantInvalidated(child, target)
            return
        }
        when (val r = g.request(layout = false, nowMs = SystemClock.uptimeMillis())) {
            is UiFrameGate.Request.Pass -> {
                r.registerCommit?.let(::registerCommit)
                super.onDescendantInvalidated(child, target)
            }
            is UiFrameGate.Request.Held -> holdStarted(r.recheckAtMs)
        }
    }

    override fun requestLayout() {
        val g = gate
        if (g == null || !isAttachedToWindow) {
            super.requestLayout()
            return
        }
        when (val r = g.request(layout = true, nowMs = SystemClock.uptimeMillis())) {
            is UiFrameGate.Request.Pass -> super.requestLayout()
            is UiFrameGate.Request.Held -> holdStarted(r.recheckAtMs)
        }
    }

    @RequiresApi(29)
    private fun registerCommitApi29(gen: Int) {
        viewTreeObserver.registerFrameCommitCallback { replay(gate?.onCommit(gen, SystemClock.uptimeMillis())) }
    }

    private fun registerCommit(gen: Int) {
        if (Build.VERSION.SDK_INT >= 29) registerCommitApi29(gen)
    }

    /** A redraw was held: forward FrameMetrics reports from now on, and use the newest one already in. */
    private fun holdStarted(recheckAt: Long) {
        if (metricsWindow != null && !forwardReports) {
            forwardReports = true
            val v = lastReportedVsyncMs
            if (v != Long.MIN_VALUE) replay(gate?.onGpuDone(v, SystemClock.uptimeMillis()))
        }
        if (gate?.holding == true) scheduleRecheck(recheckAt)
    }

    private fun scheduleRecheck(atMs: Long) {
        val h = main ?: return
        if (recheckAtMs != 0L && recheckAtMs <= atMs) return
        h.removeCallbacks(recheck)
        recheckAtMs = atMs
        h.postAtTime(recheck, atMs)
    }

    private fun replay(r: UiFrameGate.Replay?) {
        if (r == null) return
        forwardReports = false
        main?.removeCallbacks(recheck)
        recheckAtMs = 0L
        if (r.heldMs >= LOG_HOLD_MS || r.valve) {
            Log.i(TAG, "ui frames: held ${r.held} redraw request(s) for ${r.heldMs} ms while the previous UI frame was " +
                "not finished by the RenderThread" +
                (if (r.valve) "; drawing again without its finish (safety limit)" else "; drawing it now"))
        }
        if (r.layout) requestLayout()
        if (r.invalidate) onDescendantInvalidated(this, this)
    }

    override fun onAttachedToWindow() {
        super.onAttachedToWindow()
        val g = gate ?: return
        g.reset()
        viewTreeObserver.addOnDrawListener(drawListener)
        if (Build.VERSION.SDK_INT >= 31) startFrameMetrics()
    }

    override fun onDetachedFromWindow() {
        if (gate != null) {
            val s = gate.stats
            if (s.holds > 0) {
                Log.i(TAG, "ui frames: this window held its redraws ${s.holds} time(s) for the RenderThread, " +
                    "${s.heldMs} ms in all, longest ${s.longestMs} ms")
            }
            viewTreeObserver.removeOnDrawListener(drawListener)
            stopFrameMetrics()
            main?.removeCallbacks(recheck)
            recheckAtMs = 0L
            gate.reset()
        }
        super.onDetachedFromWindow()
    }

    @RequiresApi(31)
    private fun startFrameMetrics() {
        val window = (context as? Activity)?.window ?: return
        val thread = HandlerThread("droiddeck-ui-frames").also { it.start() }
        val h = main ?: return
        val listener = Window.OnFrameMetricsAvailableListener { _, metrics, _ ->
            val vsyncMs = metrics.getMetric(FrameMetrics.VSYNC_TIMESTAMP) / 1_000_000L
            lastReportedVsyncMs = vsyncMs
            // Only while a redraw is held: a reported frame was presented, so the RenderThread is done with it.
            if (forwardReports) h.post { replay(gate?.onGpuDone(vsyncMs, SystemClock.uptimeMillis())) }
        }
        runCatching { window.addOnFrameMetricsAvailableListener(listener, Handler(thread.looper)) }
            .onSuccess { metricsThread = thread; metricsWindow = window; metricsListener = listener }
            .onFailure { e -> thread.quitSafely(); Log.w(TAG, "ui frames: GPU completion of UI frames not followed", e) }
    }

    private fun stopFrameMetrics() {
        val w = metricsWindow; val l = metricsListener
        if (w != null && l != null) runCatching { w.removeOnFrameMetricsAvailableListener(l) }
        metricsThread?.quitSafely()
        metricsThread = null; metricsWindow = null; metricsListener = null
    }

    private companion object {
        const val TAG = "UiFrameGate"
        const val LOG_HOLD_MS = 1_000L
    }
}
