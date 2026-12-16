package com.droiddeck.launcher.session

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

/** A MaliBridge session never loads upstream's Mali compat implicit layer over the bridge ICD. */
class MaliCompatLayerTest {
    private fun manifest(): String {
        var dir: File? = File("").absoluteFile
        while (dir != null && !File(dir, "tools/venus/layer/VkLayer_droiddeck_mali_compat.json").isFile) dir = dir.parentFile
        return File(dir!!, "tools/venus/layer/VkLayer_droiddeck_mali_compat.json").readText()
    }

    @Test fun bridgeSessionsDisableTheLayerByTheManifestsOwnKey() {
        // org.json is a stub in plain unit tests: read the manifest's disable_environment by pattern.
        val m = Regex(""""disable_environment"\s*:\s*\{\s*"([A-Z0-9_]+)"\s*:\s*"([^"]*)"""").find(manifest())
        assertTrue("no disable_environment in the layer manifest", m != null)
        assertTrue(MaliCompatLayer.env(bridge = true).contains("${m!!.groupValues[1]}=${m.groupValues[2]}"))
        assertTrue(MaliCompatLayer.env(bridge = true).contains("DROIDDECK_MALI_COMPAT=0"))
    }

    @Test fun otherSessionsLeaveItAlone() {
        assertEquals(emptyList<String>(), MaliCompatLayer.env(bridge = false))
    }

    @Test fun theSessionServiceAddsItOnTheBridgePath() {
        var dir: File? = File("").absoluteFile
        while (dir != null && !File(dir, "app/src/main/java/com/droiddeck/launcher/session/SessionService.kt").isFile) dir = dir.parentFile
        val src = File(dir!!, "app/src/main/java/com/droiddeck/launcher/session/SessionService.kt").readText()
        val bridge = src.substringAfter("private fun startVkBridge(")
        assertTrue(bridge.substringBefore("\n    private fun ").contains("MaliCompatLayer.env(true)"))
    }
}
