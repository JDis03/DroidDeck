package com.droiddeck.launcher.session

import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class GpuMemComponentTest {
    @get:Rule val tmp = TemporaryFolder()

    private val renderD = "7f0000000000-7f0000400000 rw-s 00000000 00:05 12 /dev/dri/renderD128\n"
    private val kgsl = "7f0000000000-7f0000100000 rw-s 00000000 00:05 12 /dev/kgsl-3d0\n"

    private fun pid(proc: File, pid: String, maps: String, cmdline: String = "x") {
        val d = File(proc, pid).apply { mkdirs() }
        File(d, "maps").writeText(maps)
        File(d, "comm").writeText("x\n")
        File(d, "cmdline").writeText(cmdline)
    }

    private fun gpuFile() = File(tmp.root, "run/droiddeck-hud/gpu-mem")

    /** Mali: no /sys/class/kgsl. The old code walked every pid's maps (stalling the game); now none is read. */
    @Test fun noKglsNeverWalksMaps() {
        val proc = tmp.newFolder("proc")
        pid(proc, "100", renderD + kgsl)
        pid(proc, "200", renderD, cmdline = "Z:\\game\\NieR.exe")
        val c = GpuMemComponent(gpuFile(), tmp.root, File(tmp.root, "sys-no-kgsl").path, proc.path)
        assertEquals(true, c.prepare())
        assertEquals("0", gpuFile().readText().trim())
        c.start()
        c.stop()
    }

    /** KGSL root without page_alloc/gpumem: maps are summed, but never the game's, and a 0 pass ends the walk. */
    @Test fun mapsWalkSkipsGameAndStopsAfterZero() {
        val sys = tmp.newFolder("sys-kgsl")
        val proc = tmp.newFolder("proc")
        pid(proc, "100", kgsl)
        pid(proc, "200", kgsl + kgsl, cmdline = "Z:\\game\\NieR.exe")
        val c = GpuMemComponent(gpuFile(), tmp.root, sys.path, proc.path)
        assertEquals(true, c.prepare())
        assertEquals((1L shl 20).toString(), gpuFile().readText().trim())
    }

    @Test fun adrenoPageAllocUnchanged() {
        val sys = tmp.newFolder("sys-kgsl")
        File(sys, "page_alloc").writeText("12345\n")
        val c = GpuMemComponent(gpuFile(), tmp.root, sys.path, tmp.newFolder("proc").path)
        assertEquals(true, c.prepare())
        assertEquals("12345", gpuFile().readText().trim())
    }
}
