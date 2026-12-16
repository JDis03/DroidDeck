package com.droiddeck.launcher.session

import java.io.File
import java.nio.file.Files
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** LOG-DESIGN G13: at a stalled stage, what each of the app's processes was doing (fake /proc: never the PC's own). */
class StallSnapshotTest {
    private val root = Files.createTempDirectory("stall").toFile()
    private val proc = File(root, "proc")
    private val dir = File(root, "session").apply { mkdirs() }
    @After fun clean() { root.deleteRecursively() }

    private fun pid(pid: Int, comm: String, uid: Int, state: String, ticks: Long, threads: Int, rssKb: Long, wchan: String? = null) {
        val d = File(proc, pid.toString()).apply { mkdirs() }
        File(d, "status").writeText("Name:\t$comm\nUid:\t$uid\t$uid\t$uid\t$uid\nVmRSS:\t $rssKb kB\n")
        // pid (comm) state ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime stime cutime cstime prio nice threads
        File(d, "stat").writeText("$pid ($comm) $state 1 1 1 0 -1 0 0 0 0 0 ${ticks / 2} ${ticks - ticks / 2} 0 0 20 0 $threads 0 0\n")
        if (wchan != null) File(d, "wchan").writeText(wchan)
    }

    @Test fun theAppsProcessesAreListedBusiestFirstWithStateThreadsMemoryAndWhereTheySleep() {
        pid(100, "steamwebhelper", 10234, "R", 1000, 40, 512 * 1024)
        pid(200, "gamescope-wl", 10234, "S", 50, 12, 64 * 1024, "futex_wait_queue")
        pid(300, "other.app", 10999, "R", 9999, 1, 1)
        val out = StallSnapshot.write(dir, "steam_ui", 65, "1,0,0,0,0", proc, 10234, sleepMs = 0) {
            File(proc, "100/stat").writeText(File(proc, "100/stat").readText().replace(" 500 500 ", " 550 550 "))
        }!!
        assertEquals("stall-steam_ui.txt", out.name)
        val text = out.readText()
        assertTrue(text, text.contains("Stage stalled: steam_ui, 65s after Steam was started"))
        assertTrue(text, text.contains("1,0,0,0,0"))
        val lines = text.lines()
        val web = lines.indexOfFirst { it.contains("steamwebhelper") }
        val gs = lines.indexOfFirst { it.contains("gamescope-wl") }
        assertTrue(text, web in 0 until gs)
        assertTrue(lines[web], lines[web].contains("   1000 ") && lines[web].contains(" 40 ") && lines[web].contains("512"))
        assertTrue(lines[gs], lines[gs].contains("[futex_wait_queue]"))
        assertFalse(text, text.contains("other.app"))
        assertNull(StallSnapshot.write(dir, "steam_ui", 70, "", proc, 10234, sleepMs = 0))
    }

    @Test fun anUnreadableProcSaysSo() {
        val text = StallSnapshot.write(dir, "gamescope", 60, "", File(root, "none"), 10234, sleepMs = 0)!!.readText()
        assertTrue(text, text.contains("no process of the app could be read"))
    }
}
