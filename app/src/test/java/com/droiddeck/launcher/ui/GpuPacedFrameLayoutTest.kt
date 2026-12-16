package com.droiddeck.launcher.ui

import android.app.Activity
import android.os.Looper
import android.view.View
import android.view.ViewTreeObserver
import android.widget.FrameLayout
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.Robolectric
import org.robolectric.RobolectricTestRunner
import org.robolectric.Shadows.shadowOf
import org.robolectric.annotation.Config
import org.robolectric.annotation.LooperMode

/**
 * The session root holds a child's redraw while the window's previous UI frame has not been committed by the
 * RenderThread, and replays it once when the commit callback runs. (Robolectric draws in software, so the HWUI events
 * are driven by hand: the OnDraw dispatch and the frame-commit callbacks the root registered.)
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
@LooperMode(LooperMode.Mode.PAUSED)
class GpuPacedFrameLayoutTest {
    private class CountingParent(activity: Activity) : FrameLayout(activity) {
        var invalidations = 0
        override fun onDescendantInvalidated(child: View, target: View) {
            invalidations++
            super.onDescendantInvalidated(child, target)
        }
    }

    @Suppress("UNCHECKED_CAST")
    private fun runCommitCallbacks(vto: ViewTreeObserver): Int {
        val m = ViewTreeObserver::class.java.getDeclaredMethod("captureFrameCommitCallbacks").apply { isAccessible = true }
        val list = (m.invoke(vto) as? ArrayList<Runnable>) ?: return 0
        list.forEach(Runnable::run)
        return list.size
    }

    private fun dispatchOnDraw(vto: ViewTreeObserver) {
        ViewTreeObserver::class.java.getDeclaredMethod("dispatchOnDraw").apply { isAccessible = true }.invoke(vto)
    }

    @Test fun aRedrawWaitsForThePreviousFrameCommitAndIsReplayedOnce() {
        val activity = Robolectric.buildActivity(Activity::class.java).setup().get()
        val outer = CountingParent(activity)
        val root = GpuPacedFrameLayout(activity)
        val child = View(activity)
        root.addView(child, FrameLayout.LayoutParams(100, 100))
        outer.addView(root, FrameLayout.LayoutParams(800, 600))
        activity.setContentView(outer)
        val looper = shadowOf(Looper.getMainLooper())
        looper.idle()
        assertTrue(root.width > 0 && root.height > 0)
        dispatchOnDraw(root.viewTreeObserver)                   // finish whatever the setup drew
        runCommitCallbacks(root.viewTreeObserver)
        outer.invalidations = 0
        root.onDescendantInvalidated(child, child)
        assertEquals("the first redraw goes through", 1, outer.invalidations)
        root.onDescendantInvalidated(child, child)
        assertEquals("a second request before the draw merges into the same frame", 2, outer.invalidations)
        dispatchOnDraw(root.viewTreeObserver)                   // the frame is drawn; the RenderThread now waits on the GPU

        repeat(5) { root.onDescendantInvalidated(child, child) } // HUD, touch controls...
        root.requestLayout()
        looper.idleFor(java.time.Duration.ofSeconds(12))
        assertEquals("nothing reaches the window while that frame is unfinished", 2, outer.invalidations)

        assertEquals(1, runCommitCallbacks(root.viewTreeObserver))
        assertEquals("the held redraws are replayed once", 3, outer.invalidations)
        assertTrue("the held layout too", root.isLayoutRequested)
    }

    @Test fun aDrawWithNoFrameBehindItNeverHoldsTheNextRedraw() {
        val activity = Robolectric.buildActivity(Activity::class.java).setup().get()
        val outer = CountingParent(activity)
        val root = GpuPacedFrameLayout(activity)
        val child = View(activity)
        root.addView(child, FrameLayout.LayoutParams(100, 100))
        outer.addView(root, FrameLayout.LayoutParams(800, 600))
        activity.setContentView(outer)
        val looper = shadowOf(Looper.getMainLooper())
        looper.idle()
        dispatchOnDraw(root.viewTreeObserver)
        runCommitCallbacks(root.viewTreeObserver)
        // A layout-only traversal: OnDraw fires, HWUI gets no frame, so no commit and no FrameMetrics report come.
        root.requestLayout()
        dispatchOnDraw(root.viewTreeObserver)
        looper.idleFor(java.time.Duration.ofMillis(479))
        outer.invalidations = 0
        root.onDescendantInvalidated(child, child)              // the next tab tap
        assertEquals("the redraw reaches the window at once", 1, outer.invalidations)
    }
}
