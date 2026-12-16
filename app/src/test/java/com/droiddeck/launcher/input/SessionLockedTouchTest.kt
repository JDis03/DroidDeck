package com.droiddeck.launcher.input

import android.os.Looper
import android.view.InputDevice
import android.view.MotionEvent
import android.view.SurfaceView
import com.droiddeck.launcher.SessionActivity
import com.droiddeck.launcher.session.SessionPrefs
import com.droiddeck.launcher.session.SessionService
import com.droiddeck.launcher.session.SessionState
import com.droiddeck.launcher.wayland.WaylandCompositor
import java.time.Duration
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.Robolectric
import org.robolectric.RobolectricTestRunner
import org.robolectric.Shadows.shadowOf
import org.robolectric.annotation.Config
import org.robolectric.annotation.Implementation
import org.robolectric.annotation.Implements
import org.robolectric.util.ReflectionHelpers

/**
 * A finger while the game holds the pointer lock (Direct touch, Steam). Games the known-games table marks
 * "touchUnderLock" (drag-and-drop, card, puzzle games that lock the mouse for their own cursor) get the touch
 * as a touch: press, moves, lift, and a still finger is a left press at once. Every other game keeps the
 * camera swipe (#2133, #2220): a swipe turns the camera, a tap clicks where touched.
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE, shadows = [SessionLockedTouchTest.CompositorShadow::class])
class SessionLockedTouchTest {
    private lateinit var activity: SessionActivity
    private val previousSize = SessionState.outputSize
    private val previousMode = SessionState.mode
    private val previousSteamUi = SessionState.steamUi
    private val looper get() = shadowOf(Looper.getMainLooper())

    @Before fun setUp() {
        looper.idleFor(Duration.ofSeconds(2))
        activity = Robolectric.buildActivity(SessionActivity::class.java).get()
        activity.window.decorView
        activity.getSharedPreferences("session", 0).edit().clear().commit()
        activity.getSharedPreferences("touch_gestures", 0).edit().clear().commit()
        field("surfaceView", SurfaceView(activity).apply { layout(0, 0, 1000, 600) })
        SessionState.outputSize = 1000 to 600
        SessionState.mode = SessionService.MODE_STEAM
        SessionState.steamUi = null
        field("routedTouchMode", SessionPrefs.TOUCH_DIRECT)
        field("padMouseCheckedAt", android.os.SystemClock.uptimeMillis())
        field("threeFingerTap", ThreeFingerTap(8f))
        field("touchSlop", 8f)
        field("directTouchHold", DirectTouchHold(8f, ReflectionHelpers.getField(activity, "pointerListener"),
            ReflectionHelpers.getField(activity, "directTouchSink")).also { it.configure(TouchGestureConfig()) })
        CompositorShadow.clear()
    }

    @After fun tearDown() {
        looper.idle()
        SessionState.outputSize = previousSize
        SessionState.mode = previousMode
        SessionState.steamUi = previousSteamUi
    }

    /** The game in focus is [appId]; [touchGames] is what the known-games table marks "touchUnderLock". */
    private fun playing(appId: String, touchGames: Set<String>) {
        // the guards also run on a build without the table field (they pass before and after the change)
        if (touchGames.isNotEmpty() || runCatching { activity.javaClass.getDeclaredField("touchUnderLockGames") }.isSuccess)
            field("touchUnderLockGames", touchGames)
        // gestureGame is Compose state (upstream #3550 restores the game panel from it): set it through its delegate
        @Suppress("UNCHECKED_CAST")
        (ReflectionHelpers.getField<Any>(activity, "gestureGame\$delegate") as androidx.compose.runtime.MutableState<String?>).value = appId
        invoke("refreshGestureConfig")
        CompositorShadow.clear()
    }

    private fun locked(on: Boolean) = field("pointerLocked", on)

    @Test fun lockedDragInATouchGameKeepsThePress() {
        playing(ALTTL, setOf(ALTTL))
        locked(true)
        touch(MotionEvent.ACTION_DOWN, 0, 0 to 100f)
        touch(MotionEvent.ACTION_MOVE, 20, 0 to 160f)
        touch(MotionEvent.ACTION_MOVE, 40, 0 to 220f)
        touch(MotionEvent.ACTION_UP, 60, 0 to 220f)
        looper.idleFor(Duration.ofMillis(100))
        assertEquals(listOf(0, 1, 1, 2), CompositorShadow.touches.map { it.action })
        assertEquals(listOf(100f, 160f, 220f, 220f).map { InputSpace.x(it, 1000) }, CompositorShadow.touches.map { it.x })
        assertTrue("no camera motion: ${CompositorShadow.scene}", CompositorShadow.deltas().isEmpty())
    }

    @Test fun lockedHoldInATouchGameIsALeftPress() {
        playing(ALTTL, setOf(ALTTL))
        locked(true)
        touch(MotionEvent.ACTION_DOWN, 0, 0 to 100f)
        assertEquals("the touch-down goes out at once", listOf(0), CompositorShadow.touches.map { it.action })
        looper.idleFor(Duration.ofMillis(400))
        assertTrue("no right click from the hold: ${CompositorShadow.scene}", CompositorShadow.buttons().isEmpty())
        assertEquals(listOf(0), CompositorShadow.touches.map { it.action })
        touch(MotionEvent.ACTION_UP, 400, 0 to 100f)
        looper.idleFor(Duration.ofMillis(100))
        assertEquals(listOf(0, 2), CompositorShadow.touches.map { it.action })
    }

    @Test fun thePlayersOwnHoldChoiceForTheGameStays() {
        GesturePrefs.save(activity, ALTTL, TouchGestureConfig(directHoldBehavior = TouchGestureConfig.MOUSE_BEHAVIOR_CLICK))
        playing(ALTTL, setOf(ALTTL))
        locked(true)
        touch(MotionEvent.ACTION_DOWN, 0, 0 to 100f)
        assertTrue(CompositorShadow.touches.isEmpty())
        looper.idleFor(Duration.ofMillis(400))
        assertEquals(listOf(PointerGestures.BTN_RIGHT to 1), CompositorShadow.buttons().take(1))
    }

    @Test fun aGameNotMarkedKeepsTodaysHoldAndSwipe() {
        playing(STRAY, setOf(ALTTL))
        locked(true)
        touch(MotionEvent.ACTION_DOWN, 0, 0 to 100f)
        assertTrue("the hold still waits for the long press", CompositorShadow.touches.isEmpty())
        touch(MotionEvent.ACTION_MOVE, 20, 0 to 160f)
        touch(MotionEvent.ACTION_UP, 40, 0 to 160f)
        looper.idleFor(Duration.ofMillis(400))
        assertTrue(CompositorShadow.touches.isEmpty())
        assertEquals(listOf(60 * SCALE to 0), CompositorShadow.deltas())
        assertTrue(CompositorShadow.buttons().isEmpty())
    }

    @Test fun lockedSwipeTurnsTheCameraWithoutAPress() {
        playing(STRAY, emptySet())
        locked(true)
        touch(MotionEvent.ACTION_DOWN, 0, 0 to 100f)
        touch(MotionEvent.ACTION_MOVE, 20, 0 to 104f)
        touch(MotionEvent.ACTION_MOVE, 40, 0 to 160f)
        touch(MotionEvent.ACTION_MOVE, 60, 0 to 220f)
        touch(MotionEvent.ACTION_UP, 80, 0 to 220f)
        looper.idleFor(Duration.ofMillis(400))
        assertEquals("inside the slop nothing moves, then the finger's way from the touch-down",
            listOf(60 * SCALE to 0, 60 * SCALE to 0), CompositorShadow.deltas())
        assertTrue(CompositorShadow.touches.none { it.action == 0 })
        assertTrue(CompositorShadow.buttons().isEmpty())
    }

    @Test fun lockedTapStillClicksWhereTouched() {
        for (touchGames in listOf(emptySet(), setOf(STRAY))) {
            playing(STRAY, touchGames)
            locked(true)
            touch(MotionEvent.ACTION_DOWN, 0, 0 to 300f)
            touch(MotionEvent.ACTION_MOVE, 10, 0 to 303f)
            touch(MotionEvent.ACTION_UP, 30, 0 to 303f)
            looper.idleFor(Duration.ofMillis(100))
            val actions = CompositorShadow.touches.map { it.action }
            // not marked: the slop swallows the small move; marked: it reaches the game as a touch move
            assertEquals("$touchGames", if (touchGames.isEmpty()) listOf(0, 2) else listOf(0, 1, 2), actions)
            assertEquals(InputSpace.x(300f, 1000), CompositorShadow.touches.first().x)
            assertTrue(CompositorShadow.deltas().isEmpty())
        }
    }

    @Test fun swipeAnchorMovesWhenTheFirstFingerLifts() {
        playing(STRAY, emptySet())
        locked(true)
        touch(MotionEvent.ACTION_DOWN, 0, 0 to 100f)
        touch(MotionEvent.ACTION_MOVE, 20, 0 to 160f)
        touch(MotionEvent.ACTION_POINTER_DOWN or (1 shl MotionEvent.ACTION_POINTER_INDEX_SHIFT), 30, 0 to 160f, 1 to 500f)
        touch(MotionEvent.ACTION_POINTER_UP, 40, 0 to 160f, 1 to 500f)
        touch(MotionEvent.ACTION_MOVE, 50, 1 to 510f)
        touch(MotionEvent.ACTION_UP, 60, 1 to 510f)
        looper.idleFor(Duration.ofMillis(400))
        assertEquals("no camera jump to the second finger", listOf(60 * SCALE to 0, 10 * SCALE to 0), CompositorShadow.deltas())
    }

    @Test fun lockTakenMidSwipeEndsThePressInLookButKeepsItInATouchGame() {
        playing(STRAY, emptySet())
        touch(MotionEvent.ACTION_DOWN, 0, 0 to 100f)
        touch(MotionEvent.ACTION_MOVE, 20, 0 to 160f)
        locked(true)
        touch(MotionEvent.ACTION_MOVE, 40, 0 to 220f)
        touch(MotionEvent.ACTION_UP, 60, 0 to 220f)
        looper.idleFor(Duration.ofMillis(400))
        assertEquals(listOf(0, 1, 3), CompositorShadow.touches.map { it.action })
        assertEquals(listOf(60 * SCALE to 0), CompositorShadow.deltas())

        locked(false)
        playing(ALTTL, setOf(ALTTL))
        touch(MotionEvent.ACTION_DOWN, 1000, 0 to 100f)
        touch(MotionEvent.ACTION_MOVE, 1020, 0 to 160f)
        locked(true)
        touch(MotionEvent.ACTION_MOVE, 1040, 0 to 220f)
        touch(MotionEvent.ACTION_UP, 1060, 0 to 220f)
        looper.idleFor(Duration.ofMillis(100))
        assertEquals(listOf(0, 1, 1, 2), CompositorShadow.touches.map { it.action })
        assertTrue(CompositorShadow.deltas().isEmpty())
    }

    @Test fun touchpadRouteUnchangedUnderLock() {
        val pad = Pad().also { field("touchpad", TouchpadGestures(8f, it)) }
        field("routedTouchMode", SessionPrefs.TOUCH_PAD)
        playing(ALTTL, setOf(ALTTL))
        locked(true)
        touch(MotionEvent.ACTION_DOWN, 0, 0 to 100f)
        touch(MotionEvent.ACTION_MOVE, 20, 0 to 160f)
        touch(MotionEvent.ACTION_MOVE, 40, 0 to 220f)
        touch(MotionEvent.ACTION_UP, 60, 0 to 220f)
        looper.idleFor(Duration.ofMillis(400))
        assertTrue(CompositorShadow.touches.isEmpty())
        assertTrue("the touchpad moves the pointer", pad.moves.isNotEmpty())
    }

    // The game's own "Relative mouse" choice in the session menu (Controller > Latency), saved per game:
    // Off = touch under the lock, On = the camera swipe, Auto = what the known-games table says.
    private fun relativeMouse(appId: String, mode: Int) =
        GesturePrefs.save(activity, appId, TouchGestureConfig(relativeMouseMode = mode))

    @Test fun relativeMouseOffMakesAnyGameATouchGameUnderTheLock() {
        relativeMouse(STRAY, TouchGestureConfig.RELATIVE_MOUSE_OFF)
        playing(STRAY, emptySet())
        locked(true)
        touch(MotionEvent.ACTION_DOWN, 0, 0 to 100f)
        assertEquals("a still finger presses at once", listOf(0), CompositorShadow.touches.map { it.action })
        touch(MotionEvent.ACTION_MOVE, 20, 0 to 160f)
        touch(MotionEvent.ACTION_MOVE, 40, 0 to 220f)
        touch(MotionEvent.ACTION_UP, 60, 0 to 220f)
        looper.idleFor(Duration.ofMillis(400))
        assertEquals(listOf(0, 1, 1, 2), CompositorShadow.touches.map { it.action })
        assertTrue(CompositorShadow.deltas().isEmpty())
        assertTrue(CompositorShadow.buttons().isEmpty())
    }

    @Test fun relativeMouseOnKeepsTheCameraSwipeInAMarkedGame() {
        relativeMouse(ALTTL, TouchGestureConfig.RELATIVE_MOUSE_ON)
        playing(ALTTL, setOf(ALTTL))
        locked(true)
        touch(MotionEvent.ACTION_DOWN, 0, 0 to 100f)
        touch(MotionEvent.ACTION_MOVE, 20, 0 to 160f)
        touch(MotionEvent.ACTION_UP, 40, 0 to 160f)
        looper.idleFor(Duration.ofMillis(400))
        assertTrue(CompositorShadow.touches.none { it.action == 0 })
        assertEquals(listOf(60 * SCALE to 0), CompositorShadow.deltas())
    }

    @Test fun relativeMouseAutoFollowsTheTable() {
        relativeMouse(ALTTL, TouchGestureConfig.RELATIVE_MOUSE_AUTO)
        playing(ALTTL, setOf(ALTTL))
        locked(true)
        touch(MotionEvent.ACTION_DOWN, 0, 0 to 100f)
        touch(MotionEvent.ACTION_MOVE, 20, 0 to 160f)
        touch(MotionEvent.ACTION_UP, 40, 0 to 160f)
        looper.idleFor(Duration.ofMillis(100))
        assertEquals(listOf(0, 1, 2), CompositorShadow.touches.map { it.action })
        assertTrue(CompositorShadow.deltas().isEmpty())
    }

    private fun touch(action: Int, time: Long, vararg pointers: Pair<Int, Float>) {
        val properties = Array(pointers.size) { MotionEvent.PointerProperties().apply { id = pointers[it].first; toolType = MotionEvent.TOOL_TYPE_FINGER } }
        val coords = Array(pointers.size) { MotionEvent.PointerCoords().apply { x = pointers[it].second; y = 300f; pressure = 0.5f } }
        val event = MotionEvent.obtain(0, time, action, pointers.size, properties, coords, 0, 0, 1f, 1f, 6, 0, InputDevice.SOURCE_TOUCHSCREEN, 0)
        activity.onTouchEvent(event)
    }

    private class Pad : PointerGestures.Listener {
        val moves = mutableListOf<Float>()
        override fun onMove(x: Float, y: Float) { moves += x }
        override fun onButton(button: Int, pressed: Boolean, x: Float, y: Float) {}
        override fun onWheel(steps: Int) {}
        override fun onLongPress() {}
    }

    private fun field(name: String, value: Any?) = ReflectionHelpers.setField(activity, name, value)
    private fun invoke(name: String) = ReflectionHelpers.callInstanceMethod<Any?>(activity, name)

    private companion object {
        const val ALTTL = "1629520"
        const val STRAY = "1332010"
        const val SCALE = WaylandCompositor.POINTER_DELTA_SCALE
    }

    data class Touch(val action: Int, val id: Int, val x: Int, val y: Int)

    @Implements(value = WaylandCompositor::class, isInAndroidSdk = false)
    class CompositorShadow {
        companion object {
            val touches = mutableListOf<Touch>()
            val scene = mutableListOf<Triple<Int, Int, Int>>()
            fun clear() { touches.clear(); scene.clear() }
            fun deltas() = scene.filter { it.first == WaylandCompositor.SCENE_POINTER_DELTA }.map { it.second to it.third }
            fun buttons() = scene.filter { it.first == WaylandCompositor.SCENE_BUTTON }.map { it.second to it.third }
            @JvmStatic @Implementation fun __staticInitializer__() {}
            @JvmStatic @Implementation fun nativeSendTouch(action: Int, id: Int, x: Int, y: Int) { touches += Touch(action, id, x, y) }
            @JvmStatic @Implementation fun nativeSendPointer(action: Int, x: Int, y: Int) {}
            @JvmStatic @Implementation fun nativeSendSceneInput(type: Int, code: Int, value: Int) { scene += Triple(type, code, value) }
            @JvmStatic @Implementation fun nativeSendKey(code: Int, value: Int) {}
            @JvmStatic @Implementation fun nativeFocusTakesTouch(): Boolean = false
        }
    }
}
