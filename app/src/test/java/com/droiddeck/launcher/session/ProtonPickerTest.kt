package com.droiddeck.launcher.session

import com.droiddeck.launcher.runtime.LinuxRuntime
import org.json.JSONArray
import org.json.JSONObject
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config
import java.io.File

/**
 * The Proton version picker: a player can install any release of a tool the app already trusts (same repo, same ARM64
 * asset, same checksum rule), older DroidDeck-Proton builds and untested ones included (a player with 11-11.11
 * could not get 11-11.10 back for Resident Evil 5). That does not change what the app does on its own: the pin, the
 * default and automatic updates behave as before for builds the player did not pick, and a picked build is never tidied away.
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class ProtonPickerTest {
    private val context get() = RuntimeEnvironment.getApplication()
    private val tools get() = File(LinuxRuntime.rootDir(context), "root/.local/share/Steam/compatibilitytools.d")

    @Before fun clean() {
        com.droiddeck.launcher.runtime.ForeverPlusBundle.installsProton = false
        tools.deleteRecursively()
        File(context.filesDir, "proton-latest.json").delete()
        File(context.filesDir, "proton-extras.json").delete()
        context.getSharedPreferences("proton-picked", android.content.Context.MODE_PRIVATE).edit().clear().commit()
        context.getSharedPreferences("proton-auto-updates", android.content.Context.MODE_PRIVATE).edit().clear().commit()
        File(LinuxRuntime.rootDir(context), "root/.local/share/droiddeck-compat").deleteRecursively()
        File(LinuxRuntime.rootDir(context), "root/.local/share/Steam/config").deleteRecursively()
    }

    @After fun pinned() { ProtonExtras.validatedOwn = ProtonExtras.VALIDATED_OWN; com.droiddeck.launcher.runtime.ForeverPlusBundle.installsProton = null }

    private fun tool(id: String) = ProtonExtras.tools.single { it.id == id }

    private fun asset(name: String, digest: String? = null, size: Long = 600_000_000L) = JSONObject()
        .put("name", name)
        .put("browser_download_url", "https://github.com/o/r/releases/download/t/$name")
        .put("size", size)
        .apply { if (digest != null) put("digest", digest) }

    private fun release(tag: String, vararg assets: JSONObject, prerelease: Boolean = false, draft: Boolean = false) = JSONObject()
        .put("tag_name", tag).put("prerelease", prerelease).put("draft", draft)
        .put("assets", JSONArray().apply { assets.forEach { put(it) } })

    private fun installTool(name: String) = File(tools, name).apply {
        mkdirs()
        File(this, "toolmanifest.vdf").writeText("\"manifest\" { \"commandline\" \"/proton %verb%\" }")
        File(this, "compatibilitytool.vdf").writeText(
            "\"compatibilitytools\" { \"compat_tools\" { \"$name\" { \"from_oslist\" \"windows\" \"to_oslist\" \"linux\" } } }")
        File(this, "proton").apply { writeText("#!/bin/sh\n"); setExecutable(true) }
    }

    private val sum = "sha256:" + "ab".repeat(32)

    @Test
    fun everyTrustedReleaseIsListedNewestFirstWithItsSizeAndChecksum() {
        val listing = JSONArray()
            .put(release("GE-Proton11-13", asset("GE-Proton11-13-aarch64.tar.gz", sum), prerelease = true))
            .put(release("GE-Proton11-12", asset("GE-Proton11-12-aarch64.tar.gz", sum, 700_000_000L), asset("GE-Proton11-12-x86_64.tar.gz", sum)))
            .put(release("GE-Proton11-11", asset("GE-Proton11-11-x86_64.tar.gz", sum)))
            .put(release("GE-Proton11-10", asset("GE-Proton11-10-aarch64.tar.gz")))
            .put(release("GE-Proton11-9", asset("GE-Proton11-9-aarch64.tar.gz"), asset("GE-Proton11-9-aarch64.sha512sum")))
            .put(release("GE-Proton11-8", asset("GE-Proton11-8-aarch64.tar.gz", sum), draft = true))
        val all = ProtonExtras.pickAll(tool("ge"), listing)
        // prerelease, draft, no ARM64 build and no checksum at all (11-10: install() would refuse it) are left out
        assertEquals(listOf("GE-Proton11-12", "GE-Proton11-9"), all.map { it.tag })
        assertEquals("GE-Proton11-12-aarch64.tar.gz", all[0].name)
        assertEquals(700_000_000L, all[0].size)
        assertEquals("ab".repeat(32), all[0].sha256)
        assertNull(all[1].sha256)
        assertTrue(all[1].sha512!!.endsWith("GE-Proton11-9-aarch64.sha512sum"))
    }

    @Test
    fun cachyosProton10Arm64BuildsAreReachable() {
        val listing = JSONArray()
            .put(release("cachyos-11.0-20261015-slr", asset("proton-cachyos-11.0-20261015-slr-arm64.tar.xz", sum)))
            .put(release("cachyos-10.0-sunset-slr", asset("proton-cachyos-10.0-sunset-slr-x86_64.tar.xz", sum),
                asset("proton-cachyos-10.0-sunset-slr-arm64.tar.xz", sum)))
        assertEquals(listOf("cachyos-11.0-20261015-slr", "cachyos-10.0-sunset-slr"),
            ProtonExtras.pickAll(tool("cachyos"), listing).map { it.tag })
    }

    @Test
    fun everyDroidDeckProtonBuildIsListedAndTheValidatedOnesAreMarkedTested() {
        val own = tool("droiddeck")
        fun dd(v: String) = release("DroidDeck-Proton-$v", asset("DroidDeck-Proton-$v-aarch64.tar.gz", sum))
        val listing = JSONArray().put(dd("11-12.2")).put(dd("11-12.1")).put(dd("11-11.11")).put(dd("11-11.10")).put(dd("11-7.5"))
            .put(release("DroidDeck-Proton-11-11.3", asset("DroidDeck-Proton-11-11.3-aarch64.tar.gz", sum), prerelease = true))
        val listed = ProtonExtras.pickAll(own, listing)
        assertEquals(listOf("DroidDeck-Proton-11-12.2", "DroidDeck-Proton-11-12.1", "DroidDeck-Proton-11-11.11",
            "DroidDeck-Proton-11-11.10", "DroidDeck-Proton-11-7.5"), listed.map { it.tag })
        val choices = ProtonExtras.choicesFrom(own, listed, installed = listOf("DroidDeck-Proton-11-11.11"), validated = ProtonExtras.VALIDATED_OWN)
        // 11-11.10 is back within reach for a player who has 11-11.11 (Resident Evil 5)
        assertEquals(listOf("DroidDeck-Proton-11-12.2", "DroidDeck-Proton-11-12.1", "DroidDeck-Proton-11-11.10", "DroidDeck-Proton-11-7.5"),
            choices.map { it.tag })
        // Nexus: 11-12.1 is validated too (the shipped default, acb4d0d)
        assertEquals(listOf(false, true, true, false), choices.map { it.tested })
        // GE-Proton and proton-cachyos carry no MaliBridge test claim either way
        val ge = ProtonExtras.choicesFrom(tool("ge"), listOf(ProtonExtras.Asset("GE-Proton11-5", "x", "https://x", null, 1L, "ab".repeat(32))),
            emptyList(), ProtonExtras.VALIDATED_OWN)
        assertEquals(listOf<Boolean?>(null), ge.map { it.tested })
    }

    @Test
    fun anExactInstallTakesOnlyTheTagAskedForAndAnyDroidDeckProtonBuild() {
        val own = tool("droiddeck")
        val untested = release("DroidDeck-Proton-11-14.8", asset("DroidDeck-Proton-11-14.8-aarch64.tar.gz", sum))
        // the player tapped it: it is installed although it is not validated (no fallback to another build)
        assertEquals("DroidDeck-Proton-11-14.8", ProtonExtras.exactPick(own, untested, "DroidDeck-Proton-11-14.8")?.tag)
        assertNull(ProtonExtras.exactPick(own, untested, "DroidDeck-Proton-11-11.10"))
        // a release with no checksum is refused here as install() would refuse it
        assertNull(ProtonExtras.exactPick(tool("ge"), release("GE-Proton11-5", asset("GE-Proton11-5-aarch64.tar.gz")), "GE-Proton11-5"))
        assertNull(ProtonExtras.exactPick(tool("ge"), release("GE-Proton11-5", asset("GE-Proton11-5-aarch64.tar.gz", sum), prerelease = true), "GE-Proton11-5"))
        // every automatic path keeps the pin: the asked tag only when validated, then the list
        val pin = ProtonExtras.VALIDATED_OWN
        assertEquals(listOf("DroidDeck-Proton-11-11.11", "DroidDeck-Proton-11-12.1", "DroidDeck-Proton-11-11.10"), ProtonExtras.pinnedTries("DroidDeck-Proton-11-11.11", pin))
        assertEquals(pin, ProtonExtras.pinnedTries("DroidDeck-Proton-11-14.8", pin))
        assertNull(ProtonExtras.pickAsset(own, JSONArray().put(untested)))
    }

    @Test
    fun anUntestedDroidDeckProtonBuildIsAlwaysThePlayersPickAndIsNeverTidiedAway() {
        // Nexus ships 11-12.1 first (acb4d0d); this mechanism is tested with MaliBridge 0.5.7's list, where 11-11.11 is the newest.
        ProtonExtras.validatedOwn = listOf("DroidDeck-Proton-11-11.10", "DroidDeck-Proton-11-11.11")
        val own = tool("droiddeck")
        installTool("DroidDeck-Proton-11-11.10")
        installTool("DroidDeck-Proton-11-11.11")
        installTool("DroidDeck-Proton-11-9.1")
        // nothing uses 11-9.1: today's tidy would delete it right after the player installed it
        assertEquals(listOf("DroidDeck-Proton-11-9.1"), ProtonExtras.removable(context, own))
        ProtonExtras.markPicked(context, "DroidDeck-Proton-11-9.1", "DroidDeck-Proton-11-9.1")
        assertTrue(ProtonExtras.picked(context, "DroidDeck-Proton-11-9.1"))
        assertTrue(ProtonExtras.removable(context, own).isEmpty())
        // newer than every validated build and than anything known: still the player's pick, not an ordinary install
        installTool("DroidDeck-Proton-11-12.8")
        ProtonExtras.markPicked(context, "DroidDeck-Proton-11-12.8", "DroidDeck-Proton-11-12.8")
        assertTrue(ProtonExtras.picked(context, "DroidDeck-Proton-11-12.8"))
        // a validated build picked is the player's pick too when an installed validated build is newer
        ProtonExtras.markPicked(context, "DroidDeck-Proton-11-11.10", "DroidDeck-Proton-11-11.10")
        assertTrue(ProtonExtras.picked(context, "DroidDeck-Proton-11-11.10"))
        // the app installs nothing on its own for DroidDeck-Proton here (validated builds are there)
        assertNull(ProtonExtras.autoUpdate(context, own))
        // removing it by hand clears the mark
        ProtonExtras.remove(context, own, "DroidDeck-Proton-11-9.1")
        assertFalse(ProtonExtras.picked(context, "DroidDeck-Proton-11-9.1"))
    }

    @Test
    fun theChoicesLeaveOutWhatIsInstalledAndNameTheNewest() {
        val listed = listOf("GE-Proton11-12", "GE-Proton11-9", "GE-Proton11-5").map {
            ProtonExtras.Asset(it, "$it-aarch64.tar.gz", "https://x/$it", null, 1L, "ab".repeat(32))
        }
        val choices = ProtonExtras.choicesFrom(tool("ge"), listed, installed = listOf("GE-Proton11-9"), validated = ProtonExtras.VALIDATED_OWN)
        assertEquals(listOf("GE-Proton11-12", "GE-Proton11-5"), choices.map { it.asset.tag })
        assertEquals(listOf(true, false), choices.map { it.newest })
    }

    private fun latest(id: String, tag: String) =
        File(context.filesDir, "proton-latest.json").writeText(JSONObject().put(id, JSONObject().put("tag", tag).put("at", System.currentTimeMillis())).toString())

    @Test
    fun aPickedOldBuildDoesNotPullTheNewestInBehindThePlayersBack() {
        val ge = tool("ge")
        latest("ge", "GE-Proton11-12")
        installTool("GE-Proton11-5")
        ProtonExtras.markPicked(context, "GE-Proton11-5", "GE-Proton11-5")
        assertNull(ProtonExtras.autoUpdate(context, ge))
        // the Proton list still offers the update; the player can tap it
        assertEquals("GE-Proton11-12", ProtonExtras.update(context, ge))
    }

    @Test
    fun aBuildThePlayerDidNotPickStillUpdatesAsBefore() {
        val ge = tool("ge")
        latest("ge", "GE-Proton11-12")
        installTool("GE-Proton11-10")
        assertEquals("GE-Proton11-12", ProtonExtras.autoUpdate(context, ge))
        installTool("GE-Proton11-5")
        ProtonExtras.markPicked(context, "GE-Proton11-5", "GE-Proton11-5")
        assertEquals("GE-Proton11-12", ProtonExtras.autoUpdate(context, ge))
    }

    @Test
    fun pickingTheNewestIsAnOrdinaryInstallAndRemovingClearsTheMark() {
        val ge = tool("ge")
        latest("ge", "GE-Proton11-12")
        installTool("GE-Proton11-12")
        ProtonExtras.markPicked(context, "GE-Proton11-12", "GE-Proton11-12")
        assertFalse(ProtonExtras.picked(context, "GE-Proton11-12"))
        installTool("GE-Proton11-5")
        ProtonExtras.markPicked(context, "GE-Proton11-5", "GE-Proton11-5")
        assertTrue(ProtonExtras.picked(context, "GE-Proton11-5"))
        ProtonExtras.remove(context, ge, "GE-Proton11-5")
        assertFalse(ProtonExtras.picked(context, "GE-Proton11-5"))
    }

    @Test
    fun diskUseCountsEveryFileOfABuild() {
        val dir = installTool("GE-Proton11-5")
        File(dir, "files/bin").mkdirs()
        File(dir, "files/bin/wine").writeBytes(ByteArray(3000))
        File(dir, "proton").writeBytes(ByteArray(1000))
        val vdfs = File(dir, "toolmanifest.vdf").length() + File(dir, "compatibilitytool.vdf").length()
        assertEquals(4000L + vdfs, ProtonExtras.diskUse(dir))
    }
}
