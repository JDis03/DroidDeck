package com.droiddeck.launcher.session

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class MemoryReadoutTest {
    private val meminfo = """
        MemTotal:       11379920 kB
        MemFree:          527864 kB
        MemAvailable:    3235768 kB
        Buffers:            1024 kB
        SwapTotal:      16777212 kB
        SwapFree:       10358080 kB
    """.trimIndent()

    @Test fun memoryAndSwapInUseComeFromMeminfo() {
        val device = MemoryReadout.parseMeminfo(meminfo)!!
        assertEquals(11379920L - 3235768L, device.usedKb)
        assertEquals(16777212L - 10358080L, device.swapUsedKb)
        assertEquals("7.8", MemoryReadout.gb(device.usedKb))
        assertEquals("10.9", MemoryReadout.gb(device.totalKb))
        assertEquals(0L, MemoryReadout.parseMeminfo("MemTotal: 100 kB\nMemAvailable: 40 kB\n")!!.swapUsedKb)
        assertNull(MemoryReadout.parseMeminfo("MemTotal: 100 kB\n"))
    }

    @Test fun aProcessCountsItsResidentAnonymousAndSharedMemory() {
        val status = """
            Name:	Diablo IV.exe
            VmRSS:	 2000000 kB
            RssAnon:	 1500000 kB
            RssFile:	  400000 kB
            RssShmem:	  100000 kB
            VmSwap:	  300000 kB
        """.trimIndent()
        assertEquals(1600000L, MemoryReadout.residentKb(status))
        assertEquals(0L, MemoryReadout.residentKb("Name:\tkthreadd\n"))
    }

    @Test fun theGameIsWhatRunsInAWinePrefix() {
        fun env(vararg vars: String) = vars.joinToString("\u0000", postfix = "\u0000").toByteArray()
        assertTrue(MemoryReadout.inWinePrefix(env("HOME=/root", "WINEPREFIX=/root/pfx", "DISPLAY=:0")))
        assertTrue(MemoryReadout.inWinePrefix("WINEPREFIX=/x".toByteArray()))
        assertFalse(MemoryReadout.inWinePrefix(env("HOME=/root", "STEAM_COMPAT_DATA_PATH=/x", "MY_WINEPREFIX=/y")))
        assertFalse(MemoryReadout.inWinePrefix(ByteArray(0)))
    }

    @Test fun androidIsWhatIsLeftOfTheMemoryInUse() {
        val device = MemoryReadout.Device(totalKb = 10_000, availableKb = 3_000, swapTotalKb = 0, swapFreeKb = 0)
        assertEquals(3_000L, MemoryReadout.androidKb(device, MemoryReadout.Split(gameKb = 2_000, droiddeckKb = 1_000, gpuKb = 1_000)))
        assertEquals(4_000L, MemoryReadout.androidKb(device, MemoryReadout.Split(gameKb = 2_000, droiddeckKb = 1_000, gpuKb = null)))
        assertEquals(0L, MemoryReadout.androidKb(device, MemoryReadout.Split(gameKb = 6_000, droiddeckKb = 2_000, gpuKb = 1_000)))
    }

    @Test fun theLogLineSaysEveryPartInMegabytes() {
        val device = MemoryReadout.Device(totalKb = 11_379_920, availableKb = 1_048_576, swapTotalKb = 16_777_212, swapFreeKb = 8_388_606)
        val split = MemoryReadout.Split(gameKb = 2_097_152, droiddeckKb = 524_288, gpuKb = 3_145_728)
        assertEquals(
            "used 10089/11113 MB, available 1024 MB, swap 8191/16383 MB | game 2048, droiddeck 512, android 4457, gpu 3072 MB",
            MemoryLog.line(device, split),
        )
        assertTrue(MemoryLog.line(device, split.copy(gpuKb = null)).endsWith("gpu ? MB"))
    }
}

class MemoryReadoutSplitTest {
    @get:org.junit.Rule val tmp = org.junit.rules.TemporaryFolder()

    private fun proc(dir: java.io.File, pid: Int, ppid: Int, rssKb: Long, cmdline: String = "x", environ: String = "") {
        val d = java.io.File(dir, "$pid").apply { mkdirs() }
        java.io.File(d, "stat").writeText("$pid (p q) S $ppid 1 1 0")
        java.io.File(d, "status").writeText("Name:\tp\nRssAnon:\t $rssKb kB\nRssShmem:\t 0 kB\n")
        java.io.File(d, "cmdline").writeBytes(cmdline.replace(' ', '\u0000').toByteArray())
        java.io.File(d, "environ").writeBytes(environ.toByteArray())
    }

    @Test fun aNativeLinuxSteamGameUnderFexCountsAsGame() {
        val p = tmp.newFolder("proc1")
        proc(p, 100, 1, 1000)                                             // root: the app
        proc(p, 200, 100, 50, "proot steam")                              // steam client
        proc(p, 300, 200, 20, "reaper SteamLaunch AppId=2868840 -- x")    // game launcher
        proc(p, 400, 300, 3000, "FEXInterpreter StS2")                    // native game, no WINEPREFIX
        proc(p, 500, 400, 500, "StS2 child")
        val s = MemoryReadout.split(100, p)
        assertEquals(3520L, s.gameKb)
        assertEquals(1050L, s.droiddeckKb)
    }

    @Test fun aNonSteamWineLaunchStillCountsByItsPrefix() {
        val p = tmp.newFolder("proc2")
        proc(p, 100, 1, 1000)
        proc(p, 200, 100, 40, "bash run.sh")
        proc(p, 300, 200, 2000, "wine game.exe", "HOME=/root\u0000WINEPREFIX=/pfx\u0000")
        val s = MemoryReadout.split(100, p)
        assertEquals(2000L, s.gameKb)
        assertEquals(1040L, s.droiddeckKb)
    }

    private fun named(dir: java.io.File, pid: Int, ppid: Int, name: String, anon: Long, shmem: Long, swap: Long, cmdline: String = name) {
        val d = java.io.File(dir, "$pid").apply { mkdirs() }
        java.io.File(d, "stat").writeText("$pid ($name) S $ppid 1 1 0")
        java.io.File(d, "status").writeText("Name:\t$name\nRssAnon:\t $anon kB\nRssShmem:\t $shmem kB\nVmSwap:\t $swap kB\n")
        java.io.File(d, "cmdline").writeBytes(cmdline.replace(' ', '\u0000').toByteArray())
        java.io.File(d, "environ").writeBytes(ByteArray(0))
    }

    // A player log (Pixel 10, Steam pre-cache): 'droiddeck' rose 2.6 GB in 10 s while used rose 0.78 GB; the line could not say which
    // program held it, nor that the web helpers' shared segment was counted once per process.
    @Test fun theProgramsLineSaysWhoHoldsTheMemory() {
        val p = tmp.newFolder("proc3")
        named(p, 100, 1, "launcher.mali", 300_000, 0, 0)
        named(p, 150, 100, "vkbridge-server", 800_000, 0, 0)
        named(p, 200, 100, "steam", 80_000, 10_240, 40_960)
        named(p, 210, 200, "steamwebhelper", 200_000, 102_400, 20_480)
        named(p, 211, 210, "steamwebhelper", 100_000, 102_400, 0)
        named(p, 220, 100, "gamescope-wl", 40_960, 0, 0)
        named(p, 230, 220, "Xwayland", 30_720, 0, 0)
        named(p, 240, 200, "fossilize_repla", 400_000, 0, 0)
        named(p, 241, 200, "fossilize_repla", 400_000, 0, 0)
        named(p, 300, 200, "reaper", 1_000, 0, 0, "reaper SteamLaunch AppId=275850 -- x")
        named(p, 310, 300, "NMS.exe", 2_048_000, 0, 102_400)
        val s = MemoryReadout.split(100, p)
        assertEquals(MemoryReadout.Program(2_049_000, 0, 102_400, 2), s.programs["game"])
        assertEquals(MemoryReadout.Program(300_000, 204_800, 20_480, 2), s.programs["webhelper"])
        assertEquals(MemoryReadout.Program(800_000, 0, 0, 2), s.programs["precache"])
        assertEquals(
            "programs (MB anon/shmem/swap, processes): game 2000/0/100 (2), steam 78/10/40 (1), webhelper 292/200/20 (2), " +
                "gamescope 40/0/0 (1), Xwayland 30/0/0 (1), server 781/0/0 (1), precache 781/0/0 (2)",
            MemoryLog.programsLine(s),
        )
        // the existing line keeps its numbers (triage and the site parse it): the root counts in droiddeck, programs leave it out
        assertEquals(300_000L + 800_000 + 90_240 + 504_800 + 40_960 + 30_720 + 800_000, s.droiddeckKb)
    }
}

class MemoryReadoutGpuLiveTest {
    @get:org.junit.Rule val tmp = org.junit.rules.TemporaryFolder()

    private fun process(dir: java.io.File, pid: Int, ppid: Int, name: String, anon: Long, environ: String = "") {
        val d = java.io.File(dir, "$pid").apply { mkdirs() }
        java.io.File(d, "stat").writeText("$pid ($name) S $ppid 1 1 0")
        java.io.File(d, "status").writeText("Name:\t$name\nRssAnon:\t $anon kB\nRssShmem:\t 0 kB\nVmSwap:\t 0 kB\n")
        java.io.File(d, "cmdline").writeBytes(name.toByteArray())
        java.io.File(d, "environ").writeBytes(environ.toByteArray())
    }

    private fun tree(name: String): java.io.File {
        val p = tmp.newFolder(name)
        process(p, 100, 1, "launcher.mali", 162L * 1024)
        process(p, 200, 100, "Game.exe", 397L * 1024, environ = "WINEPREFIX=/x\u0000")
        return p
    }

    private fun live(text: String) = tmp.newFile().apply { writeText(text) }

    private val device = MemoryReadout.Device(totalKb = 11_379_920, availableKb = 11_379_920 - 7273L * 1024, swapTotalKb = 0, swapFreeKb = 0)

    // A player log (Mali): app.log 'game 397, droiddeck 162, android 6714, gpu ? MB' while the server's own line said 'live 3150M'
    // (plain 2975 + dmaheap 65 + export 110). On a G720 tablet the Mali pages are not in smaps Rss (mappings of /dev/mali0 have Rss 0),
    // so the server says its live GPU memory in a file (mem-live, next to its socket) and the app reads that.
    @Test fun gpuIsTheServersLiveMemoryFromItsFile() {
        val f = live("live_kb=${3150L * 1024} dmaheap_kb=${65L * 1024} export_kb=${110L * 1024} t=1000\n")
        val split = MemoryReadout.split(100, tree("a"), liveFile = f, nowSec = 1010.0)
        assertEquals(3150L * 1024, split.gpuKb)
        assertEquals(3564L * 1024, MemoryReadout.androidKb(device, split))
        assertEquals(
            "used 7273/11113 MB, available 3840 MB, swap 0/0 MB | game 397, droiddeck 162, android 3564, gpu 3150 MB",
            MemoryLog.line(device, split),
        )
    }

    @Test fun aMissingStaleOrBrokenFileStaysQuestionMark() {
        assertEquals(null, MemoryReadout.split(100, tree("b"), liveFile = java.io.File(tmp.root, "nope"), nowSec = 1010.0).gpuKb)
        assertEquals(null, MemoryReadout.split(100, tree("c"), liveFile = live("live_kb=5 dmaheap_kb=0 export_kb=0 t=1000\n"), nowSec = 1031.0).gpuKb)
        assertEquals(null, MemoryReadout.split(100, tree("d"), liveFile = live("garbage"), nowSec = 1010.0).gpuKb)
        assertEquals(5L, MemoryReadout.split(100, tree("e"), liveFile = live("live_kb=5 dmaheap_kb=0 export_kb=0 t=1000\n"), nowSec = 1029.0).gpuKb)
        assertEquals(null, MemoryReadout.split(100, tree("f")).gpuKb)
    }

    @Test fun parsesTheLine() {
        assertEquals(7L, MemoryReadout.parseLive("live_kb=7 dmaheap_kb=1 export_kb=2 t=44\n")?.liveKb)
        assertEquals(44.0, MemoryReadout.parseLive("live_kb=7 dmaheap_kb=1 export_kb=2 t=44\n")?.t)
        assertEquals(null, MemoryReadout.parseLive("live_kb=x t=1"))
    }
}
