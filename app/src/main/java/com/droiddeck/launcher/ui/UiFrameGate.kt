package com.droiddeck.launcher.ui

/**
 * Keeps the app's own UI from queueing frames behind an unfinished one. HWUI draws every view of a window on one
 * RenderThread; when the GPU is held by the game (a stall of seconds), the RenderThread waits in queueBuffer for the
 * previous UI frame's GPU fence ("Throttling EGL Production"), and the main thread's next draw then waits for the
 * RenderThread. An input event that waits 5 s behind that makes Android kill the session.
 *
 * So a redraw (invalidate or layout request) is held only while the last UI frame this gate let through and the window
 * drew has not been committed by the RenderThread (frame-commit callback, API 29+: it runs after the frame's
 * queueBuffer, which itself waits for the frame before it on the GPU). A held redraw is replayed once when that frame
 * commits, or when FrameMetrics (API 31+) reports it: a reported frame was presented, so the RenderThread is done with
 * it even if its commit callback got lost. A missing report never holds anything: Android fires OnDraw for traversals
 * that give HWUI no frame, and HWUI skips empty frames, and neither is ever reported. Requests made before the next
 * frame is drawn merge into that frame and are never held.
 *
 * Pure state; the view passes the clock (ms) and the frame events in. Not thread-safe: main thread only.
 */
internal class UiFrameGate(
    /** True when FrameMetrics reports UI frames (API 31+); a report then may end a hold. */
    @Suppress("unused") private val tracksGpu: Boolean,
    /** A commit that never comes (callback lost, frame never reported) stops holding after this long. */
    private val commitValveMs: Long = COMMIT_VALVE_MS,
) {
    enum class Hold { NONE, COMMIT }

    sealed class Request {
        /** Go ahead. [registerCommit] != null: register a frame-commit callback that calls [onCommit] with it. */
        data class Pass(val registerCommit: Int?) : Request()
        /** Held; call [recheck] at [recheckAtMs] (the frame's own callback or report normally releases it first). */
        data class Held(val recheckAtMs: Long) : Request()
    }

    /** What to replay after a hold: the view requests these again (they pass now). */
    data class Replay(val invalidate: Boolean, val layout: Boolean, val held: Int, val heldMs: Long, val reason: Hold, val valve: Boolean)

    /** Totals for one window, for the session log. */
    data class Stats(val holds: Int, val heldMs: Long, val longestMs: Long)

    private var generation = 0
    private var scheduled = false
    private var awaiting = false
    private var awaitVsyncMs = 0L
    private var drawAtMs = 0L
    private var commitBeforeDraw = false

    private var pendingInvalidate = false
    private var pendingLayout = false
    private var held = 0
    private var holdStartMs = 0L

    private var holds = 0
    private var heldTotalMs = 0L
    private var longestMs = 0L

    /** True while a redraw is held (the view's FrameMetrics listener only forwards reports then). */
    val holding: Boolean get() = held > 0

    val stats: Stats get() = Stats(holds, heldTotalMs, longestMs)

    fun hold(nowMs: Long): Hold {
        if (scheduled || !awaiting) return Hold.NONE
        return if (nowMs - drawAtMs >= commitValveMs) Hold.NONE else Hold.COMMIT
    }

    /**
     * A redraw request. Only invalidations start a tracked frame (they make the window dirty, so the next traversal
     * draws on HWUI and the commit callback fires); a layout request alone may end in a traversal that draws nothing.
     */
    fun request(layout: Boolean, nowMs: Long): Request {
        if (hold(nowMs) == Hold.NONE) {
            if (scheduled || layout) return Request.Pass(null)
            scheduled = true
            return Request.Pass(++generation)
        }
        if (held == 0) holdStartMs = nowMs
        held++
        if (layout) pendingLayout = true else pendingInvalidate = true
        return Request.Held(drawAtMs + commitValveMs)
    }

    /**
     * The window draws (ViewTreeObserver.OnDrawListener, before HWUI syncs it). Only a draw this gate scheduled is
     * awaited: any other draw may hand HWUI no frame at all, and nothing would ever finish it.
     */
    fun onDraw(vsyncMs: Long, nowMs: Long) {
        if (!scheduled) return
        scheduled = false
        // Its commit already came (the callback rode on an earlier HWUI frame): nothing of ours to wait for.
        awaiting = !commitBeforeDraw
        commitBeforeDraw = false
        awaitVsyncMs = vsyncMs
        drawAtMs = nowMs
    }

    fun onCommit(gen: Int, nowMs: Long): Replay? {
        if (gen == generation) {
            if (scheduled) commitBeforeDraw = true else awaiting = false
        }
        return release(nowMs)
    }

    /** FrameMetrics reported a frame whose vsync was [vsyncMs] (it was presented); frames are reported in order. */
    fun onGpuDone(vsyncMs: Long, nowMs: Long): Replay? {
        if (awaiting && !scheduled && vsyncMs >= awaitVsyncMs) awaiting = false
        return release(nowMs)
    }

    fun recheck(nowMs: Long): Replay? = release(nowMs)

    /** New window / surface: nothing of ours is in flight any more. */
    fun reset() {
        generation++
        scheduled = false; awaiting = false; commitBeforeDraw = false
        pendingInvalidate = false; pendingLayout = false; held = 0
    }

    private fun release(nowMs: Long): Replay? {
        if (held == 0 || hold(nowMs) != Hold.NONE) return null
        val heldMs = nowMs - holdStartMs
        val r = Replay(pendingInvalidate, pendingLayout, held, heldMs, Hold.COMMIT, valve = awaiting)
        holds++; heldTotalMs += heldMs; if (heldMs > longestMs) longestMs = heldMs
        pendingInvalidate = false; pendingLayout = false; held = 0
        if (awaiting) awaiting = false  // the valve let it go: stop waiting for that frame
        return r
    }

    companion object {
        const val COMMIT_VALVE_MS = 20_000L
    }
}
