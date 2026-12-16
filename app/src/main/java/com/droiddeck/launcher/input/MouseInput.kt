package com.droiddeck.launcher.input

import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent

/** How a physical mouse's buttons and wheel reach the guest. */
object MouseInput {
    const val BTN_SIDE = 0x113
    const val BTN_EXTRA = 0x114

    /**
     * The evdev button for a mouse button, or 0 when it stays with Android. The back and forward
     * side buttons go to the game only while it holds the pointer lock; otherwise Android turns
     * them into its Back key, which opens the session menu as before.
     */
    fun guestButton(actionButton: Int, pointerLocked: Boolean): Int = when (actionButton) {
        MotionEvent.BUTTON_SECONDARY -> PointerGestures.BTN_RIGHT
        MotionEvent.BUTTON_TERTIARY -> PointerGestures.BTN_MIDDLE
        MotionEvent.BUTTON_BACK -> if (pointerLocked) BTN_SIDE else 0
        MotionEvent.BUTTON_FORWARD -> if (pointerLocked) BTN_EXTRA else 0
        else -> PointerGestures.BTN_LEFT
    }

    /** Side buttons the game was sent a press for, so their release reaches it after the lock ends. */
    class SideButtons {
        private var held = 0

        fun evdev(actionButton: Int, pressed: Boolean, pointerLocked: Boolean): Int {
            val bit = when (actionButton) {
                MotionEvent.BUTTON_BACK -> 1
                MotionEvent.BUTTON_FORWARD -> 2
                else -> return guestButton(actionButton, pointerLocked)
            }
            val code = if (bit == 1) BTN_SIDE else BTN_EXTRA
            if (pressed) {
                if (!pointerLocked) return 0
                held = held or bit
                return code
            }
            if (held and bit == 0) return 0
            held = held and bit.inv()
            return code
        }
    }

    /**
     * Android adds a Back or Forward key event of its own when a mouse's side button is pressed.
     * While the game holds the pointer lock the button already went to the game, so that key is
     * dropped instead of opening the session menu.
     */
    fun dropsSideButtonKey(keyCode: Int, source: Int, pointerLocked: Boolean): Boolean {
        if (!pointerLocked) return false
        if (keyCode != KeyEvent.KEYCODE_BACK && keyCode != KeyEvent.KEYCODE_FORWARD) return false
        return isFrom(source, InputDevice.SOURCE_MOUSE) || isFrom(source, InputDevice.SOURCE_MOUSE_RELATIVE)
    }

    private fun isFrom(source: Int, wanted: Int) = source and wanted == wanted

    /**
     * Wheel steps from AXIS_VSCROLL values. High-resolution wheels and touchpads report parts of a
     * step; they add up here instead of each rounding to nothing.
     */
    class Wheel {
        private var pending = 0f

        fun steps(value: Float): Int {
            if (value == 0f || value.isNaN()) return 0
            if (pending != 0f && (pending > 0f) != (value > 0f)) pending = 0f
            pending += value
            val whole = pending.toInt()
            pending -= whole
            return whole
        }

        fun reset() { pending = 0f }
    }

    /** Whole wheel steps from one touchpad event: vertical like AXIS_VSCROLL (> 0 = up), horizontal like AXIS_HSCROLL (> 0 = right). */
    data class Steps(val vertical: Int, val horizontal: Int)

    /** MotionEvent's three-or-more-finger touchpad swipe (Android 14+); the SDK keeps this constant hidden, the value is AOSP's. */
    const val CLASSIFICATION_MULTI_FINGER_SWIPE = 4

    enum class TouchpadGesture { NONE, SCROLL, OTHER }

    /**
     * Android 14+ hands a touchpad's multi-finger gestures to apps as fake fingers from the mouse source, told apart only by
     * MotionEvent.getClassification(): a two-finger swipe is one fake finger dragged with the fingers (meant to scroll), a pinch
     * or a swipe with three or more fingers are their own gestures. Moving the pointer with them drags the cursor off (GitHub #102).
     */
    fun touchpadGesture(classification: Int): TouchpadGesture = when (classification) {
        MotionEvent.CLASSIFICATION_TWO_FINGER_SWIPE -> TouchpadGesture.SCROLL
        MotionEvent.CLASSIFICATION_PINCH, CLASSIFICATION_MULTI_FINGER_SWIPE -> TouchpadGesture.OTHER
        else -> TouchpadGesture.NONE
    }

    /**
     * A two-finger touchpad swipe as wheel steps: the fake finger's movement, [pxPerStep] pixels per step, in the sense of dragging
     * content on a touchscreen (fingers down = wheel up), the player's reverse-scrolling setting already applied by Android.
     * Part steps carry over within one swipe; a new swipe (DOWN) or its end starts from nothing.
     */
    class TouchpadSwipe(private val pxPerStep: Float) {
        private val vertical = Wheel()
        private val horizontal = Wheel()
        private var lastX = Float.NaN
        private var lastY = Float.NaN

        fun onEvent(action: Int, x: Float, y: Float): Steps {
            when (action) {
                MotionEvent.ACTION_DOWN -> { reset(); lastX = x; lastY = y }
                MotionEvent.ACTION_MOVE -> {
                    if (lastX.isNaN() || lastY.isNaN() || pxPerStep <= 0f) { lastX = x; lastY = y; return Steps(0, 0) }
                    val dx = x - lastX
                    val dy = y - lastY
                    lastX = x
                    lastY = y
                    return Steps(vertical.steps(dy / pxPerStep), horizontal.steps(-dx / pxPerStep))
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> reset()
            }
            return Steps(0, 0)
        }

        private fun reset() {
            vertical.reset(); horizontal.reset(); lastX = Float.NaN; lastY = Float.NaN
        }
    }
}
