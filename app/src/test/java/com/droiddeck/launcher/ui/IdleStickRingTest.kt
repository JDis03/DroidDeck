package com.droiddeck.launcher.ui

import android.graphics.Color
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

/** Ledger 52 on DroidDeck 0.7.0's input surfaces: an idle adaptive stick shows a thin ring where to touch. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34], manifest = Config.NONE)
class IdleStickRingTest {
    @Test fun idleHiddenSticksDrawTheRing() = assertTrue(InputSurfaceView.idleRing(hideWhenIdle = true, touching = false))
    @Test fun aHeldStickDrawsItselfNotTheRing() = assertFalse(InputSurfaceView.idleRing(hideWhenIdle = true, touching = true))
    @Test fun fixedSticksAreNotIdleRings() = assertFalse(InputSurfaceView.idleRing(hideWhenIdle = false, touching = false))
    @Test fun theRingIsFaintButVisible() {
        val c = InputSurfaceView.idleRingColor(Color.rgb(0x1A, 0x9F, 0xFF))
        assertEquals(90, Color.alpha(c))
        assertNotEquals(0, Color.alpha(InputSurfaceView.idleRingColor(null)))
    }
}
