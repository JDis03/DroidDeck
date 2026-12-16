package com.droiddeck.launcher.gpu

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config
import java.io.File

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class VkBridgeStuckPipelinesTest {
    @Test
    fun lookingForTheStuckPipelinesListCreatesNoBridgeFolder() {
        val context = RuntimeEnvironment.getApplication()
        val dir = File(context.filesDir, "vkbridge-pipelines")
        dir.deleteRecursively()
        val list = VkBridgeComponent.stuckPipelines(context)
        assertEquals(File(dir, "stuck-pipelines.2"), list)
        assertFalse(list.exists())
        assertFalse(dir.exists())
    }

    @Test
    fun theListOfThisBuildWinsOverTheOneV056Wrote() {
        val context = RuntimeEnvironment.getApplication()
        val dir = File(context.filesDir, "vkbridge-pipelines")
        dir.deleteRecursively()
        dir.mkdirs()
        File(dir, "stuck-pipelines").writeText("old\n")
        assertEquals(File(dir, "stuck-pipelines"), VkBridgeComponent.stuckPipelines(context))
        File(dir, "stuck-pipelines.2").writeText("new\n")
        assertEquals(File(dir, "stuck-pipelines.2"), VkBridgeComponent.stuckPipelines(context))
        dir.deleteRecursively()
    }
}
