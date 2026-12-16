package com.droiddeck.launcher.hud

import android.app.Activity
import android.os.Looper
import android.view.View
import android.widget.FrameLayout
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.Robolectric
import org.robolectric.RobolectricTestRunner
import org.robolectric.Shadows.shadowOf
import org.robolectric.annotation.Config
import org.robolectric.annotation.LooperMode
import java.time.Duration

/**
 * The performance HUD is an ordinary view in the session window, so every redraw it asks for is a frame of the app's
 * own UI on the GPU. When the game's GPU work stalls for seconds (the driver holds the GPU), that UI frame cannot
 * finish; the second UI frame after it waits for it on the RenderThread and the third blocks the main thread, and any
 * touch or pad event that waits 5 s then makes Android kill the whole session ("Input dispatching timed out").
 * A HUD whose game delivers no new frames has nothing new to show after the first redraw that shows the drop, so it
 * must not keep asking for redraws while no frames come.
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33], qualifiers = "xhdpi")
@LooperMode(LooperMode.Mode.PAUSED)
class HudGpuStallRedrawTest {

    @Test fun aGameThatDeliversNoFramesForFourteenSecondsDoesNotKeepTheHudRedrawing() {
        val activity = Robolectric.buildActivity(Activity::class.java).setup().get()
        val root = FrameLayout(activity)
        activity.setContentView(root)
        val stats = FrameStats()
        var now = System.nanoTime() - 2_000_000_000L
        repeat(60) { now += 33_333_333L; stats.add(33_333_333L, now) }
        val hud = DroidDeckHudView(activity)
        hud.setFrameStats(stats)
        hud.visibility = View.VISIBLE
        root.addView(hud, FrameLayout.LayoutParams(FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT))
        val looper = shadowOf(Looper.getMainLooper())
        settle(looper, 1_000)

        // From here on the game's GPU work is stalled: no frame reaches the HUD for 14 s (the 14483 ms stall).
        var redraws = 0
        val view = shadowOf(hud)
        view.clearWasInvalidated()
        repeat(140) {
            settle(looper, 100)
            if (view.wasInvalidated()) { redraws++; view.clearWasInvalidated() }
        }
        hud.visibility = View.GONE
        settle(looper, 100)

        assertTrue("the HUD asked for $redraws redraws during 14 s without a single new game frame; " +
            "each is a UI frame that cannot finish while the GPU is stalled (at most 1 allowed: the one that shows the drop)",
            redraws <= 1)
    }

    @Test fun theHudKeepsUpdatingWhileTheGameDeliversFrames() {
        val activity = Robolectric.buildActivity(Activity::class.java).setup().get()
        val root = FrameLayout(activity)
        activity.setContentView(root)
        val stats = FrameStats()
        var last = System.nanoTime()
        stats.add(16_666_667L, last)
        val hud = DroidDeckHudView(activity)
        hud.setFrameStats(stats)
        hud.visibility = View.VISIBLE
        root.addView(hud, FrameLayout.LayoutParams(FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT))
        val looper = shadowOf(Looper.getMainLooper())
        settle(looper, 500)

        var redraws = 0
        val view = shadowOf(hud)
        view.clearWasInvalidated()
        repeat(50) {
            val now = System.nanoTime()
            stats.add(maxOf(now - last, 1L), now)
            last = now
            hud.onFrames()
            settle(looper, 100)
            if (view.wasInvalidated()) { redraws++; view.clearWasInvalidated() }
        }
        hud.visibility = View.GONE
        settle(looper, 100)

        assertTrue("the HUD redrew only $redraws times in 5 s of steady game frames (its values must keep updating)",
            redraws >= 5)
    }

    /** Advances the main looper's clock in small steps, giving the HUD's IO-thread sampling real time to come back. */
    private fun settle(looper: org.robolectric.shadows.ShadowLooper, ms: Long) {
        var left = ms
        while (left > 0) {
            val step = minOf(left, 50L)
            looper.idleFor(Duration.ofMillis(step))
            Thread.sleep(3)
            looper.idle()
            left -= step
        }
    }
}
