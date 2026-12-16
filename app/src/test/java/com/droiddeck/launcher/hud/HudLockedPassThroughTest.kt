package com.droiddeck.launcher.hud

import android.os.Looper
import android.os.SystemClock
import android.view.MotionEvent
import android.view.View
import android.view.ViewConfiguration
import android.widget.FrameLayout
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.Shadows.shadowOf
import org.robolectric.annotation.Config
import org.robolectric.annotation.GraphicsMode
import java.time.Duration

/* A locked HUD pill swallowed taps on game buttons under it: the view is larger than what it draws (the panel's inset
 * around it), and a locked HUD kept every touch that no on-screen control took. A locked HUD now passes a touch that lands
 * outside what it draws; on the HUD itself it keeps it: a long press there is the HUD's hold (upstream #2723: collapse by default,
 * unlock when the hold is set to lock). */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33], qualifiers = "xhdpi")
@GraphicsMode(GraphicsMode.Mode.NATIVE)
class HudLockedPassThroughTest {
    private class Setup(val hud: DroidDeckHudView, val parent: FrameLayout, val reached: IntArray, val locks: MutableList<Boolean>,
        val holds: IntArray)

    private fun setup(size: String, locked: Boolean, hold: String? = null): Setup {
        val app = RuntimeEnvironment.getApplication()
        val reached = intArrayOf(0)
        val under = View(app).apply {
            setOnTouchListener { _, e -> if (e.actionMasked == MotionEvent.ACTION_DOWN) reached[0]++; true }
        }
        val hud = DroidDeckHudView(app)
        val parent = FrameLayout(app)
        parent.addView(under, FrameLayout.LayoutParams(2000, 2000))
        parent.addView(hud, FrameLayout.LayoutParams(FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT))
        hud.passesTouchAt = { _, _ -> false }   // no on-screen control under it
        val locks = ArrayList<Boolean>()
        hud.setOnLockChangedListener { locks += it }
        val holds = intArrayOf(0)
        hud.setOnHoldListener { _, _ -> holds[0]++ }
        hud.applyConfig(DroidDeckHudConfig.encode(DroidDeckHudConfig.DEFAULTS + ("hudSize" to size) +
            ("hudLocked" to if (locked) "1" else "0") + (if (hold != null) mapOf("hudHold" to hold) else emptyMap())))
        hud.showForTest(SNAPSHOT, "DXVK", 0L)
        val exactly = View.MeasureSpec.makeMeasureSpec(2000, View.MeasureSpec.EXACTLY)
        parent.measure(exactly, exactly)
        parent.layout(0, 0, 2000, 2000)
        assertTrue(hud.width > 0 && hud.height > 0)
        return Setup(hud, parent, reached, locks, holds)
    }

    private fun touch(s: Setup, x: Float, y: Float, holdMs: Long = 50L) {
        val down = SystemClock.uptimeMillis()
        MotionEvent.obtain(down, down, MotionEvent.ACTION_DOWN, x, y, 0).also { s.parent.dispatchTouchEvent(it); it.recycle() }
        shadowOf(Looper.getMainLooper()).idleFor(Duration.ofMillis(holdMs))
        MotionEvent.obtain(down, SystemClock.uptimeMillis(), MotionEvent.ACTION_UP, x, y, 0).also { s.parent.dispatchTouchEvent(it); it.recycle() }
        shadowOf(Looper.getMainLooper()).idle()
    }

    @Test fun aLockedPillPassesATapOnItsInsetToTheGame() {
        for (size in listOf("pill", "full")) {
            val s = setup(size, locked = true)
            val panel = s.hud.panelForTest()!!
            assertTrue("$size: the view is larger than its panel", panel.left > 2f && panel.top > 2f)
            touch(s, panel.left / 2f, panel.top / 2f)
            assertEquals("$size: a tap beside the locked panel reaches the game", 1, s.reached[0])
            touch(s, s.hud.width - 2f, s.hud.height - 2f)
            assertEquals("$size: so does one on its far inset", 2, s.reached[0])
            touch(s, panel.centerX(), panel.centerY())
            assertEquals("$size: a tap on the panel itself is the HUD's", 2, s.reached[0])
            touch(s, panel.centerX(), panel.centerY(), holdMs = ViewConfiguration.getLongPressTimeout() + 300L)
            assertEquals("$size: a long press on the panel is the HUD's hold (collapse by default)", 1, s.holds[0])
            assertEquals("$size: the long press is not the game's", 2, s.reached[0])
            assertEquals("$size: the default hold does not unlock", emptyList<Boolean>(), s.locks)
            val lock = setup(size, locked = true, hold = DroidDeckHudConfig.HOLD_LOCKS)
            val p = lock.hud.panelForTest()!!
            touch(lock, p.centerX(), p.centerY(), holdMs = ViewConfiguration.getLongPressTimeout() + 300L)
            assertEquals("$size: with the hold set to lock, a long press on the panel unlocks it", listOf(false), lock.locks)
            assertEquals(0, lock.reached[0])
        }
    }

    @Test fun anUnlockedPillKeepsEveryTouchOnItsView() {
        val s = setup("pill", locked = false)
        val panel = s.hud.panelForTest()!!
        touch(s, panel.left / 2f, panel.top / 2f)
        touch(s, panel.centerX(), panel.centerY())
        assertEquals(0, s.reached[0])
    }

    private companion object {
        val SNAPSHOT = HudMetrics.Snapshot(64, 52, 3302, 1050, 89, 79, 10_800_000_000L, 16_000_000_000L, 67f,
            1_800_000_000L, HudMetrics.Battery(16f, false, 79, 34, null),
            intArrayOf(91, 91, 48, 50, 48, 19, 17, 73), intArrayOf(2265, 2265, 3148, 3148, 3148, 2956, 2956, 3302),
            2_700_000_000L, 6_400_000_000L, 31_000L, 9_000L)
    }
}
