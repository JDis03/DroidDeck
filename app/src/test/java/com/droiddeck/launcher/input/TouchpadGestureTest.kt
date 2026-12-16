package com.droiddeck.launcher.input

import android.view.MotionEvent
import org.junit.Assert.assertEquals
import org.junit.Test

/**
 * GitHub #102 (Galaxy Tab S10+, Android 16, keyboard cover touchpad): multi-finger touchpad gestures did nothing useful.
 * Android 14+ sends a touchpad's two-finger swipe as a fake finger drag from the mouse source (classification
 * TWO_FINGER_SWIPE: ACTION_DOWN, ACTION_MOVE..., ACTION_UP, the finger moving with the fingers), and a pinch or a
 * three-finger swipe with their own classifications. The session treated that drag as mouse motion: the cursor ran off
 * with the fingers and nothing scrolled.
 */
class TouchpadGestureTest {
    private val px = 64f   // pixels per wheel step (the view's scroll factor)

    @Test
    fun classificationPicksTheGesture() {
        assertEquals(MouseInput.TouchpadGesture.SCROLL, MouseInput.touchpadGesture(MotionEvent.CLASSIFICATION_TWO_FINGER_SWIPE))
        assertEquals(MouseInput.TouchpadGesture.OTHER, MouseInput.touchpadGesture(MotionEvent.CLASSIFICATION_PINCH))
        assertEquals(MouseInput.TouchpadGesture.OTHER, MouseInput.touchpadGesture(MouseInput.CLASSIFICATION_MULTI_FINGER_SWIPE))
        // A mouse, a one-finger touchpad move and a touchscreen stay as they were.
        assertEquals(MouseInput.TouchpadGesture.NONE, MouseInput.touchpadGesture(MotionEvent.CLASSIFICATION_NONE))
        assertEquals(MouseInput.TouchpadGesture.NONE, MouseInput.touchpadGesture(MotionEvent.CLASSIFICATION_AMBIGUOUS_GESTURE))
        assertEquals(MouseInput.TouchpadGesture.NONE, MouseInput.touchpadGesture(MotionEvent.CLASSIFICATION_DEEP_PRESS))
    }

    @Test
    fun fingersDownScrollsLikeWheelUp() {
        // Same sense as dragging content on a touchscreen: fingers moving down = content follows = wheel up (AXIS_VSCROLL > 0).
        val s = MouseInput.TouchpadSwipe(px)
        assertEquals(MouseInput.Steps(0, 0), s.onEvent(MotionEvent.ACTION_DOWN, 500f, 300f))
        assertEquals(MouseInput.Steps(0, 0), s.onEvent(MotionEvent.ACTION_MOVE, 500f, 340f))   // 40 px: under one step
        assertEquals(MouseInput.Steps(1, 0), s.onEvent(MotionEvent.ACTION_MOVE, 500f, 400f))   // 100 px total = 1 step, 36 kept
        assertEquals(MouseInput.Steps(2, 0), s.onEvent(MotionEvent.ACTION_MOVE, 500f, 492f))   // +92 -> 128 = 2 steps
        assertEquals(MouseInput.Steps(0, 0), s.onEvent(MotionEvent.ACTION_UP, 500f, 492f))
    }

    @Test
    fun fingersUpScrollsDownAndSidewaysIsHorizontal() {
        val s = MouseInput.TouchpadSwipe(px)
        s.onEvent(MotionEvent.ACTION_DOWN, 500f, 300f)
        assertEquals(MouseInput.Steps(-2, 0), s.onEvent(MotionEvent.ACTION_MOVE, 500f, 170f))
        // Fingers moving left = content moves left = scroll right (AXIS_HSCROLL > 0).
        assertEquals(MouseInput.Steps(0, 1), s.onEvent(MotionEvent.ACTION_MOVE, 430f, 170f))
        assertEquals(MouseInput.Steps(0, -1), s.onEvent(MotionEvent.ACTION_MOVE, 500f, 170f))
    }

    @Test
    fun aNewSwipeStartsFresh() {
        val s = MouseInput.TouchpadSwipe(px)
        s.onEvent(MotionEvent.ACTION_DOWN, 500f, 300f)
        s.onEvent(MotionEvent.ACTION_MOVE, 500f, 350f)   // 50 px left over
        s.onEvent(MotionEvent.ACTION_UP, 500f, 350f)
        // The next swipe starts somewhere else: no jump from the old finger position, no left-over part step.
        assertEquals(MouseInput.Steps(0, 0), s.onEvent(MotionEvent.ACTION_DOWN, 900f, 900f))
        assertEquals(MouseInput.Steps(0, 0), s.onEvent(MotionEvent.ACTION_MOVE, 900f, 920f))
        // A MOVE without a DOWN (stream joined late) only sets the start.
        val late = MouseInput.TouchpadSwipe(px)
        assertEquals(MouseInput.Steps(0, 0), late.onEvent(MotionEvent.ACTION_MOVE, 10f, 10f))
        assertEquals(MouseInput.Steps(1, 0), late.onEvent(MotionEvent.ACTION_MOVE, 10f, 80f))
    }
}
