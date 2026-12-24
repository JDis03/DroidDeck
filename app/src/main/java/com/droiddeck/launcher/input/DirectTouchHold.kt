package com.droiddeck.launcher.input

import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.view.MotionEvent
import kotlin.math.abs

class DirectTouchHold(
    private val slopPx: Float,
    private val listener: PointerGestures.Listener,
    private val touch: Touch,
) {
    interface Touch {
        fun down(pointerId: Int, x: Float, y: Float)
        fun move(pointerId: Int, x: Float, y: Float)
        fun up(pointerId: Int, x: Float, y: Float)
        fun cancel()
    }

    private val handler = Handler(Looper.getMainLooper())
    private var downX = 0f
    private var downY = 0f
    private var downId = 0
    private var delayMs = 0L
    private var holdBehavior = TouchGestureConfig.MOUSE_BEHAVIOR_CLICK
    private var forwarded = false
    private var forwardedAt = 0L
    private var held = false
    private var pressing = false
    private var upX = 0f
    private var upY = 0f
    private var liftId = 0
    private var liftPending = false
    /**
     * Nexus: only the first finger reaches the game. gamescope p19 (MaliBridge's pack) lacks DroidDeck's patch 0134: in its
     * click touch modes every finger presses the emulated button and the first lift releases it once, so a second finger
     * left the click held for good (in WoW: camera mode, cursor locked, every swipe turned into looking). The session sets
     * this where gamescope emulates a mouse (no Steam, see droiddeck-session --default-touch-mode).
     */
    var firstFingerOnly = false
    private var firstLifted = false
    private val lift = Runnable {
        liftPending = false
        if (forwarded) {
            touch.up(liftId, upX, upY)
            forwarded = false
        }
    }
    private val release = Runnable {
        if (pressing) listener.onButton(PointerGestures.BTN_RIGHT, false, downX, downY)
        pressing = false
    }
    private val hold = Runnable {
        held = true
        listener.onLongPress()
        listener.onButton(PointerGestures.BTN_RIGHT, true, downX, downY)
        pressing = true
        if (holdBehavior != TouchGestureConfig.MOUSE_BEHAVIOR_HOLD) handler.postDelayed(release, 50L)
    }

    fun configure(config: TouchGestureConfig) {
        cancel()
        delayMs = config.longPressDelay.toLong().coerceAtLeast(1L)
        holdBehavior = config.directHoldBehavior
    }

    fun cancel() {
        handler.removeCallbacks(hold)
        handler.removeCallbacks(release)
        handler.removeCallbacks(lift)
        liftPending = false
        release.run()
        if (forwarded) touch.cancel()
        forwarded = false
        held = false
    }

    fun cancelPendingHold() {
        handler.removeCallbacks(hold)
    }

    fun cancelTouch() {
        handler.removeCallbacks(hold)
        handler.removeCallbacks(lift)
        liftPending = false
        if (forwarded) touch.cancel()
        forwarded = false
    }

    fun onTouch(event: MotionEvent): Boolean {
        if (event.actionMasked == MotionEvent.ACTION_DOWN) {
            if (liftPending) {
                handler.removeCallbacks(lift)
                lift.run()
            }
            cancel()
            downX = event.x
            downY = event.y
            downId = event.getPointerId(0)
            firstLifted = false
            if (holdBehavior == TouchGestureConfig.MOUSE_BEHAVIOR_NONE) forwardDown()
            else handler.postDelayed(hold, delayMs)
            return true
        }
        if (held) {
            when (event.actionMasked) {
                MotionEvent.ACTION_UP -> { release.run(); held = false }
                MotionEvent.ACTION_CANCEL -> cancel()
            }
            return true
        }
        when (event.actionMasked) {
            MotionEvent.ACTION_POINTER_DOWN -> {
                handler.removeCallbacks(hold)
                if (!forwarded && !firstLifted) forwardDown()
                val index = event.actionIndex
                if (!firstFingerOnly) touch.down(event.getPointerId(index), event.getX(index), event.getY(index))
            }
            MotionEvent.ACTION_MOVE -> {
                if (!forwarded && !firstLifted && (event.pointerCount > 1 ||
                        abs(event.x - downX) > slopPx || abs(event.y - downY) > slopPx)) {
                    handler.removeCallbacks(hold)
                    forwardDown()
                }
                if (forwarded) for (index in 0 until event.pointerCount) {
                    val id = event.getPointerId(index)
                    if (!firstFingerOnly || id == downId) touch.move(id, event.getX(index), event.getY(index))
                }
            }
            MotionEvent.ACTION_POINTER_UP -> {
                val index = event.actionIndex
                val id = event.getPointerId(index)
                if (!firstFingerOnly) touch.up(id, event.getX(index), event.getY(index))
                else if (id == downId && forwarded) {
                    touch.up(id, event.getX(index), event.getY(index))
                    forwarded = false
                    firstLifted = true
                }
            }
            MotionEvent.ACTION_UP -> {
                handler.removeCallbacks(hold)
                if (firstFingerOnly && firstLifted) return true
                if (!forwarded) forwardDown()
                upX = event.x
                upY = event.y
                liftId = event.getPointerId(event.actionIndex)
                val wait = MIN_PRESS_MS - (SystemClock.uptimeMillis() - forwardedAt)
                if (wait > 0L) {
                    liftPending = true
                    handler.postDelayed(lift, wait)
                } else lift.run()
            }
            MotionEvent.ACTION_CANCEL -> cancel()
        }
        return true
    }

    private fun forwardDown() {
        touch.down(downId, downX, downY)
        forwarded = true
        forwardedAt = SystemClock.uptimeMillis()
    }

    private companion object {
        const val MIN_PRESS_MS = 50L
    }
}
