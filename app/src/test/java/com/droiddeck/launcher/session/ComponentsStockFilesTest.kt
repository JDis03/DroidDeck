package com.droiddeck.launcher.session

import android.content.Context
import com.droiddeck.launcher.core.Hashes
import com.droiddeck.launcher.runtime.LinuxRuntime
import com.github.luben.zstd.ZstdOutputStream
import org.apache.commons.compress.archivers.tar.TarArchiveEntry
import org.apache.commons.compress.archivers.tar.TarArchiveOutputStream
import org.json.JSONObject
import org.junit.Assert.*
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config
import java.io.File

/** A DXVK package without d3d8.dll must not leave the Proton without its own: Proton's steampipe fixups list it. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class ComponentsStockFilesTest {
    private lateinit var context: Context
    private lateinit var proton: File
    private val dxvk = "files/lib/wine/dxvk"
    private val arches = listOf("aarch64-windows", "i386-windows")

    @Before fun setUp() {
        context = RuntimeEnvironment.getApplication()
        File(context.filesDir, "components").deleteRecursively()
        LinuxRuntime.rootDir(context).deleteRecursively()
        proton = File(LinuxRuntime.rootDir(context), "root/.local/share/Steam/steamapps/common/Proton Experimental (ARM64)")
        File(proton, "files/lib/wine").mkdirs()
        File(proton, "proton").writeText("#!/bin/sh\n")
        File(proton, "version").writeText("1790245028 experimental-11.0-20260924-arm64\n")
        for (arch in arches) for (dll in listOf("d3d8.dll", "d3d9.dll", "d3d11.dll", "dxgi.dll"))
            File(proton, "$dxvk/$arch/$dll").apply { parentFile!!.mkdirs(); writeText("stock $arch/$dll") }
    }

    @Test fun aPackageWithoutD3d8KeepsTheProtonsOwnAndTheLaunchTablePutsItBack() {
        wcp("dxvk-1.10.3.wcp", listOf("d3d9.dll", "d3d11.dll", "dxgi.dll", "d3d10core.dll"))

        ComponentsManager.swap(context, id(), "dxvk-1.10.3.wcp")

        for (arch in arches) {
            assertEquals("stock $arch/d3d8.dll", File(proton, "$dxvk/$arch/d3d8.dll").readText())
            assertEquals("dxvk-1.10.3.wcp $arch/d3d11.dll", File(proton, "$dxvk/$arch/d3d11.dll").readText())
        }
        assertTrue(File(context.filesDir, "components/originals/${id()}/experimental-11.0-20260924-arm64/dxvk.wcp").isFile)
        for (arch in arches) {
            val row = row("$dxvk/$arch/d3d8.dll")
            assertNotEquals("-", row[6])
            val source = File(LinuxRuntime.rootDir(context), row[6].removePrefix("/"))
            assertEquals("stock $arch/d3d8.dll", source.readText())
            assertEquals(Hashes.sha256(source), row[5])
        }
        assertEquals(listOf("-", "-"), row("$dxvk/aarch64-windows/d3d10.dll").subList(5, 7))
    }

    @Test fun swappingToAPackageWithLessPutsStockFilesBackAndDropsOnesTheProtonNeverHad() {
        wcp("dxvk-2.7.wcp", listOf("d3d8.dll", "d3d9.dll", "d3d10core.dll", "d3d11.dll", "dxgi.dll"))
        wcp("dxvk-1.10.3.wcp", listOf("d3d9.dll", "d3d11.dll", "dxgi.dll"))

        ComponentsManager.swap(context, id(), "dxvk-2.7.wcp")
        assertEquals("dxvk-2.7.wcp aarch64-windows/d3d8.dll", File(proton, "$dxvk/aarch64-windows/d3d8.dll").readText())
        ComponentsManager.swap(context, id(), "dxvk-1.10.3.wcp")

        for (arch in arches) {
            assertEquals("stock $arch/d3d8.dll", File(proton, "$dxvk/$arch/d3d8.dll").readText())
            assertFalse(File(proton, "$dxvk/$arch/d3d10core.dll").exists())
            assertEquals("dxvk-1.10.3.wcp $arch/d3d9.dll", File(proton, "$dxvk/$arch/d3d9.dll").readText())
        }

        ComponentsManager.restore(context, id(), "dxvk", "experimental-11.0-20260924-arm64")
        for (arch in arches) for (dll in listOf("d3d8.dll", "d3d9.dll", "d3d11.dll", "dxgi.dll"))
            assertEquals("stock $arch/$dll", File(proton, "$dxvk/$arch/$dll").readText())
    }

    @Test fun withNoSavedOriginalAFileThePackageLacksStays() {
        val target = File(proton, "$dxvk/aarch64-windows")
        wcp("dxvk-1.10.3.wcp", listOf("d3d9.dll"))
        val hashes = ComponentsManager.installFiles(context, proton, "dxvk",
            File(context.filesDir, "components/packages/dxvk-1.10.3.wcp"), stock = null)
        assertEquals("stock aarch64-windows/d3d8.dll", File(target, "d3d8.dll").readText())
        assertEquals("dxvk-1.10.3.wcp aarch64-windows/d3d9.dll", File(target, "d3d9.dll").readText())
        assertTrue(hashes.keys.none { it.endsWith("d3d8.dll") })
    }

    @Test fun aLaunchTableFromBeforeTheFixIsWrittenAgainOnce() {
        wcp("dxvk-1.10.3.wcp", listOf("d3d9.dll", "d3d11.dll", "dxgi.dll"))
        ComponentsManager.swap(context, id(), "dxvk-1.10.3.wcp")
        val table = File(LinuxRuntime.rootDir(context), "root/.local/share/droiddeck-components/desired.tsv")
        val rel = "$dxvk/aarch64-windows/d3d8.dll"
        val old = table.readLines().joinToString("") { line ->
            val f = line.split('\t')
            (if (f[4] == rel) f.take(5) + listOf("-", "-") else f).joinToString("\t") + "\n"
        }
        table.writeText(old)

        ComponentsManager.republishOnce(context)
        assertNotEquals("-", row(rel)[6])

        table.writeText(old)
        ComponentsManager.republishOnce(context)
        assertEquals(old, table.readText())
    }

    // Log-everything rule (11-16): a player's log showed a Components FEX nobody could place (Auto had put a nightly
    // into the pinned Proton between sessions; the app logs that only to logcat, outside any session). Every put/restore now leaves a
    // line in components/changes.log, which the next session prints.
    private fun changes() = File(context.filesDir, "components/changes.log").takeIf { it.isFile }?.readLines().orEmpty()

    @Test fun everySwapAndRestoreLeavesAChangesLine() {
        wcp("dxvk-1.10.3.wcp", listOf("d3d8.dll", "d3d9.dll", "d3d11.dll", "dxgi.dll"))
        ComponentsManager.swap(context, id(), "dxvk-1.10.3.wcp", auto = true)
        ComponentsManager.swap(context, id(), "dxvk-1.10.3.wcp")
        ComponentsManager.restore(context, id(), "dxvk", "experimental-11.0-20260924-arm64")
        val lines = changes()
        assertEquals(lines.joinToString("\n"), 3, lines.size)
        assertTrue(lines[0], lines[0].contains("Auto put DXVK dxvk-1.10.3.wcp into Proton Experimental (ARM64)"))
        assertTrue(lines[1], lines[1].contains("picked in Components: DXVK dxvk-1.10.3.wcp into Proton Experimental (ARM64)"))
        assertTrue(lines[2], lines[2].contains("original DXVK of Proton Experimental (ARM64) put back"))
    }

    // 12-01: the component updater moving a Proton to a newer nightly logged 'picked in Components:' (a G925 tablet: DXVK
    // DD-3.2 -> 3.2+11 at the app's start, nobody picked it); its swaps say 'Auto update:', also when one waited for a game to close.
    @Test fun theUpdatersSwapIsLoggedAsAnAutoUpdateNotAPick() {
        wcp("dxvk-1.10.3.wcp", listOf("d3d8.dll", "d3d9.dll", "d3d11.dll", "dxgi.dll"))
        ComponentsManager.swap(context, id(), "dxvk-1.10.3.wcp", updater = true)
        val lines = changes()
        assertEquals(lines.joinToString("\n"), 1, lines.size)
        assertTrue(lines[0], lines[0].contains("Auto update: DXVK dxvk-1.10.3.wcp into Proton Experimental (ARM64)"))
        assertFalse(lines[0], lines[0].contains("picked in Components"))
    }

    @Test fun aPickInComponentsIsMarkedAsMadeByHand() {
        wcp("dxvk-1.10.3.wcp", listOf("d3d8.dll", "d3d9.dll", "d3d11.dll", "dxgi.dll"))
        ComponentsManager.swap(context, id(), "dxvk-1.10.3.wcp", hand = true)
        assertTrue(ComponentsManager.activeChoices(context)[id()]!!["dxvk"]!!.hand)
        ComponentsManager.swap(context, id(), "dxvk-1.10.3.wcp", updater = true)
        assertFalse(ComponentsManager.activeChoices(context)[id()]!!["dxvk"]!!.hand)
    }

    // 12-01 (never change a player's existing pick): the update that brings the app-update rule marks every pick a player
    // already has as made by hand (picks before it carry no mark; the old rule took a hand 3.2 pick for Auto's own).
    @Test fun picksFromBeforeTheRuleAreFrozenAsHandPicks() {
        wcp("dxvk-1.10.3.wcp", listOf("d3d8.dll", "d3d9.dll", "d3d11.dll", "dxgi.dll"))
        ComponentsManager.swap(context, id(), "dxvk-1.10.3.wcp")
        assertFalse(ComponentsManager.activeChoices(context)[id()]!!["dxvk"]!!.hand)
        // MaliBridge's own per-launch pins keep their top-level state (HeapClampPin mbhc, DXVKPIN mbdx, FEX mbfex): untouched
        val f = File(context.filesDir, "components/state.json")
        val ours = mapOf("mbhc" to """{"pinned":["p1"]}""", "mbdx" to """{"pinned":["p2"]}""", "mbfex" to """{"x":1}""")
        f.writeText(org.json.JSONObject(f.readText()).apply { ours.forEach { (k, v) -> put(k, org.json.JSONObject(v)) } }.toString())
        assertEquals(1, ComponentsManager.markPicksByHand(context))
        assertTrue(ComponentsManager.activeChoices(context)[id()]!!["dxvk"]!!.hand)
        val after = org.json.JSONObject(f.readText())
        ours.forEach { (k, v) -> assertEquals(k, org.json.JSONObject(v).toString(), after.getJSONObject(k).toString()) }
    }

    @Test fun anAutoPutIsNotFrozen() {
        wcp("dxvk-1.10.3.wcp", listOf("d3d8.dll", "d3d9.dll", "d3d11.dll", "dxgi.dll"))
        ComponentsManager.swap(context, id(), "dxvk-1.10.3.wcp", auto = true)
        assertEquals(0, ComponentsManager.markPicksByHand(context))
        assertFalse(ComponentsManager.activeChoices(context)[id()]!!["dxvk"]!!.hand)
    }

    @Test fun theNextSessionPrintsTheNewChangesOnce() {
        wcp("dxvk-1.10.3.wcp", listOf("d3d8.dll", "d3d9.dll", "d3d11.dll", "dxgi.dll"))
        ComponentsManager.swap(context, id(), "dxvk-1.10.3.wcp", auto = true)
        val first = ComponentsManager.changesForSession(context)
        assertEquals(1, first.size)
        assertTrue(first[0], first[0].startsWith("components: Auto put DXVK dxvk-1.10.3.wcp into Proton Experimental (ARM64)") && first[0].endsWith("(before this session)"))
        assertTrue("printed once", ComponentsManager.changesForSession(context).isEmpty())
        ComponentsManager.restore(context, id(), "dxvk", "experimental-11.0-20260924-arm64")
        assertEquals(1, ComponentsManager.changesForSession(context).size)
    }

    private fun id() =ComponentsManager.safeName(proton.name)

    private fun row(rel: String): List<String> =
        File(LinuxRuntime.rootDir(context), "root/.local/share/droiddeck-components/desired.tsv").readLines()
            .map { it.split('\t') }.single { it[0] == "*" && it[3] == "dxvk" && it[4] == rel }

    private fun wcp(name: String, dlls: List<String>) {
        val file = File(context.filesDir, "components/packages/$name").apply { parentFile!!.mkdirs() }
        TarArchiveOutputStream(ZstdOutputStream(file.outputStream())).use { tar ->
            fun put(path: String, bytes: ByteArray) {
                tar.putArchiveEntry(TarArchiveEntry(path).apply { size = bytes.size.toLong() })
                tar.write(bytes)
                tar.closeArchiveEntry()
            }
            put("./profile.json", JSONObject().put("type", "DXVK-Linux").put("versionName", name).toString().toByteArray())
            for (arch in arches) for (dll in dlls) put("./$dxvk/$arch/$dll", "$name $arch/$dll".toByteArray())
        }
    }
}
