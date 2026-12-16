package com.droiddeck.launcher.session

import android.content.Context
import com.droiddeck.launcher.core.DeviceSupport
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

/**
 * MaliBridge has no Venus route. A player who saved "Mali (Venus): on" in an earlier build keeps that saved
 * value, but the session takes the bridge route and says so once at its start.
 * Written against reflection so the same file runs (red) on a tree that still has the Venus route.
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34], application = android.app.Application::class)
class NoVenusRouteTest {
    private val context: Context get() = RuntimeEnvironment.getApplication()
    private fun saved() = context.getSharedPreferences("session", Context.MODE_PRIVATE)

    @Before fun clear() { saved().edit().clear().commit() }

    @Test fun aSavedVenusOnStillRunsTheBridge() {
        saved().edit().putBoolean("venus", true).putBoolean("vkBridge", true).commit()
        assertTrue(DeviceSupport.vkBridge(context))
        assertTrue(DeviceSupport.canDraw(context))
        assertFalse(DeviceSupport.openDriverActive(context))
    }

    @Test fun theVenusRouteIsNotInTheApp() {
        try {
            Class.forName("com.droiddeck.launcher.session.VenusComponent")
            fail("VenusComponent is still in the app")
        } catch (_: ClassNotFoundException) {}
        val state = Class.forName("com.droiddeck.launcher.ui.FrontEndState").declaredFields.map { it.name }
        assertFalse("FrontEndState still carries venus", state.any { it.contains("venus", ignoreCase = true) })
        val actions = Class.forName("com.droiddeck.launcher.ui.FrontEndActions").declaredFields.map { it.name }
        assertFalse("FrontEndActions still has onVenus", actions.any { it.contains("venus", ignoreCase = true) })
    }

    @Test fun aSavedVenusOnGivesOneSessionLineAndKeepsTheSavedValue() {
        val line = SessionPrefs::class.java.getMethod("venusLeftoverLine", Context::class.java)
        assertNull(line.invoke(SessionPrefs, context))
        saved().edit().putBoolean("venus", true).commit()
        assertEquals("Venus route is not part of MaliBridge; the bridge is used", line.invoke(SessionPrefs, context))
        assertTrue("the saved value stays", saved().getBoolean("venus", false))
    }
}
