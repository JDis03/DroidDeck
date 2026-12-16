package com.droiddeck.launcher.agent

import android.os.Looper
import org.robolectric.RuntimeEnvironment
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.Shadows.shadowOf
import org.robolectric.annotation.Config
import java.time.Duration

/**
 * With the agent tab off (its default) the agent costs nothing while the app runs: AgentHost.refresh at app start
 * must not start the 5 s main-thread poll (lab requests, sign-in URLs, device codes, lab progress), and the
 * agent's foreground service never starts.
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class AgentIdleTest {
    @Test fun tabOffMeansNoPollAndNoService() {
        val app = RuntimeEnvironment.getApplication()
        assertFalse(AgentTab.visible)
        AgentHost.refresh(app)
        val before = AgentHost.now
        shadowOf(Looper.getMainLooper()).idleFor(Duration.ofSeconds(12))
        assertEquals("no agent poll ran with the tab off", before, AgentHost.now)
        assertEquals(null, shadowOf(app).nextStartedService)
    }
}
