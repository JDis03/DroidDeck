package com.droiddeck.launcher.gpu

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/** A player log (public v0.5.6): the bridge server crashed in the GPU driver ('vkbridge server exited with status 139'),
 *  the game and Steam closed with it, and the end screen said nothing ('session end: hint=none status=134 shown=""');
 *  10 of the 13 such sent sessions in a week were a server crash. A crash is the server's own signal, never a stop. */
class VkBridgeCrashedTest {
    @Test
    fun aServerThatDiedOfItsOwnSignalCrashed() {
        assertTrue(VkBridgeComponent.crashedBySignal(128 + 11, sentByApp = false)) // SIGSEGV (status 139 in the player logs)
        assertTrue(VkBridgeComponent.crashedBySignal(128 + 6, sentByApp = false))  // SIGABRT (status 134)
        assertTrue(VkBridgeComponent.crashedBySignal(128 + 7, sentByApp = false))  // SIGBUS
        assertTrue(VkBridgeComponent.crashedBySignal(128 + 4, sentByApp = false))  // SIGILL
        assertTrue(VkBridgeComponent.crashedBySignal(128 + 8, sentByApp = false))  // SIGFPE
    }

    @Test
    fun aKillOrAStopOrAnExitIsNoCrash() {
        assertFalse(VkBridgeComponent.crashedBySignal(128 + 9, sentByApp = false)) // SIGKILL: Android's (bridge_killed hint)
        assertFalse(VkBridgeComponent.crashedBySignal(128 + 11, sentByApp = true)) // the app's own signal to that pid
        assertFalse(VkBridgeComponent.crashedBySignal(128 + 15, sentByApp = false))
        assertFalse(VkBridgeComponent.crashedBySignal(0, sentByApp = false))
        assertFalse(VkBridgeComponent.crashedBySignal(1, sentByApp = false))
    }
}
