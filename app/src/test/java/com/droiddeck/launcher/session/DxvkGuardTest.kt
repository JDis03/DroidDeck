package com.droiddeck.launcher.session

import android.content.Context
import com.droiddeck.launcher.gpu.AppVulkan
import com.droiddeck.launcher.runtime.LinuxRuntime
import com.github.luben.zstd.ZstdOutputStream
import org.apache.commons.compress.archivers.tar.TarArchiveEntry
import org.apache.commons.compress.archivers.tar.TarArchiveOutputStream
import org.json.JSONObject
import org.junit.After
import org.junit.Assert.*
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config
import java.io.File

/**
 * A DXVK the GPU cannot run is never the one a launch gets: a player log (Xclipse 530, Silksong) loaded a
 * DXVK 3.1.1 on DroidDeck-Proton 11-11.10 while the GPU has 128 bytes of push constants ('Skipping: Device does not
 * support 256 of push data', 'No adapters found'), from rows that were not the bridge's automatic pick. Per launch
 * only: the published launch table gets the newest DXVK the GPU can run plus a note the launch prints; the saved pick
 * (state.json) is untouched and back when the GPU no longer needs it.
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class DxvkGuardTest {
    private val old = ComponentsManager.DXVK_FOR_VULKAN_1_1
    private val mid = ComponentsManager.DXVK_FOR_VULKAN_1_3_NO_INT64
    private val pick = "dxvk-3.1-linux.wcp"
    private lateinit var context: Context
    private val savedProvider = ComponentsManager.dxvkCeilingFor

    private val g710 = AppVulkan(1, 1, shaderInt64 = false, maxPushConstants = 128, source = "driver")
    private val xclipse = AppVulkan(1, 3, shaderInt64 = true, maxPushConstants = 128, source = "bridge")
    private val full = AppVulkan(1, 3, shaderInt64 = true, maxPushConstants = 256, source = "bridge")

    @Before fun setUp() {
        context = RuntimeEnvironment.getApplication()
        File(context.filesDir, "components").deleteRecursively()
        LinuxRuntime.rootDir(context).deleteRecursively()
    }

    @After fun tearDown() { ComponentsManager.dxvkCeilingFor = savedProvider }

    @Test fun theCeilingFollowsTheBridgeRule() {
        assertEquals(old, ComponentsManager.dxvkCeiling(g710)?.file)
        assertEquals(mid, ComponentsManager.dxvkCeiling(xclipse)?.file)
        assertEquals(mid, ComponentsManager.dxvkCeiling(full.copy(shaderInt64 = false))?.file)
        assertNull(ComponentsManager.dxvkCeiling(full))
        assertNull(ComponentsManager.dxvkCeiling(null))
        assertTrue(ComponentsManager.dxvkCeiling(xclipse)!!.reason.contains("128 bytes of push constants"))
    }

    @Test fun versionsFromNamesAndFromTheProtonsOwnCopy() {
        assertEquals(listOf(3, 1, 0), ComponentsManager.dxvkVersion(pick))
        assertEquals(listOf(2, 7, 1), ComponentsManager.dxvkVersion("dxvk-gplasync-2.7.1-1-linux.wcp"))
        assertEquals(listOf(1, 10, 3), ComponentsManager.dxvkVersion(old))
        val dll = "MZ\u0000junk 1.2\u0000v3.1.1-134-g2cb40186c43d6170\u0000more".toByteArray(Charsets.ISO_8859_1)
        assertEquals(listOf(3, 1, 1), ComponentsManager.embeddedDxvkVersion(dll))
        assertNull(ComponentsManager.embeddedDxvkVersion("no version here".toByteArray()))
    }

    @Test fun aPickAboveTheGpuCeilingIsUsedAsPickedAndWarnedAbout() {
        // no refusal and no silent redirect; the launch gets the pick and a warning note
        proton("proton-exp")
        writePackage(pick, "DXVK 3.1")
        writePackage(mid, "DXVK 2.6.2")
        writeState("proton-exp", JSONObject().put("file", pick).put("protonVersion", "experimental-11"))
        ComponentsManager.dxvkCeilingFor = { ComponentsManager.dxvkCeiling(xclipse) }
        ComponentsManager.republish(context)
        assertTrue(table().filter { it[3] == "dxvk" }.any { it[6].contains("/dxvk-3.1-linux/") })
        assertTrue(table().filter { it[3] == "dxvk" }.none { it[6].contains("/dxvk-2.6.2-linux/") })
        val note = table().single { it[3] == "note" }
        assertTrue(note[4], note[4].contains("dxvk-3.1") && note[4].contains("128 bytes of push constants") && note[4].contains("may not run"))
        assertEquals(pick, state().getJSONObject("active").getJSONObject("proton-exp").getJSONObject("dxvk").getString("file"))
    }

    @Test fun aPickAboveTheCeilingIsWarnedAboutOnce() {
        proton("proton-exp")
        writePackage(pick, "DXVK 3.1")
        writePackage(mid, "DXVK 2.6.2")
        writeState("proton-exp", JSONObject().put("file", pick).put("protonVersion", "experimental-11"))
        ComponentsManager.dxvkCeilingFor = { ComponentsManager.dxvkCeiling(xclipse) }
        ComponentsManager.republish(context)
        val root = ReplacedNotice.load(context)
        val note = ReplacedNotice.standing(root, "*").single()
        assertEquals(Triple("dxvk-3.1-linux", "dxvk-3.1-linux", "gpu_ceiling_warn"), Triple(note.pick, note.to, note.reason))
        assertEquals(1, ReplacedNotice.untold(root).size)
        ComponentsManager.republish(context)
        assertEquals(1, ReplacedNotice.standing(ReplacedNotice.load(context), "*").size)
    }

    @Test fun aGpuThatRunsThePickKeepsIt() {
        proton("proton-exp")
        writePackage(pick, "DXVK 3.1")
        writePackage(mid, "DXVK 2.6.2")
        writeState("proton-exp", JSONObject().put("file", pick).put("protonVersion", "experimental-11"))
        ComponentsManager.dxvkCeilingFor = { ComponentsManager.dxvkCeiling(full) }
        ComponentsManager.republish(context)
        assertTrue(table().filter { it[3] == "dxvk" }.any { it[6].contains("/dxvk-3.1-linux/") })
        assertTrue(table().none { it[3] == "note" })
        assertTrue(ReplacedNotice.standing(ReplacedNotice.load(context), "*").isEmpty())
    }

    private fun table(): List<List<String>> =
        File(LinuxRuntime.rootDir(context), "root/.local/share/droiddeck-components/desired.tsv").readLines()
            .filter { it.isNotBlank() }.map { it.split('\t') }

    private fun protonDir(name: String) = File(LinuxRuntime.rootDir(context), "root/.local/share/Steam/steamapps/common/$name")

    private fun proton(name: String, version: String = "experimental-11") {
        val dir = protonDir(name)
        File(dir, "files/lib/wine").mkdirs()
        File(dir, "proton").writeText("#!/bin/sh\n")
        File(dir, "version").writeText("1 $version\n")
        File(dir, "files/lib/wine/dxvk/aarch64-windows/d3d11.dll").apply {
            parentFile!!.mkdirs()
            writeText("bundled DXVK $version")
        }
    }

    private fun state() = JSONObject(File(context.filesDir, "components/state.json").readText())

    private fun writeState(protonId: String, dxvk: JSONObject) {
        val f = File(context.filesDir, "components/state.json")
        f.parentFile!!.mkdirs()
        f.writeText(JSONObject().put("active", JSONObject().put(protonId, JSONObject().put("dxvk", dxvk)))
            .put("queued", JSONObject()).toString())
    }

    private fun writePackage(file: String, d3d11: String) {
        val dest = File(context.filesDir, "components/packages/$file")
        dest.parentFile!!.mkdirs()
        TarArchiveOutputStream(ZstdOutputStream(dest.outputStream())).use { tar ->
            fun put(name: String, bytes: ByteArray) {
                tar.putArchiveEntry(TarArchiveEntry(name).apply { size = bytes.size.toLong() })
                tar.write(bytes)
                tar.closeArchiveEntry()
            }
            put("./profile.json", JSONObject().put("type", "DXVK-Linux").put("versionName", file.removeSuffix(".wcp")).toString().toByteArray())
            put("./files/lib/wine/dxvk/aarch64-windows/d3d11.dll", d3d11.toByteArray())
        }
    }
}
