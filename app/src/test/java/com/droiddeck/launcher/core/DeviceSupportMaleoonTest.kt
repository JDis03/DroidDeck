package com.droiddeck.launcher.core

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * Huawei Maleoon 910/920 (Kirin 9000WL/9010/9020/T90A; Huawei's hvgr driver, no /dev/mali0): the bridge is the only way to draw,
 * as on a Mali. A player upload (QEJK, Kirin 9010, Maleoon 910, 0.5.6) started with 'path: none for this GPU (... bridge off)',
 * 'mali bridge setting: false, in use: false', family NOT_ADRENO, /dev/mali0 absent, 'vulkan device (app): Maleoon 910';
 * the session ended with hint=vulkan_device. Xclipse and Adreno keep what they do today.
 */
class DeviceSupportMaleoonTest {
    @Test fun maleoonIsRecognisedByItsVulkanNameOrHuaweiDriver() {
        assertTrue(DeviceSupport.maleoonFor("Maleoon 910", hvgrNode = false, hvgrHal = false))
        assertTrue(DeviceSupport.maleoonFor("Maleoon 920", hvgrNode = false, hvgrHal = false))
        // the Vulkan query can fail (name unknown): Huawei's driver node or HAL still says it
        assertTrue(DeviceSupport.maleoonFor(null, hvgrNode = true, hvgrHal = false))
        assertTrue(DeviceSupport.maleoonFor(null, hvgrNode = false, hvgrHal = true))
    }

    @Test fun otherGpusAreNotMaleoon() {
        for (name in listOf("Samsung Xclipse 530", "Samsung Xclipse 940", "Mali-G720-Immortalis MC12", "PowerVR D-Series DXT-48-1536",
                "Adreno (TM) 750", null))
            assertFalse(name.toString(), DeviceSupport.maleoonFor(name, hvgrNode = false, hvgrHal = false))
    }

    @Test fun maleoonStartsWithTheBridgeOn() {
        assertTrue(DeviceSupport.bridgeDefault(adreno = false, mali = false, powervr = false, maleoon = true))
        assertTrue(DeviceSupport.bridgeOnly(mali = false, powervr = false, maleoon = true))
    }

    @Test fun maleoonWithSetupSwitchOffIsTurnedOnAnyway() {
        val only = DeviceSupport.bridgeOnly(mali = false, powervr = false, maleoon = true)
        assertTrue(DeviceSupport.vkBridgeFor(adreno = false, mali = only, switchOn = false, forceOff = false))
        assertTrue(DeviceSupport.bridgeTurnedOnFor(adreno = false, mali = only, switchOn = false, forceOff = false))
        // the hidden debugging pref still turns it off
        assertFalse(DeviceSupport.vkBridgeFor(adreno = false, mali = only, switchOn = false, forceOff = true))
    }

    @Test fun xclipseAndAdrenoUnchanged() {
        // Xclipse: neither Mali, PowerVR nor Maleoon -> bridge off by default, the Setup switch decides (as before)
        assertFalse(DeviceSupport.bridgeDefault(adreno = false, mali = false, powervr = false, maleoon = false))
        assertFalse(DeviceSupport.bridgeOnly(mali = false, powervr = false, maleoon = false))
        assertFalse(DeviceSupport.vkBridgeFor(adreno = false, mali = false, switchOn = false, forceOff = false))
        assertTrue(DeviceSupport.vkBridgeFor(adreno = false, mali = false, switchOn = true, forceOff = false))
        // Adreno never, whatever else is set
        assertFalse(DeviceSupport.bridgeDefault(adreno = true, mali = false, powervr = false, maleoon = true))
        // Mali and PowerVR: as before
        assertTrue(DeviceSupport.bridgeDefault(adreno = false, mali = true, powervr = false))
        assertTrue(DeviceSupport.bridgeDefault(adreno = false, mali = false, powervr = true))
        assertTrue(DeviceSupport.bridgeOnly(mali = true, powervr = false, maleoon = false))
        assertTrue(DeviceSupport.bridgeOnly(mali = false, powervr = true, maleoon = false))
    }
}
