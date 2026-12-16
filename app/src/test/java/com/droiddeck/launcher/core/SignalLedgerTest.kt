package com.droiddeck.launcher.core

import java.io.File
import java.nio.file.Files
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

/** LOG-DESIGN G5/G16 (a player log: the app's own SIGKILL to the server was logged as "killed by the system"). */
class SignalLedgerTest {
    private val noted = mutableListOf<SignalLedger.Sent>()
    private val real = SignalLedger.event
    private val root = Files.createTempDirectory("ledger").toFile()

    @Before fun quiet() { SignalLedger.event = { noted += it } }
    @After fun restore() { SignalLedger.event = real; SignalLedger.clear(); root.deleteRecursively() }

    @Test fun aSignalTheAppSentIsNotedBeforeItIsSentAndFoundByPid() {
        SignalLedger.note(4242, 9, "session teardown")
        assertEquals("session teardown", SignalLedger.sentTo(4242)!!.why)
        assertEquals(1, noted.size)
        assertNull(SignalLedger.sentTo(4243))
        assertNull(SignalLedger.note(0, 9, "no pid"))
        assertTrue(com.droiddeck.launcher.gpu.VkBridgeComponent.isKilledBySystem(137, stopping = SignalLedger.sentTo(4243) != null))
        assertTrue(!com.droiddeck.launcher.gpu.VkBridgeComponent.isKilledBySystem(137, stopping = SignalLedger.sentTo(4242) != null))
    }

    @Test fun anUnexplainedKillIsClassifiedFromTheFactsTheAppCanSee() {
        val oom = SignalLedger.classify(900, false, 3, 4, 20)
        assertTrue(oom, oom.contains("most likely the kernel's OOM killer") && oom.contains("oom_kill +1"))
        val low = SignalLedger.classify(400, false, 3, 3, 20)
        assertTrue(low, low.contains("memory was low") && low.contains("did not run"))
        val phantom = SignalLedger.classify(4300, false, null, null, 35)
        assertTrue(phantom, phantom.contains("not memory: Android's phantom-process limit or a vendor's background killer"))
        assertTrue(phantom, phantom.contains("not readable here") && phantom.contains("35 processes of the app"))
        assertTrue(SignalLedger.classify(4300, true, null, null, null).contains("memory was low"))
    }

    @Test fun theKernelsOomCountAndTheAppsProcessesAreReadFromProc() {
        val vmstat = File(root, "vmstat").apply { writeText("nr_free_pages 1\noom_kill 7\n") }
        assertEquals(7L, SignalLedger.oomKills(vmstat))
        assertNull(SignalLedger.oomKills(File(root, "none")))
        for ((pid, uid) in listOf(1 to 10234, 2 to 10234, 3 to 1000)) {
            File(root, "proc/$pid").apply { mkdirs() }.resolve("status").writeText("Name:\tx\nUid:\t$uid\t$uid\t$uid\t$uid\n")
        }
        assertEquals(2, SignalLedger.processesOfUid(10234, File(root, "proc")))
    }
}
