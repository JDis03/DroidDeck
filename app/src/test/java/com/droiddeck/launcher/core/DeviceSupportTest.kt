package com.droiddeck.launcher.core

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class DeviceSupportTest {
    @Test fun runtimeDownloadAcceptsOnlyRecognizedGraphicsBackends() {
        assertTrue(DeviceSupport.graphicsAvailable(adreno = true, powerVrReady = false))
        assertTrue(DeviceSupport.graphicsAvailable(adreno = false, powerVrReady = true))
        // A PowerVR HAL without usable DRM access also reaches this unavailable case.
        assertFalse(DeviceSupport.graphicsAvailable(adreno = false, powerVrReady = false))
    }

    // MaliBridge: the bridge is usable on every non-Adreno GPU, a system Vulkan route or not (upstream #3164 also required
    // no system driver; that would hide the bridge on phones whose stock Vulkan loads).
    @Test fun bridgeServesEveryNonAdreno() {
        assertTrue(DeviceSupport.bridgeUsable(adreno = false, systemDriverReady = false))
        assertFalse(DeviceSupport.bridgeUsable(adreno = true, systemDriverReady = false))
        assertTrue(DeviceSupport.bridgeUsable(adreno = false, systemDriverReady = true))
    }
}
