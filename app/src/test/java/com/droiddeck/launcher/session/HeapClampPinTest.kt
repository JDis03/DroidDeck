package com.droiddeck.launcher.session

import android.content.Context
import com.droiddeck.launcher.R
import com.droiddeck.launcher.core.Hashes
import com.droiddeck.launcher.runtime.LinuxRuntime
import com.github.luben.zstd.Zstd
import com.github.luben.zstd.ZstdOutputStream
import org.apache.commons.compress.archivers.tar.TarArchiveEntry
import org.apache.commons.compress.archivers.tar.TarArchiveOutputStream
import org.json.JSONObject
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config
import java.io.ByteArrayInputStream
import java.io.File

/** MaliBridge's vkd3d pin for DroidDeck-Proton under 14 GB (HeapClampPin): rows, Auto hold, opt-out, Restore, originals. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class HeapClampPinTest {
    private val v = "files/lib/wine/vkd3d-proton"
    private val core = "$v/aarch64-windows/d3d12core.dll"
    private val d12 = "$v/aarch64-windows/d3d12.dll"
    private val core32 = "$v/i386-windows/d3d12core.dll"
    private val ddp = "DroidDeck-Proton-11-11.10"
    private val exp = "Proton - Experimental"
    private val nightly = "DD-vkd3d-proton-arm64ec-3.1+90-nightly.wcp"
    private val oursCore = "ours core (30b0eb9 + mb_heap_clamp: on ()".toByteArray()
    private val oursD12 = "ours d3d12".toByteArray()
    private lateinit var context: Context
    private var mem = 11264L
    private var bridge = true
    private var env: String? = null

    @Before fun setUp() {
        context = RuntimeEnvironment.getApplication()
        File(context.filesDir, "components").deleteRecursively()
        LinuxRuntime.rootDir(context).deleteRecursively()
        val assets = mapOf("t/core.zst" to Zstd.compress(oursCore), "t/d12.zst" to Zstd.compress(oursD12))
        HeapClampPin.build = HeapClampPin.Build("MaliBridge-vkd3d-test", "MaliBridge's vkd3d-proton (test)", mapOf(
            core to ("t/core.zst" to Hashes.sha256(oursCore)), d12 to ("t/d12.zst" to Hashes.sha256(oursD12))))
        HeapClampPin.openAsset = { _, path -> ByteArrayInputStream(assets.getValue(path)) }
        HeapClampPin.inputs = { HeapClampPin.Inputs(bridge, mem, env) }
    }

    @After fun tearDown() {
        HeapClampPin.build = HeapClampPin.BUILD
        HeapClampPin.inputs = null
    }

    private val re8 = "1196590"
    private val er = "1245620"

    @Test fun under14GbBothListedGamesGetOursAndTheShadowSwitchDropsEldenRingOnly() {
        val p = ddProton()
        val stock = Hashes.sha256(File(p, core))
        assertTrue(ComponentsManager.republish(context))
        assertEquals(Hashes.sha256(oursCore), rows().single { it[0] == re8 && it[4] == core }[5])
        assertEquals(Hashes.sha256(oursCore), rows().single { it[0] == er && it[4] == core }[5])
        assertTrue(rows().single { it[0] == re8 && it[3] == "note" }[4].contains("Resident Evil Village"))
        assertTrue(rows().single { it[0] == er && it[3] == "note" }[4].contains("Elden Ring"))
        launch(er)
        assertEquals(Hashes.sha256(oursCore), Hashes.sha256(File(p, core)))
        launch(stray)
        assertEquals(stock, Hashes.sha256(File(p, core)))
        env = "DD_MB_DESC_SHADOW=0\n"
        assertTrue(ComponentsManager.republish(context))
        assertTrue(rows().none { it[0] == er })
        assertEquals(Hashes.sha256(oursCore), rows().single { it[0] == re8 && it[4] == core }[5])
        launch(er)
        assertEquals(stock, Hashes.sha256(File(p, core)))
    }

    @Test fun eachGameHasItsOwnRamRuleAndWord() {
        assertEquals(setOf(er, lop, bmi), HeapClampPin.games(HeapClampPin.Inputs(true, 16384, null)).keys)
        assertEquals(setOf(re8, er, lop, bmi), HeapClampPin.games(HeapClampPin.Inputs(true, 11264, null)).keys)
        assertEquals(setOf(re8, lop, bmi), HeapClampPin.games(HeapClampPin.Inputs(true, 11264, "DD_MB_DESC_SHADOW=0")).keys)
        assertEquals(setOf(lop, bmi), HeapClampPin.games(HeapClampPin.Inputs(true, 16384, "DD_MB_DESC_SHADOW=0")).keys)
        assertEquals(emptySet<String>(), HeapClampPin.games(HeapClampPin.Inputs(false, 8000, null)).keys)
        assertEquals(emptySet<String>(), HeapClampPin.games(HeapClampPin.Inputs(true, 8000, "DD_MB_HEAP_CLAMP=0")).keys)
        assertEquals("mb_heap_clamp", HeapClampPin.GAMES.getValue(re8).word)
        assertEquals(14336L, HeapClampPin.GAMES.getValue(re8).maxRamMb)
        assertEquals("mb_desc_shadow", HeapClampPin.GAMES.getValue(er).word)
        assertEquals(null, HeapClampPin.GAMES.getValue(er).maxRamMb)
        assertTrue(HeapClampPin.note(er).contains("Elden Ring"))
        assertFalse(HeapClampPin.note(er).contains("14 GB"))
        assertTrue(HeapClampPin.note(re8).contains("under 14 GB"))
    }
    private val stray = "1332010"

    @Test fun onlyTheListedGamesLaunchGetsOursAndTheNextOtherGameGetsTheStockBack() {
        val p = ddProton()
        valveProton()
        val stock = Hashes.sha256(File(p, core))
        assertTrue(ComponentsManager.republish(context))
        val own = rows().filter { it[0] == re8 && it[1] == ddp && it[3] == "vkd3d" }
        assertEquals(Hashes.sha256(oursCore), own.single { it[4] == core }[5])
        assertEquals(oursCore.decodeToString(), guest(own.single { it[4] == core }[6]).readText())
        assertEquals(stock, rows().single { it[0] == "*" && it[1] == ddp && it[4] == core }[5])
        assertTrue(rows().single { it[0] == re8 && it[3] == "note" }[4].startsWith("#VKD3D: MaliBridge's vkd3d-proton (test) for this launch"))
        assertTrue(rows().none { it[0] == "*" && it[3] == "note" })
        assertTrue(rows().none { it[1] == exp })
        launch(re8)
        assertEquals(Hashes.sha256(oursCore), Hashes.sha256(File(p, core)))
        assertEquals(Hashes.sha256(oursD12), Hashes.sha256(File(p, d12)))
        assertEquals("stock d3d12core 32", File(p, core32).readText())
        launch(stray)
        assertEquals(stock, Hashes.sha256(File(p, core)))
        launch(re8)
        launch("1091500")
        assertEquals(stock, Hashes.sha256(File(p, core)))
        assertEquals("stock d3d12", File(p, d12).readText())
        assertTrue(changes().any { "for Resident Evil Village, Elden Ring, Lies of P, Bright Memory: Infinite launches in" in it && "every other game keeps" in it })
    }

    @Test fun fourteenGbAndMoreGivesOnlyTheAnyRamGamesAndNoBridgeChangesNothing() {
        ddProton()
        mem = 16384
        assertTrue(ComponentsManager.republish(context))
        assertTrue(rows().none { it[0] == re8 })
        assertEquals(Hashes.sha256(oursCore), rows().single { it[0] == er && it[4] == core }[5])
        assertTrue(rows().single { it[0] == er && it[3] == "note" }[4].contains("Elden Ring"))
        File(context.filesDir, "components").deleteRecursively()
        LinuxRuntime.rootDir(context).deleteRecursively()
        ddProton()
        env = "DD_MB_DESC_SHADOW=0"
        assertTrue(ComponentsManager.republish(context))
        assertTrue(rows().none { it[0] == er })
        assertEquals(Hashes.sha256(oursCore), rows().single { it[0] == lop && it[4] == core }[5])  // Lies of P: any RAM, no word
        File(context.filesDir, "components").deleteRecursively()
        LinuxRuntime.rootDir(context).deleteRecursively()
        ddProton()
        env = "DD_MB_HEAP_CLAMP=0"
        assertFalse(ComponentsManager.republish(context))
        assertFalse(launchState().exists())
        env = null
        mem = 11264
        bridge = false
        assertFalse(ComponentsManager.republish(context))
        assertFalse(launchState().exists())
        assertFalse(File(context.filesDir, "components/state.json").takeIf { it.isFile }?.readText().orEmpty().contains("mbhc"))
    }

    @Test fun optOutPutsTheStockFilesBackBySha() {
        val p = ddProton()
        val stock = Hashes.sha256(File(p, core))
        ComponentsManager.republish(context)
        launch(re8)
        assertNotEquals(stock, Hashes.sha256(File(p, core)))
        env = "DD_MB_HEAP_CLAMP=0\n"
        assertTrue(ComponentsManager.republish(context))
        assertTrue(rows().none { it[0] == re8 })
        assertEquals(stock, rows().single { it[1] == ddp && it[4] == core }[5])
        launch(re8)
        assertEquals(stock, Hashes.sha256(File(p, core)))
        assertTrue(changes().any { "stock for every game again (DD_MB_HEAP_CLAMP=0 in droiddeck-env)" in it })
    }

    @Test fun switchOneGivesOursToEveryGameForTests() {
        val p = ddProton()
        mem = 16384
        env = "DD_MB_HEAP_CLAMP=1"
        ComponentsManager.republish(context)
        launch(stray)
        assertEquals(Hashes.sha256(oursCore), Hashes.sha256(File(p, core)))
        assertTrue(rows().any { it[0] == "*" && it[3] == "note" })
    }

    @Test fun autoKeepsUpdatingAndTheListedLaunchKeepsTheNightlysOtherFiles() {
        val p = ddProton()
        nightlyPackage(nightly, "nightly")
        ComponentsManager.swap(context, proton(ddp).id, nightly, auto = true)
        ComponentsManager.republish(context)
        launch(re8)
        assertEquals(Hashes.sha256(oursCore), Hashes.sha256(File(p, core)))
        assertTrue(File(p, core32).readText().startsWith("nightly"))
        launch(stray)
        assertEquals("nightly $core", File(p, core).readText())
        launch(re8)
        val newer = "DD-vkd3d-proton-arm64ec-3.1+95-nightly.wcp"
        nightlyPackage(newer, "nightly95")
        ComponentsManager.swap(context, proton(ddp).id, newer, auto = true)  // Auto while our dll sits in the Proton
        assertEquals("nightly95 $core", File(p, core).readText())
        ComponentsManager.republish(context)
        launch(re8)
        assertEquals(Hashes.sha256(oursCore), Hashes.sha256(File(p, core)))
        assertEquals("nightly95 $core32", File(p, core32).readText())
        launch(stray)
        assertEquals("nightly95 $core", File(p, core).readText())
    }

    /* A G720 tablet, test89 v3 row 3 (11-25): the active vkd3d entry was a hand Swap of the very nightly Auto had placed (no "auto"
     * flag), Components showed Auto, and RE Village launched with the stock vkd3d ('the vkd3d-proton of DroidDeck-Proton
     * 11-11.10 does not have it'): Auto's updater treats such a pick as its own (ComponentUpdates.manual), the pin did not. */
    @Test fun inAutoModeAHandPickOfTheNightlyAutoPlacedIsAutosAndTheListedLaunchGetsOurs() {
        val p = ddProton()
        nightlyPackage(nightly, "nightly")
        File(context.filesDir, "components/updates.json").writeText(
            JSONObject().put("lines", JSONObject().put("vkd3d-dd", JSONObject().put("owned", org.json.JSONArray().put(nightly))
                .put("current", nightly))).toString())
        SessionPrefs.setComponentMode(context, "vkd3d", ComponentUpdates.AUTO)
        ComponentsManager.swap(context, proton(ddp).id, nightly)  // by hand, no auto flag
        ComponentsManager.republish(context)
        launch(re8)
        assertEquals(Hashes.sha256(oursCore), Hashes.sha256(File(p, core)))
        launch(stray)
        assertEquals("nightly $core", File(p, core).readText())
        // Manual mode: the same pick is the player's own for the whole Proton; RE Village keeps ours (only a pick for that game wins).
        SessionPrefs.setComponentMode(context, "vkd3d", ComponentUpdates.MANUAL)
        ComponentsManager.republish(context)
        launch(re8)
        assertEquals(Hashes.sha256(oursCore), Hashes.sha256(File(p, core)))
        launch(stray)
        assertEquals("nightly $core", File(p, core).readText())
    }

    private val lop = "1627720"
    private val bmi = "1178830"

    // Lies of P DX12 on Mali: level loads ran on our vkd3d and faulted on the Proton's own copy (Mali-G925). Ours for its
    // launches on any RAM with no VKD3D_CONFIG word (= the build as upstream 30b0eb9); only DD_MB_HEAP_CLAMP=0 or a hand pick ends it.
    @Test fun liesOfPGetsOursOnAnyRamWithNoWordAndAHandPickStillWins() {
        val p = ddProton()
        val stock = Hashes.sha256(File(p, core))
        mem = 16384
        assertTrue(ComponentsManager.republish(context))
        assertEquals(Hashes.sha256(oursCore), rows().single { it[0] == lop && it[4] == core }[5])
        assertTrue(rows().single { it[0] == lop && it[3] == "note" }[4].contains("Lies of P"))
        launch(lop)
        assertEquals(Hashes.sha256(oursCore), Hashes.sha256(File(p, core)))
        launch(stray)
        assertEquals(stock, Hashes.sha256(File(p, core)))
        assertEquals("", HeapClampPin.GAMES.getValue(lop).word)
        assertEquals(null, HeapClampPin.GAMES.getValue(lop).maxRamMb)
        assertFalse(HeapClampPin.note(lop).contains("14 GB"))
        assertEquals(setOf(lop, bmi), HeapClampPin.games(HeapClampPin.Inputs(true, 16384, "DD_MB_DESC_SHADOW=0")).keys)
        assertEquals(emptySet<String>(), HeapClampPin.games(HeapClampPin.Inputs(true, 16384, "DD_MB_HEAP_CLAMP=0")).keys)
        assertEquals(emptySet<String>(), HeapClampPin.games(HeapClampPin.Inputs(false, 16384, null)).keys)
        val pick = "vkd3d-player-pick.wcp"
        nightlyPackage(pick, "picked")
        ComponentsManager.setGameComponent(context, lop, "vkd3d", pick)
        ComponentsManager.republish(context)
        launch(lop)
        assertEquals("picked $core", File(p, core).readText())
    }

    // A pick for the listed game itself wins (its launch says so); a pick for the whole Proton does not take the listed games' fix away
    // (a player who picked or restored the Proton's vkd3d once lost RE Village's, Elden Ring's and Lies of P's for good, 11-30).
    @Test fun onlyAPickForTheGameItselfWinsAndAProtonWidePickKeepsThePin() {
        val p = ddProton()
        val pick = "vkd3d-player-pick.wcp"
        nightlyPackage(pick, "picked")
        ComponentsManager.setGameComponent(context, re8, "vkd3d", pick)
        ComponentsManager.republish(context)
        launch(re8)
        assertEquals("picked $core", File(p, core).readText())
        assertTrue(rows().single { it[0] == re8 && it[3] == "note" }[4].contains("own vkd3d pick for this game"))
        ComponentsManager.setGameComponent(context, re8, "vkd3d", null)
        ComponentsManager.swap(context, proton(ddp).id, pick)
        ComponentsManager.republish(context)
        assertEquals(Hashes.sha256(oursCore), rows().single { it[0] == re8 && it[4] == core }[5])
        launch(re8)
        assertEquals(Hashes.sha256(oursCore), Hashes.sha256(File(p, core)))
        launch(stray)
        assertEquals("picked $core", File(p, core).readText())
    }

    // Our vkd3d is a Components package a player can pick
    // for any game or for the Proton; nobody gets it without a pick except the listed games' rows; no Mali bridge, no package.
    @Test fun oursIsAPackageAPlayerCanPickForAnyGameAndTheDefaultStaysStock() {
        val p = ddProton()
        val ours = "${HeapClampPin.build.key}.wcp"
        val listed = ComponentsManager.packages(context).filter { it.file == ours }
        assertEquals(1, listed.size)
        assertEquals("vkd3d", listed.single().comp)
        assertEquals(context.getString(R.string.mb_vkd3d_package), listed.single().version)
        val stock = Hashes.sha256(File(p, core))
        ComponentsManager.republish(context)
        launch("292030")
        assertEquals(stock, Hashes.sha256(File(p, core)))  // not picked: stock, as before
        ComponentsManager.setGameComponent(context, "292030", "vkd3d", ours)
        ComponentsManager.republish(context)
        launch("292030")
        assertEquals(Hashes.sha256(oursCore), Hashes.sha256(File(p, core)))
        assertEquals(Hashes.sha256(oursD12), Hashes.sha256(File(p, d12)))
        assertEquals("stock d3d12core 32", File(p, core32).readText())  // 32-bit games keep the Proton's
        launch(stray)
        assertEquals(stock, Hashes.sha256(File(p, core)))  // the next other game gets the stock back
        ComponentsManager.setGameComponent(context, "292030", "vkd3d", null)
        ComponentsManager.swap(context, proton(ddp).id, ours)
        ComponentsManager.republish(context)
        launch(stray)
        assertEquals(Hashes.sha256(oursCore), Hashes.sha256(File(p, core)))  // picked for the Proton: every game
    }

    // the label changed ("VKD3D-Proton (MaliBridge build ...)"); a package written by an older build under the same
    // build key keeps its old label unless it is written again.
    @Test fun aPackageWithAnOlderLabelIsWrittenAgain() {
        val dir = File(context.filesDir, "components/packages").apply { mkdirs() }
        val ours = "${HeapClampPin.build.key}.wcp"
        nightlyPackage(ours, "MaliBridge's VKD3D-Proton (old label)")
        assertEquals(context.getString(R.string.mb_vkd3d_package), ComponentsManager.packages(context).single { it.file == ours }.version)
        assertTrue(File(dir, ours).isFile)
    }

    @Test fun withoutTheMaliBridgeThereIsNoPackageOfOurs() {
        bridge = false
        assertTrue(ComponentsManager.packages(context).none { it.file.startsWith("MaliBridge-vkd3d") })
    }

    @Test fun aRestoreInComponentsGivesTheStockBackToOtherGamesAndKeepsThePin() {
        val p = ddProton()
        val stock = Hashes.sha256(File(p, core))
        nightlyPackage(nightly, "nightly")
        ComponentsManager.swap(context, proton(ddp).id, nightly, auto = true)
        ComponentsManager.republish(context)
        launch(re8)
        ComponentsManager.restore(context, proton(ddp).id, "vkd3d", ComponentsManager.safeName(ddp), player = true)
        assertEquals(stock, Hashes.sha256(File(p, core)))
        ComponentsManager.republish(context)
        assertEquals(Hashes.sha256(oursCore), rows().single { it[0] == re8 && it[4] == core }[5])
        launch(re8)
        assertEquals(Hashes.sha256(oursCore), Hashes.sha256(File(p, core)))
        launch(stray)
        assertEquals(stock, Hashes.sha256(File(p, core)))
    }

    // A state left by one Restore on an older build: mbhc.declined names the Proton. The pins come back.
    @Test fun aDeclineAnOlderBuildSavedNoLongerTurnsThePinsOff() {
        ddProton()
        assertTrue(ComponentsManager.republish(context))
        val f = File(context.filesDir, "components/state.json")
        val state = org.json.JSONObject(f.readText())
        state.put("mbhc", (state.optJSONObject("mbhc") ?: org.json.JSONObject()).put("declined", org.json.JSONArray().put(proton(ddp).id)))
        f.writeText(state.toString())
        ComponentsManager.republish(context)
        assertEquals(Hashes.sha256(oursCore), rows().single { it[0] == re8 && it[4] == core }[5])
        assertEquals(Hashes.sha256(oursCore), rows().single { it[0] == lop && it[4] == core }[5])
    }

    @Test fun ourDllsInTheProtonDoNotReadAsChangedOutside() {
        ddProton()
        nightlyPackage(nightly, "nightly")
        ComponentsManager.swap(context, proton(ddp).id, nightly, auto = true)
        ComponentsManager.republish(context)
        launch(re8)
        val inUse = ComponentsManager.snapshot(context).protons.single { it.proton.dir.name == ddp }.components.getValue("vkd3d").inUse
        assertNotEquals(context.getString(R.string.cmgr_changed_outside), inUse)
        assertEquals("nightly", inUse)
    }

    @Test fun aProtonUpdatedInPlaceNeverSavesOurDllsAsItsOriginal() {
        val p = ddProton()
        val stock = Hashes.sha256(File(p, core))
        ComponentsManager.republish(context)
        launch(re8)
        File(p, "version").writeText("1 $ddp-b\n")
        ComponentsManager.republish(context)
        val original = File(context.filesDir, "components/originals/${proton(ddp).id}/${ComponentsManager.safeName("$ddp-b")}/vkd3d.wcp")
        assertTrue(original.isFile)
        assertEquals(stock, Hashes.sha256(entry(original, core)))
        launch(stray)
        assertEquals(stock, Hashes.sha256(File(p, core)))
    }

    @Test fun withNoStockCopyAnywhereNoOriginalIsSavedAndPublishingGoesOn() {
        val p = ddProton()
        File(p, core).writeBytes(oursCore)
        File(p, d12).writeBytes(oursD12)
        assertTrue(ComponentsManager.republish(context))
        assertFalse(File(context.filesDir, "components/originals/${proton(ddp).id}/${ComponentsManager.safeName(ddp)}/vkd3d.wcp").isFile)
        assertTrue(changes().any { "not saved: its DLLs are MaliBridge's build" in it })
        env = "DD_MB_HEAP_CLAMP=0"
        ComponentsManager.republish(context)
    }

    // Bright Memory: Infinite DX12 (ledger 456): its FSR compute shaders use 16-bit ops; the Proton's vkd3d refuses them on Mali
    // (minStorageBufferOffsetAlignment 64) and Unreal exits on the failed command list. Ours allows them: any RAM, no word.
    @Test fun brightMemoryInfiniteGetsOursOnAnyRamWithNoWord() {
        val g = HeapClampPin.GAMES.getValue("1178830")
        assertEquals("", g.word)
        assertEquals(null, g.maxRamMb)
    }

    @Test fun theSwitchFileDecides() {
        assertEquals("0", HeapClampPin.switch("A=1\nDD_MB_HEAP_CLAMP=1\nDD_MB_HEAP_CLAMP=0\n"))
        assertEquals(HeapClampPin.Mode.ALL, HeapClampPin.mode(HeapClampPin.Inputs(true, 16384, "DD_MB_HEAP_CLAMP=1")).first)
        assertEquals(HeapClampPin.Mode.LISTED, HeapClampPin.mode(HeapClampPin.Inputs(true, 14336, null)).first)  // Elden Ring: any RAM
        assertEquals(HeapClampPin.Mode.LISTED, HeapClampPin.mode(HeapClampPin.Inputs(true, 14336, "DD_MB_DESC_SHADOW=0")).first)  // Lies of P
        assertEquals(HeapClampPin.Mode.LISTED, HeapClampPin.mode(HeapClampPin.Inputs(true, 14335, null)).first)
        assertEquals(HeapClampPin.Mode.LISTED, HeapClampPin.mode(HeapClampPin.Inputs(true, 0, "DD_MB_DESC_SHADOW=0")).first)  // Lies of P
        assertEquals(HeapClampPin.Mode.OFF, HeapClampPin.mode(HeapClampPin.Inputs(false, 8000, "DD_MB_HEAP_CLAMP=1")).first)
        assertEquals(HeapClampPin.Mode.OFF, HeapClampPin.mode(HeapClampPin.Inputs(true, 8000, "DD_MB_HEAP_CLAMP=0")).first)
        assertEquals(mapOf("1196590" to "Resident Evil Village", "1245620" to "Elden Ring", "1627720" to "Lies of P", "1178830" to "Bright Memory: Infinite"), HeapClampPin.GAMES.mapValues { it.value.name })
    }

    @Test fun theApkCarriesTheBuildItNames() {
        assertEquals(2, HeapClampPin.BUILD.files.size)
        for ((rel, a) in HeapClampPin.BUILD.files) {
            val asset = File("src/main/assets/${a.first}")
            assertTrue("${a.first} in the APK assets", asset.isFile)
            val bytes = com.github.luben.zstd.ZstdInputStream(asset.inputStream()).use { it.readBytes() }
            assertEquals(rel, a.second, Hashes.sha256(bytes))
            assertTrue(rel.startsWith("files/lib/wine/vkd3d-proton/aarch64-windows/"))
        }
        assertTrue(Zstd.decompress(java.nio.file.Files.readAllBytes(File("src/main/assets/${HeapClampPin.BUILD.files.values.first().first}").toPath()), 16 shl 20)
            .let { b -> String(b, Charsets.ISO_8859_1).contains("mb_heap_clamp: on (") })
        // ledger 456: 16-bit shaders allowed when only minStorageBufferOffsetAlignment > 16 fails (Mali reports 64)
        assertTrue(Zstd.decompress(java.nio.file.Files.readAllBytes(File("src/main/assets/${HeapClampPin.BUILD.files.values.first().first}").toPath()), 16 shl 20)
            .let { b -> String(b, Charsets.ISO_8859_1).contains("allowed although minStorageBufferOffsetAlignment") })
    }

    // The launch's dd_components (steam-compatibility) for [app]: this Proton's rows of the game's own scope, else '*', per component;
    // every selected row whose sha differs is copied from its source.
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

    private fun ddProton(): File {
        val dir = File(LinuxRuntime.rootDir(context), "root/.local/share/Steam/compatibilitytools.d/$ddp")
        stockTree(dir, ddp)
        return dir
    }

    private fun valveProton() = stockTree(File(LinuxRuntime.rootDir(context), "root/.local/share/Steam/steamapps/common/$exp"), "experimental-11.0")

    private fun stockTree(dir: File, version: String) {
        File(dir, "files/lib/wine").mkdirs()
        File(dir, "proton").writeText("#!/bin/sh\n")
        File(dir, "version").writeText("1 $version\n")
        File(dir, core).apply { parentFile!!.mkdirs(); writeText("stock d3d12core") }
        File(dir, d12).writeText("stock d3d12")
        File(dir, core32).apply { parentFile!!.mkdirs(); writeText("stock d3d12core 32") }
        File(dir, "$v/i386-windows/d3d12.dll").writeText("stock d3d12 32")
    }

    private fun nightlyPackage(name: String, tag: String) {
        val out = File(context.filesDir, "components/packages/$name").apply { parentFile!!.mkdirs() }
        val profile = JSONObject().put("type", "VKD3D-Linux").put("versionName", tag).toString().toByteArray()
        TarArchiveOutputStream(ZstdOutputStream(out.outputStream())).use { tar ->
            fun put(path: String, body: ByteArray) {
                tar.putArchiveEntry(TarArchiveEntry(path).apply { size = body.size.toLong() }); tar.write(body); tar.closeArchiveEntry()
            }
            put("profile.json", profile)
            for (rel in listOf(core, d12, core32, "$v/i386-windows/d3d12.dll")) put(rel, "$tag $rel".toByteArray())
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
    private fun changes() = File(context.filesDir, "components/changes.log").takeIf { it.isFile }?.readLines().orEmpty()
    private fun rows() = launchState().readLines().filter { it.isNotEmpty() }.map { it.split('\t') }
    private fun launchState() = File(LinuxRuntime.rootDir(context), "root/.local/share/droiddeck-components/desired.tsv")
}
