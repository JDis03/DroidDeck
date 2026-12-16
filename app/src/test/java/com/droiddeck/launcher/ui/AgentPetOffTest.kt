package com.droiddeck.launcher.ui

import com.droiddeck.launcher.agent.AgentHost
import org.junit.Assert.assertFalse
import org.junit.Test
import org.junit.runner.RunWith
import java.io.File
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

/** MaliBridge leaves out the agent's floating pet and asks for no "display over other apps" permission. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class AgentPetOffTest {
    @Test fun thePetNeverTurnsOn() {
        val app = RuntimeEnvironment.getApplication()
        AgentHost.prefs(app).edit().putBoolean("pet", true).putBoolean("agent_pet", true).apply()
        AgentPet.set(app, true)
        assertFalse(AgentPet.enabled)
        assertFalse(AgentPet.floating)
        assertFalse(AgentPet.AVAILABLE)
    }

    @Test fun noOverlayPermission() {
        val manifest = listOf("src/main/AndroidManifest.xml", "app/src/main/AndroidManifest.xml").map(::File).first { it.isFile }
        assertFalse(manifest.readText().contains("android.permission.SYSTEM_ALERT_WINDOW"))
    }
}
