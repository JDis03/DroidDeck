package com.droiddeck.launcher.core

import com.droiddeck.launcher.gpu.VkBridgeComponent
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/** H91, part 3: a session the limit closed is named as such, nothing else is. */
class PhantomProcessClosedSessionTest {
    // Scrubbed tails of the players' vkbridge-server.log (a player log, a player log): the last mem line, not low.
    private val qbcsTail = sequenceOf(
        "07:57:21.381 vkbridge-server I mem: rss 450M (anon 191M file 258M shmem 0M) heap 282M fds 235 | free 5746M swap 10033M | live 169M/222",
    )
    private val xlezTail = sequenceOf(
        "03:22:13.671 vkbridge-server I mem: rss 300M (anon 120M file 170M shmem 0M) heap 150M fds 180 | free 4100M swap 6000M | live 90M/150",
    )

    @Test
    fun qbcsAndXlezAreTheLimit() {
        val killed = VkBridgeComponent.isKilledBySystem(137, stopping = false)
        assertTrue(PhantomProcessLimit.closedSession(killed, VkBridgeComponent.lowMemoryAtEnd(qbcsTail), PhantomProcessStatus.ENABLED))
        assertTrue(PhantomProcessLimit.closedSession(killed, VkBridgeComponent.lowMemoryAtEnd(xlezTail), PhantomProcessStatus.UNSET))
    }

    @Test
    fun limitOffKeepsTodaysWording() {
        // Steam-mode server kills with the monitor disabled (four player logs) are another killer.
        assertFalse(PhantomProcessLimit.closedSession(true, false, PhantomProcessStatus.DISABLED))
        assertFalse(PhantomProcessLimit.closedSession(true, false, PhantomProcessStatus.NOT_APPLICABLE))
    }

    @Test
    fun lowMemoryKeepsTheMemoryMessage() {
        assertFalse(PhantomProcessLimit.closedSession(true, true, PhantomProcessStatus.ENABLED))
    }

    @Test
    fun theAppsOwnStopIsNotTheLimit() {
        assertFalse(PhantomProcessLimit.closedSession(VkBridgeComponent.isKilledBySystem(137, stopping = true), false, PhantomProcessStatus.ENABLED))
    }

    @Test
    fun serverLogLineNamesTheLimitAndTheSwitch() {
        val note = PhantomProcessLimit.killNote(PhantomProcessStatus.ENABLED)
        assertTrue(note, note.contains("child-process limit") && note.contains("Disable child process restrictions") && note.contains("enabled"))
    }

    @Test
    fun rtlA17GuestKillWithoutTheServerFlagIsTheLimitToo() {
        // SM-A175N (Galaxy A17, Android 16), public v0.5.5.3, limit not set (a player log): events "guest.exited status 137",
        // proot.log "== proot exited with status 137 after 45337 ms", vkbridge-server.log ends "== vkbridge server exited with
        // status 137" with NO "killed by the system" line (the app's stop reached the server after proot died).
        val pxpvServerTail = sequenceOf(
            "12:26:28.438 vkbridge-server I frames: pid=19820 comm=plasma-welcome s=1.0 windows=1 n=2 fps=2.0 worst_ms=973",
            "== vkbridge server exited with status 137",
        )
        val guestKilled = VkBridgeComponent.isKilledBySystem(137, stopping = false)
        assertTrue(PhantomProcessLimit.closedSession(guestKilled, VkBridgeComponent.lowMemoryAtEnd(pxpvServerTail), PhantomProcessStatus.UNSET))
        // The same exit with the limit off (RUN 2 had it off and lived; any 137 then is another killer): today's text.
        assertFalse(PhantomProcessLimit.closedSession(guestKilled, false, PhantomProcessStatus.DISABLED))
    }

    @Test
    fun lowMemoryInAMissingServerLogIsFalse() {
        assertFalse(VkBridgeComponent.lowMemoryInLog(java.io.File("/nonexistent/vkbridge-server.log")))
    }
}
