package com.droiddeck.launcher.session

import com.droiddeck.launcher.gpu.AppVulkan
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/** Ledger 220 on DroidDeck 0.7.0: component auto-updates (#2156) never manage DXVK where the bridge's DXVK rule decides. */
class AutoUpdateBridgeDxvkTest {
    private val g710 = AppVulkan(1, 1, shaderInt64 = false, maxPushConstants = 128, source = "driver")
    private val full = AppVulkan(1, 3, shaderInt64 = true, maxPushConstants = 256, source = "driver")

    @Test fun anUnknownBridgeVulkanWaits() = assertTrue(ComponentsManager.leaveDxvkFor(false, bridge = true, protonDxvk = false, vk = null))
    @Test fun aVulkan11BridgePhoneKeepsItsDxvk() = assertTrue(ComponentsManager.leaveDxvkFor(false, bridge = true, protonDxvk = false, vk = g710))
    @Test fun aFullBridgePhoneFollowsUpdates() = assertFalse(ComponentsManager.leaveDxvkFor(false, bridge = true, protonDxvk = false, vk = full))
    @Test fun protonsOwnDxvkChosenFollowsUpdates() = assertFalse(ComponentsManager.leaveDxvkFor(false, bridge = true, protonDxvk = true, vk = null))
    @Test fun noBridgeFollowsUpdates() = assertFalse(ComponentsManager.leaveDxvkFor(false, bridge = false, protonDxvk = false, vk = null))
    @Test fun aForcedPackageStays() = assertTrue(ComponentsManager.leaveDxvkFor(true, bridge = false, protonDxvk = false, vk = null))
}
