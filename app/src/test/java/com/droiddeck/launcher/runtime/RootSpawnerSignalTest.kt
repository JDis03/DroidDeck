package com.droiddeck.launcher.runtime

import com.droiddeck.launcher.core.SignalLedger
import java.io.File
import java.nio.file.Files
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Before
import org.junit.Test

/** N35: a player's Steam client ended by SIGKILL with no sender seen. A root helper's caller can ask for a signal to the
 *  helper's whole process tree (RootSpawner 'S' frames); each such signal must be noted in SignalLedger with the reason
 *  before it is sent, so a child's SIGKILL from the app is never read as 'killed by the system'. */
class RootSpawnerSignalTest {
    private val real = SignalLedger.event
    private val proc = Files.createTempDirectory("proc").toFile()
    private val sent = mutableListOf<Pair<Int, Int>>()

    private fun pid(p: Int, parent: Int, comm: String) {
        File(proc, "$p").mkdirs()
        File(proc, "$p/stat").writeText("$p ($comm) S $parent 1 1 0 -1 4194560\n")
    }

    @Before fun setUp() { SignalLedger.event = {}; SignalLedger.clear() }
    @After fun tearDown() { SignalLedger.event = real; SignalLedger.clear(); proc.deleteRecursively() }

    @Test fun aTreeSignalIsNotedInTheLedgerWithItsReasonBeforeItIsSent() {
        pid(100, 1, "proot")
        pid(101, 100, "steam")
        pid(102, 101, "steamwebhelper")
        pid(200, 1, "other")
        RootSpawner.signalTree(100, 9, "root 7: its caller asked for signal 9", proc) { p, s ->
            assertNotNull("pid $p noted before it was sent", SignalLedger.sentTo(p))
            sent += p to s
        }
        assertEquals(setOf(101 to 9, 102 to 9), sent.toSet())
        assertEquals("root 7: its caller asked for signal 9", SignalLedger.sentTo(101)?.why)
        assertEquals(9, SignalLedger.sentTo(102)?.signal)
        assertNull(SignalLedger.sentTo(200))
        assertNull(SignalLedger.sentTo(100))
    }
}
