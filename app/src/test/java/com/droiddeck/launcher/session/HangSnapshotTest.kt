package com.droiddeck.launcher.session

import java.io.File
import java.nio.file.Files
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/** DIAG-EVERYTHING R4: an in-game hang snapshot lists every thread of the game's processes with Wine's thread name, state, CPU and wchan. */
class HangSnapshotTest {
    private fun proc(root: File, pid: Int, uid: Int, cmdline: String, threads: Map<Int, Triple<String, String, String>>) {
        val p = File(root, "$pid").apply { mkdirs() }
        File(p, "status").writeText("Name:\tx\nUid:\t$uid\t$uid\t$uid\t$uid\nVmRSS:\t204800 kB\n")
        File(p, "cmdline").writeText(cmdline.replace(' ', '\u0000') + "\u0000")
        File(p, "stat").writeText("$pid (x) S 1 1 1 0 -1 0 0 0 0 0 100 20 0 0 20 0 ${threads.size} 0 0\n")
        threads.forEach { (tid, t) ->
            val d = File(p, "task/$tid").apply { mkdirs() }
            File(d, "comm").writeText(t.first + "\n")
            File(d, "stat").writeText("$tid (${t.first}) ${t.second} 1 1 1 0 -1 0 0 0 0 0 50 10 0 0 20 0 1 0 0\n")
            File(d, "wchan").writeText(t.third)
        }
    }

    // A player log (Slay the Spire black 7 min): javaw.exe 1282 MB, one thread at 220 ms of 1000, the rest asleep; nothing said
    // whether it waited on storage. Each process line now says what it read and wrote in the second between the two looks.
    @Test fun eachProcessSaysItsReadsAndWritesBetweenTheTwoLooks() {
        val root = Files.createTempDirectory("proc").toFile()
        try {
            proc(root, 100, 10123, "S:\\game\\javaw.exe -jar desktop-1.0.jar", mapOf(100 to Triple("javaw.exe", "S", "futex_wait_queue")))
            val io = File(root, "100/io")
            io.writeText("rchar: 1000000\nwchar: 5000\nsyscr: 10\nsyscw: 2\nread_bytes: 4096\nwrite_bytes: 0\ncancelled_write_bytes: 0\n")
            val first = HangSnapshot.threads(root, listOf(100))
            io.writeText("rchar: 3097152\nwchar: 5000\nsyscr: 90\nsyscw: 2\nread_bytes: 1052672\nwrite_bytes: 0\ncancelled_write_bytes: 0\n")
            val second = HangSnapshot.threads(root, listOf(100))
            val text = HangSnapshot.render(1, 60, first, second, 1000, "", beforeFirstFrame = true)
            assertTrue(text, text.contains("read 2048 KB (1024 KB from storage), wrote 0 KB in the 1000 ms"))
            // no io file readable: nothing claimed
            File(root, "100/io").delete()
            val none = HangSnapshot.render(1, 60, HangSnapshot.threads(root, listOf(100)), HangSnapshot.threads(root, listOf(100)), 1000, "")
            assertTrue(none, !none.contains(" KB in the "))
        } finally {
            root.deleteRecursively()
        }
    }

    @Test fun theGamesProcessesAndEveryThreadAreListed() {
        val root = Files.createTempDirectory("proc").toFile()
        try {
            proc(root, 100, 10123, "Z:\\games\\game.exe -dx11", mapOf(100 to Triple("game.exe", "S", "futex_wait_queue"), 101 to Triple("RenderThread", "D", "mali_kbase_wait")))
            proc(root, 200, 10123, "/usr/bin/wineserver", mapOf(200 to Triple("wineserver", "S", "do_epoll_wait")))
            proc(root, 300, 10123, "/usr/bin/steam", mapOf(300 to Triple("steam", "S", "0")))
            proc(root, 400, 999, "Z:\\other.exe", mapOf(400 to Triple("other.exe", "R", "0")))
            assertEquals(listOf(100, 200), HangSnapshot.gameProcesses(root, 10123))
            val first = HangSnapshot.threads(root, listOf(100, 200))
            val text = HangSnapshot.render(2, 24, first, first, 0, "bridge calls in flight: none")
            assertTrue(text, text.contains("No game frame for 24 s"))
            assertTrue(text, text.contains("RenderThread"))
            assertTrue(text, text.contains("[mali_kbase_wait]"))
            assertTrue(text, text.contains("game.exe -dx11"))
            assertTrue(text, text.contains("wineserver"))
            assertTrue(text, !text.contains("steam\n") && !text.contains("other.exe"))
            assertTrue(text, text.contains("bridge calls in flight: none"))
            val before = HangSnapshot.render(1, 60, first, first, 0, "", beforeFirstFrame = true)
            assertTrue(before, before.startsWith("No game frame yet, 60 s after the game started (before its first frame; snapshot 1,"))
            assertTrue(before, before.contains("RenderThread"))
            val out = HangSnapshot.write(root, 2, 24, proc = root, uid = 10123, sleepMs = 0, extra = "x")!!
            assertEquals("hang-2.txt", out.name)
        } finally {
            root.deleteRecursively()
        }
    }
}
