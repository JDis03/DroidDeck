package com.droiddeck.launcher.session

import android.content.Context
import com.droiddeck.launcher.core.Hashes
import com.droiddeck.launcher.runtime.LinuxRuntime
import com.github.luben.zstd.ZstdOutputStream
import org.apache.commons.compress.archivers.tar.TarArchiveEntry
import org.apache.commons.compress.archivers.tar.TarArchiveInputStream
import org.apache.commons.compress.archivers.tar.TarArchiveOutputStream
import org.json.JSONObject
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File

/** MaliBridge's FEX for Overwatch 2 (GameFexPin): rows of the game's own scope, stock FEX back for every other game, switches. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class GameFexPinTest {
    private val w = "files/lib/wine"
    private val ec = "$w/aarch64-windows/libarm64ecfex.dll"
    private val wow = "$w/aarch64-windows/libwow64fex.dll"
    private val ecSo = "$w/aarch64-unix/libarm64ecfex.so"
    private val wowSo = "$w/aarch64-unix/libwow64fex.so"
    private val ddp = "DroidDeck-Proton-11-11.10"
    private val exp = "Proton - Experimental"
    private val ow = "2357570"
    private val other = "1091500"
    private lateinit var context: Context
    private var env: String? = null
    private val packages = HashMap<String, ByteArray>()

    @Before fun setUp() {
        context = RuntimeEnvironment.getApplication()
        File(context.filesDir, "components").deleteRecursively()
        LinuxRuntime.rootDir(context).deleteRecursively()
        packages["t/cf.wcp"] = fexPackage("cf")
        packages["t/ship.wcp"] = fexPackage("ship")
        packages["t/ow1.wcp"] = fexPackage("ow1")
        GameFexPin.openAsset = { _, path -> ByteArrayInputStream(packages.getValue(path)) }
        GameFexPin.envFile = { env }
        HeapClampPin.inputs = { HeapClampPin.Inputs(false, 8000, null) }
    }

    @After fun tearDown() {
        GameFexPin.openAsset = { c, path -> c.assets.open(path) }
        GameFexPin.envFile = null
        GameFexPin.mbow1cf = GameFexPin.MBOW1CF
        GameFexPin.ship = GameFexPin.SHIP
        GameFexPin.mbow1 = GameFexPin.MBOW1
        HeapClampPin.inputs = null
    }

    @Test fun switchPicksTheBuild() {
        assertEquals(GameFexPin.MBOW1CF, GameFexPin.build(null))
        assertEquals(GameFexPin.MBOW1CF, GameFexPin.build("X=1\n"))
        assertNull(GameFexPin.build("DD_MB_GAME_FEX=0\n"))
        assertNull(GameFexPin.build("DD_MB_GAME_FEX=off"))
        assertEquals(GameFexPin.MBOW1, GameFexPin.build("DD_MB_GAME_FEX=mbow1"))
        assertEquals(GameFexPin.SHIP, GameFexPin.build("DD_MB_GAME_FEX=shipN2c"))
        assertEquals(GameFexPin.SHIP, GameFexPin.build("DD_MB_GAME_FEX=shipn2c\n"))
        assertEquals(GameFexPin.MBOW1CF, GameFexPin.build("DD_MB_GAME_FEX=mbow1\nDD_MB_GAME_FEX=1"))
        assertEquals(GameFexPin.MBOW1CF, GameFexPin.build("DD_MB_GAME_FEX=mbow1cf"))
        assertEquals("FEX-2611-76-mbow1cf", GameFexPin.MBOW1CF.key)
        assertEquals(mapOf(ow to "Overwatch 2"), GameFexPin.GAMES)
        assertTrue(GameFexPin.eligible(follows = true, bionic = false, supportsFex = true))
        assertTrue(!GameFexPin.eligible(follows = false, bionic = false, supportsFex = true))
        assertTrue(!GameFexPin.eligible(follows = true, bionic = true, supportsFex = true))
        assertTrue(!GameFexPin.eligible(follows = true, bionic = false, supportsFex = false))
    }

    @Test fun overwatchGetsOursAndTheNextOtherGameGetsTheStockFexBack() {
        testBuilds()
        val p = ddProton()
        valveProton()
        val stock = Hashes.sha256(File(p, ec))
        assertTrue(ComponentsManager.republish(context))
        assertEquals(Hashes.sha256("cf $ec".toByteArray()), rows().single { it[0] == ow && it[1] == ddp && it[4] == ec }[5])
        assertEquals(stock, rows().single { it[0] == "*" && it[1] == ddp && it[4] == ec }[5])
        assertTrue(rows().single { it[0] == ow && it[3] == "note" }[4].let { it.startsWith("#FEX: MaliBridge's FEX build FEX-cf for Overwatch 2") && it.endsWith("[choice: default]") })
        assertTrue(rows().none { it[1] == exp && it[0] == ow })
        launch(ow)
        assertEquals("cf $ec", File(p, ec).readText())
        assertEquals("cf $wowSo", File(p, wowSo).readText())
        launch(other)
        assertEquals(stock, Hashes.sha256(File(p, ec)))
        assertEquals("stock $wowSo", File(p, wowSo).readText())
    }

    @Test fun switchOffGivesNoRowsAndMbow1OrShipN2cGiveTheOtherBuilds() {
        testBuilds()
        val p = ddProton()
        env = "DD_MB_GAME_FEX=0\n"
        ComponentsManager.republish(context)
        assertTrue(!launchState().exists() || rows().none { it[0] == ow })
        env = "DD_MB_GAME_FEX=mbow1\n"
        assertTrue(ComponentsManager.republish(context))
        assertEquals(Hashes.sha256("ow1 $ec".toByteArray()), rows().single { it[0] == ow && it[4] == ec }[5])
        launch(ow)
        assertEquals("ow1 $ec", File(p, ec).readText())
        launch(other)
        assertEquals("stock $ec", File(p, ec).readText())
        env = "DD_MB_GAME_FEX=shipN2c\n"
        assertTrue(ComponentsManager.republish(context))
        assertEquals(Hashes.sha256("ship $ec".toByteArray()), rows().single { it[0] == ow && it[4] == ec }[5])
        assertTrue(rows().single { it[0] == ow && it[3] == "note" }[4].let { it.startsWith("#FEX: MaliBridge's FEX build FEX-ship for Overwatch 2") && it.endsWith("[choice: DD_MB_GAME_FEX=shipN2c]") })
        launch(ow)
        assertEquals("ship $ec", File(p, ec).readText())
        launch(other)
        assertEquals("stock $ec", File(p, ec).readText())
    }

    @Test fun theApkCarriesTheBuildsItNamesWithTheFexLicence() {
        val contents = HashMap<String, Map<String, ByteArray>>()
        for (b in listOf(GameFexPin.MBOW1CF, GameFexPin.SHIP, GameFexPin.MBOW1)) {
            val asset = File("src/main/assets/${b.asset}")
            assertTrue("${b.asset} in the APK assets", asset.isFile)
            assertEquals(b.asset, b.sha, Hashes.sha256(asset))
            val names = HashMap<String, ByteArray>()
            TarArchiveInputStream(com.github.luben.zstd.ZstdInputStream(asset.inputStream())).use { tar ->
                while (true) { val e = tar.nextTarEntry ?: break; if (!e.isDirectory) names[e.name.removePrefix("./")] = tar.readBytes() }
            }
            contents[b.key] = names
            assertEquals(setOf("profile.json", "LICENSE", ec, wow, ecSo, wowSo), names.keys)
            assertTrue(String(names.getValue("LICENSE")).startsWith("MIT License"))
            assertEquals("FEXCore-Linux", JSONObject(String(names.getValue("profile.json"))).getString("type"))
            assertEquals(b.key, JSONObject(String(names.getValue("profile.json"))).getString("versionName"))
        }
        // mbow1cf = mbow1 with only the arm64ec DLL rebuilt (CF fix): the other FEX files are mbow1's, byte for byte
        val cf = contents.getValue(GameFexPin.MBOW1CF.key); val ow1 = contents.getValue(GameFexPin.MBOW1.key)
        for (rel in listOf(wow, ecSo, wowSo, "LICENSE")) assertTrue(rel, cf.getValue(rel).contentEquals(ow1.getValue(rel)))
        assertTrue("mbow1cf has its own arm64ec DLL", !cf.getValue(ec).contentEquals(ow1.getValue(ec)))
        assertEquals("cf $ec", MBOW1CF_EC_DLL_SHA, Hashes.sha256(cf.getValue(ec)))
    }

    private companion object {
        /** sha256 of libarm64ecfex.dll in FEX-2611-76-mbow1cf (mbow1's recipe + cf570a). */
        const val MBOW1CF_EC_DLL_SHA = "82ea8bd5e5c903bbbbed24fb02a8f67c60b5e8454a57e8ebb92a1d677a0f4e4e"
    }

    private fun testBuilds() {
        GameFexPin.mbow1cf = GameFexPin.Build("FEX-cf", "t/cf.wcp", Hashes.sha256(packages.getValue("t/cf.wcp")))
        GameFexPin.ship = GameFexPin.Build("FEX-ship", "t/ship.wcp", Hashes.sha256(packages.getValue("t/ship.wcp")))
        GameFexPin.mbow1 = GameFexPin.Build("FEX-ow1", "t/ow1.wcp", Hashes.sha256(packages.getValue("t/ow1.wcp")))
    }

    private fun fexPackage(tag: String): ByteArray {
        val out = ByteArrayOutputStream()
        TarArchiveOutputStream(ZstdOutputStream(out)).use { tar ->
            fun put(path: String, body: ByteArray) {
                tar.putArchiveEntry(TarArchiveEntry(path).apply { size = body.size.toLong() }); tar.write(body); tar.closeArchiveEntry()
            }
            put("profile.json", JSONObject().put("type", "FEXCore-Linux").put("versionName", "FEX-$tag").toString().toByteArray())
            put("LICENSE", "MIT License\n".toByteArray())
            for (rel in listOf(ec, wow, ecSo, wowSo)) put(rel, "$tag $rel".toByteArray())
        }
        return out.toByteArray()
    }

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
        File(dir, w).mkdirs()
        File(dir, "proton").writeText("#!/bin/sh\n")
        File(dir, "version").writeText("1 $version\n")
        for (rel in listOf(ec, wow, ecSo, wowSo)) File(dir, rel).apply { parentFile!!.mkdirs(); writeText("stock $rel") }
    }

    private fun guest(path: String) = File(LinuxRuntime.rootDir(context), path.removePrefix("/"))
    private fun rows() = launchState().readLines().filter { it.isNotEmpty() }.map { it.split('\t') }
    private fun launchState() = File(LinuxRuntime.rootDir(context), "root/.local/share/droiddeck-components/desired.tsv")
}
