package com.droiddeck.launcher.session

import android.content.Context
import com.droiddeck.launcher.core.Hashes
import com.droiddeck.launcher.runtime.LinuxRuntime
import com.github.luben.zstd.Zstd
import com.github.luben.zstd.ZstdOutputStream
import org.apache.commons.compress.archivers.tar.TarArchiveEntry
import org.apache.commons.compress.archivers.tar.TarArchiveOutputStream
import org.json.JSONObject
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config
import java.io.ByteArrayInputStream
import java.io.File

/**
 * MaliBridge's DXVK for listed DX10/11 games on DroidDeck-Proton (DxvkPin): only the listed game's launch
 * gets our dxgi/d3d11/d3d10core, every other game gets the Proton's stock back by sha, any DXVK pick of the player wins, a Restore
 * never ends the pin, DD_MB_DXVK=0 / no bridge / a DXVK DroidDeck chooses itself = no rows of ours.
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class DxvkPinTest {
    private val d = "files/lib/wine/dxvk"
    private val dxgi = "$d/aarch64-windows/dxgi.dll"
    private val d3d11 = "$d/aarch64-windows/d3d11.dll"
    private val d3d10 = "$d/aarch64-windows/d3d10core.dll"
    private val d3d9 = "$d/aarch64-windows/d3d9.dll"
    private val d3d11x86 = "$d/i386-windows/d3d11.dll"
    private val ddp = "DroidDeck-Proton-11-11.10"
    private val exp = "Proton - Experimental"
    private val ours = mapOf(dxgi to "ours dxgi", d3d11 to "ours d3d11 MB lazy UAV: on (", d3d10 to "ours d3d10core")
    private lateinit var context: Context
    private var bridge = true
    private var free = true
    private var env: String? = null
    private val ow = "2357570"
    private val other = "361420"
    private val bnet = BattleNetDxvk.APP

    @Before fun setUp() {
        context = RuntimeEnvironment.getApplication()
        File(context.filesDir, "components").deleteRecursively()
        LinuxRuntime.rootDir(context).deleteRecursively()
        val assets = ours.entries.associate { (rel, body) -> "t/${rel.substringAfterLast('/')}.zst" to Zstd.compress(body.toByteArray()) }
        DxvkPin.build = DxvkPin.Build("MaliBridge-dxvk-test", "MaliBridge's DXVK (test)",
            ours.mapValues { (rel, body) -> "t/${rel.substringAfterLast('/')}.zst" to Hashes.sha256(body.toByteArray()) })
        DxvkPin.games = mapOf(ow to DxvkPin.Game("Overwatch", "less bandwidth on render targets (test)"))
        DxvkPin.openAsset = { _, path -> ByteArrayInputStream(assets.getValue(path)) }
        DxvkPin.inputs = { DxvkPin.Inputs(bridge, free, env) }
    }

    @After fun tearDown() {
        DxvkPin.build = DxvkPin.BUILD
        DxvkPin.games = DxvkPin.GAMES
        DxvkPin.inputs = null
    }

    @Test fun onlyTheListedGamesLaunchGetsOursAndTheNextOtherGameGetsTheStockBack() {
        val p = ddProton()
        valveProton()
        assertTrue(ComponentsManager.republish(context))
        val own = rows().filter { it[0] == ow && it[1] == ddp && it[3] == "dxvk" }
        for ((rel, body) in ours) assertEquals(rel, Hashes.sha256(body.toByteArray()), own.single { it[4] == rel }[5])
        assertEquals(Hashes.sha256("stock $d3d9".toByteArray()), own.single { it[4] == d3d9 }[5])  // d3d9 stays the Proton's
        assertEquals(Hashes.sha256("stock $d3d11".toByteArray()), rows().single { it[0] == "*" && it[1] == ddp && it[4] == d3d11 }[5])
        assertTrue(rows().single { it[0] == ow && it[3] == "note" }[4].startsWith("#DXVK: MaliBridge's DXVK (test) for this launch"))
        assertTrue(rows().none { it[1] == exp && it[0] == ow })
        launch(ow)
        for ((rel, body) in ours) assertEquals(rel, body, File(p, rel).readText())
        assertEquals("stock $d3d9", File(p, d3d9).readText())
        assertEquals("stock $d3d11x86", File(p, d3d11x86).readText())
        launch(other)
        for (rel in ours.keys) assertEquals(rel, "stock $rel", File(p, rel).readText())
    }

    // 12-02 (a player's log: an all-games DXVK pick left their Overwatch with none of ours): a pick for the WHOLE Proton
    // yields to MaliBridge's row for a listed game (as the vkd3d pin does), every other game keeps that pick; a pick for the game wins.
    @Test fun aDxvkPickForTheWholeProtonYieldsToOursForAListedGameAndStaysForTheRest() {
        val p = ddProton()
        val pick = "dxvk-player-pick.wcp"
        dxvkPackage(pick, "picked")
        ComponentsManager.swap(context, proton(ddp).id, pick)
        ComponentsManager.republish(context)
        val own = rows().filter { it[0] == ow && it[1] == ddp && it[3] == "dxvk" }
        for ((rel, body) in ours) assertEquals(rel, Hashes.sha256(body.toByteArray()), own.single { it[4] == rel }[5])
        assertTrue(rows().single { it[0] == ow && it[3] == "note" }[4].contains("your DXVK pick for all games stays for every other game"))
        launch(ow)
        for ((rel, body) in ours) assertEquals(rel, body, File(p, rel).readText())
        assertEquals("picked $d3d9", File(p, d3d9).readText())  // files we do not ship come from the player's pick
        launch(other)
        assertEquals("picked $d3d11", File(p, d3d11).readText())
    }

    // 12-02 (a G925 tablet's first launch): the launch note said 'state cache off' while game-env turned it on with the 1961 seed
    @Test fun theOverwatchNoteSaysTheStateCacheIsOnWithItsSeedAndLazyStorageStaysOff() {
        DxvkPin.games = DxvkPin.GAMES; DxvkPin.build = DxvkPin.BUILD  // the shipped rows (tearDown puts them back anyway)
        val n = DxvkPin.note("2357570")
        assertTrue(n, n.contains("state cache on (seed of 1961 pipelines"))
        assertTrue(n, n.contains("MB_DXVK_STATECACHE=0 for the game turns it off"))
        assertTrue(n, n.contains("lazy STORAGE off"))
        assertTrue(n, !n.contains("state cache off"))
    }

    @Test fun theShippedSeedHoldsAsManyPipelinesAsTheNoteSays() {
        // tools/linuxfs/overlay/usr/local/share/malibridge/mbsc/<appid>.mbsc: 16-byte header, then [u32 size][u32 crc][payload] records
        for ((app, game) in DxvkPin.GAMES.filter { it.value.seedPipelines > 0 }) {
            var dir = File(System.getProperty("user.dir")!!).absoluteFile
            while (!File(dir, "tools/linuxfs/overlay").isDirectory) dir = dir.parentFile!!
            val f = File(dir, "tools/linuxfs/overlay/usr/local/share/malibridge/mbsc/$app.mbsc").readBytes()
            assertEquals("MBSC", String(f, 0, 4))
            var o = 16; var n = 0
            while (o + 8 <= f.size) { o += 8 + (java.nio.ByteBuffer.wrap(f, o, 4).order(java.nio.ByteOrder.LITTLE_ENDIAN).int); n++ }
            assertEquals(f.size, o)
            assertEquals(app, game.seedPipelines, n)
        }
    }

    @Test fun aDxvkPickForTheGameWins() {
        val p = ddProton()
        val pick = "dxvk-player-pick.wcp"
        dxvkPackage(pick, "picked")
        ComponentsManager.setGameComponent(context, ow, "dxvk", pick)
        ComponentsManager.republish(context)
        assertTrue(rows().filter { it[0] == ow && it[3] == "dxvk" }.none { r -> ours.keys.any { it == r[4] } && r[5] == Hashes.sha256(ours.getValue(r[4]).toByteArray()) })
        assertTrue(rows().single { it[0] == ow && it[3] == "note" }[4].contains("your own DXVK pick"))
        launch(ow)
        assertEquals("picked $d3d11", File(p, d3d11).readText())
    }

    @Test fun aRestoreNeverEndsThePin() {
        val p = ddProton()
        val pick = "dxvk-player-pick.wcp"
        dxvkPackage(pick, "picked")
        ComponentsManager.swap(context, proton(ddp).id, pick)
        ComponentsManager.republish(context)
        ComponentsManager.restore(context, proton(ddp).id, "dxvk", ComponentsManager.safeName(ddp), player = true)
        assertEquals("stock $d3d11", File(p, d3d11).readText())
        ComponentsManager.republish(context)
        assertEquals(Hashes.sha256(ours.getValue(d3d11).toByteArray()), rows().single { it[0] == ow && it[4] == d3d11 }[5])
        launch(ow)
        assertEquals(ours.getValue(d3d11), File(p, d3d11).readText())
        launch(other)
        assertEquals("stock $d3d11", File(p, d3d11).readText())
    }

    @Test fun switchZeroNoBridgeOrADxvkDroidDeckChoosesMeanNoRowsOfOurs() {
        val p = ddProton()
        ComponentsManager.republish(context)
        launch(ow)
        env = "DD_MB_DXVK=0\n"
        ComponentsManager.republish(context)
        assertTrue(rows().none { it[0] == ow })
        launch(ow)
        assertEquals("stock $d3d11", File(p, d3d11).readText())
        env = null; bridge = false
        ComponentsManager.republish(context)
        assertTrue(rows().none { it[0] == ow })
        bridge = true; free = false
        ComponentsManager.republish(context)
        assertTrue(rows().none { it[0] == ow })
    }

    @Test fun switchOneGivesOursToEveryGameForTests() {
        val p = ddProton()
        env = "DD_MB_DXVK=1"
        ComponentsManager.republish(context)
        launch(other)
        assertEquals(ours.getValue(d3d11), File(p, d3d11).readText())
        assertEquals("stock $d3d9", File(p, d3d9).readText())
    }

    @Test fun aProtonUpdatedInPlaceNeverSavesOurDllsAsItsOriginal() {
        val p = ddProton()
        ComponentsManager.republish(context)
        launch(ow)
        File(p, "version").writeText("1 $ddp-b\n")
        ComponentsManager.republish(context)
        val original = File(context.filesDir, "components/originals/${proton(ddp).id}/${ComponentsManager.safeName("$ddp-b")}/dxvk.wcp")
        assertTrue(original.isFile)
        assertEquals("stock $d3d11", entry(original, d3d11).decodeToString())
        launch(other)
        assertEquals("stock $d3d11", File(p, d3d11).readText())
    }

    @Test fun battleNetsLaunchGetsTheMaliDxvkAndTheNextGameTheStock() {
        val p = ddProton()
        val mali = maliDxvk()
        ComponentsManager.republish(context)
        launch(bnet)
        for ((rel, body) in mali) assertEquals(rel, body, File(p, rel).readText())
        assertEquals("stock $d3d11x86", File(p, d3d11x86).readText())
        assertTrue(rows().single { it[0] == bnet && it[3] == "note" }[4].startsWith("#DXVK: DXVK for Mali"))
        launch(other)
        for (rel in mali.keys) assertEquals(rel, "stock $rel", File(p, rel).readText())
        launch(bnet)
        launch(ow)
        assertEquals(ours.getValue(d3d11), File(p, d3d11).readText())
        assertEquals("stock $d3d9", File(p, d3d9).readText())
    }

    @Test fun battleNetKeepsItsOwnDxvkPickOverTheMaliOne() {
        val p = ddProton()
        maliDxvk()
        val pick = "dxvk-player-pick.wcp"
        dxvkPackage(pick, "picked")
        ComponentsManager.setGameComponent(context, bnet, "dxvk", pick)
        ComponentsManager.republish(context)
        launch(bnet)
        assertEquals("picked $d3d11", File(p, d3d11).readText())
    }

    @Test fun battleNetGetsNoRowsWithoutTheWholeMaliDxvkOrTheBridge() {
        ddProton()
        val mali = maliDxvk()
        ComponentsManager.republish(context)
        assertTrue(rows().any { it[0] == bnet })
        bridge = false
        ComponentsManager.republish(context)
        assertTrue(rows().none { it[0] == bnet })
        bridge = true
        guest(BattleNetDxvk.SOURCE + "/" + mali.keys.first().substringAfterLast('/')).delete()
        ComponentsManager.republish(context)
        assertTrue(rows().none { it[0] == bnet })
    }

    @Test fun aProtonUpdatedInPlaceNeverSavesTheMaliDxvkAsItsOriginal() {
        val p = ddProton()
        maliDxvk()
        ComponentsManager.republish(context)
        launch(bnet)
        File(p, "version").writeText("1 $ddp-b\n")
        ComponentsManager.republish(context)
        launch(other)
        assertEquals("stock $d3d11", File(p, d3d11).readText())
        assertEquals("stock $d3d9", File(p, d3d9).readText())
    }

    @Test fun theModeAndTheSwitchFile() {
        assertEquals(DxvkPin.Mode.LISTED, DxvkPin.mode(DxvkPin.Inputs(true, true, null)).first)
        assertEquals(DxvkPin.Mode.ALL, DxvkPin.mode(DxvkPin.Inputs(true, true, "DD_MB_DXVK=1")).first)
        assertEquals(DxvkPin.Mode.OFF, DxvkPin.mode(DxvkPin.Inputs(true, true, "DD_MB_DXVK=1\nDD_MB_DXVK=0\n")).first)
        assertEquals(DxvkPin.Mode.OFF, DxvkPin.mode(DxvkPin.Inputs(false, true, "DD_MB_DXVK=1")).first)
        assertEquals(DxvkPin.Mode.OFF, DxvkPin.mode(DxvkPin.Inputs(true, false, "DD_MB_DXVK=1")).first)
    }

    // The launch's dd_components (steam-compatibility) for [app]: this Proton's rows of the game's own scope, else '*', per component.
    private fun launch(app: String) {
        val base = File(LinuxRuntime.rootDir(context), "root/.local/share/Steam/compatibilitytools.d/$ddp")
        val build = File(base, "version").readText().split(' ')[1].trim()
        val mine = rows().filter { it.size == 7 && it[1] == ddp && it[2] == build && it[3] != "note" }
        val specific = mine.filter { it[0] == app }.map { it[3] }.toSet()
        for (r in mine.filter { it[0] == app || (it[0] == "*" && it[3] !in specific) }) {
            val f = File(base, r[4])
            if (r[6] == "-") { f.delete(); continue }
            if (f.isFile && Hashes.sha256(f) == r[5]) continue
            guest(r[6]).copyTo(f, overwrite = true)
        }
    }

    private val all = listOf("dxgi", "d3d11", "d3d10core", "d3d9", "d3d8")
    private fun ddProton(): File = File(LinuxRuntime.rootDir(context), "root/.local/share/Steam/compatibilitytools.d/$ddp").also { stockTree(it, ddp) }
    private fun valveProton() = stockTree(File(LinuxRuntime.rootDir(context), "root/.local/share/Steam/steamapps/common/$exp"), "experimental-11.0")

    private fun stockTree(dir: File, version: String) {
        File(dir, "files/lib/wine").mkdirs()
        File(dir, "proton").writeText("#!/bin/sh\n")
        File(dir, "version").writeText("1 $version\n")
        for (arch in listOf("aarch64-windows", "i386-windows")) for (n in all) {
            val rel = "$d/$arch/$n.dll"
            File(dir, rel).apply { parentFile!!.mkdirs(); writeText("stock $rel") }
        }
    }

    /** The DXVK for Mali the app stages in the rootfs, by the Proton file each DLL takes the place of. */
    private fun maliDxvk(): Map<String, String> = all.associate { n ->
        guest(BattleNetDxvk.SOURCE + "/$n.dll").apply { parentFile!!.mkdirs(); writeText("mali $n") }
        "$d/aarch64-windows/$n.dll" to "mali $n"
    }

    private fun dxvkPackage(name: String, tag: String) {
        val out = File(context.filesDir, "components/packages/$name").apply { parentFile!!.mkdirs() }
        val profile = JSONObject().put("type", "DXVK-Linux").put("versionName", tag).toString().toByteArray()
        TarArchiveOutputStream(ZstdOutputStream(out.outputStream())).use { tar ->
            fun put(path: String, body: ByteArray) {
                tar.putArchiveEntry(TarArchiveEntry(path).apply { size = body.size.toLong() }); tar.write(body); tar.closeArchiveEntry()
            }
            put("profile.json", profile)
            for (arch in listOf("aarch64-windows", "i386-windows")) for (n in all) "$d/$arch/$n.dll".let { put(it, "$tag $it".toByteArray()) }
        }
    }

    private fun entry(wcp: File, rel: String): ByteArray {
        org.apache.commons.compress.archivers.tar.TarArchiveInputStream(com.github.luben.zstd.ZstdInputStream(wcp.inputStream())).use { tar ->
            while (true) {
                val e = tar.nextTarEntry ?: break
                if (e.name.removePrefix("./") == rel) return tar.readBytes()
            }
        }
        error("$rel not in ${wcp.name}")
    }

    private fun proton(dirName: String) = ComponentsManager.protons(context).single { it.dir.name == dirName }
    private fun guest(path: String) = File(LinuxRuntime.rootDir(context), path.removePrefix("/"))
    private fun rows() = launchState().readLines().filter { it.isNotEmpty() }.map { it.split('\t') }
    private fun launchState() = File(LinuxRuntime.rootDir(context), "root/.local/share/droiddeck-components/desired.tsv")
}
