package com.droiddeck.launcher.session

import com.droiddeck.launcher.runtime.LinuxRuntime
import org.json.JSONArray
import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config
import java.io.File

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class ProtonExtrasTest {
    @get:Rule val temp = TemporaryFolder()

    // The update mechanics are tested unpinned; the pin (VALIDATED_OWN) has its own tests below.
    @org.junit.Before fun unpinned() { ProtonExtras.validatedOwn = null; com.droiddeck.launcher.runtime.ForeverPlusBundle.installsProton = false }
    @org.junit.After fun pinned() { ProtonExtras.validatedOwn = ProtonExtras.VALIDATED_OWN; com.droiddeck.launcher.runtime.ForeverPlusBundle.installsProton = null }

    private fun tool(id: String) = ProtonExtras.tools.single { it.id == id }

    private fun asset(name: String, digest: String? = null) = JSONObject()
        .put("name", name)
        .put("browser_download_url", "https://github.com/o/r/releases/download/t/$name")
        .put("size", 625_775_670L)
        .apply { if (digest != null) put("digest", digest) }

    private fun release(tag: String, vararg assets: JSONObject, prerelease: Boolean = false, draft: Boolean = false) = JSONObject()
        .put("tag_name", tag).put("prerelease", prerelease).put("draft", draft).put("published_at", "2026-11-12T00:00:00Z")
        .put("assets", JSONArray().apply { assets.forEach { put(it) } })

    private fun droiddeckRelease(ver: String, prerelease: Boolean = false) = release(
        "DroidDeck-Proton-$ver",
        asset("DroidDeck-Proton-$ver-aarch64.build-info.json"),
        asset("DroidDeck-Proton-$ver-aarch64.sha512sum"),
        asset("DroidDeck-Proton-$ver-aarch64.tar.gz"),
        prerelease = prerelease,
    )

    private fun installTool(parent: File, name: String) = File(parent, name).apply {
        mkdirs()
        File(this, "toolmanifest.vdf").writeText("\"manifest\" { \"commandline\" \"/proton %verb%\" }")
        File(this, "compatibilitytool.vdf").writeText("\"from_oslist\" \"windows\"")
        File(this, "proton").apply { writeText(""); setExecutable(true) }
    }

    @Test
    fun experimentalRowsUseTheReleaseNameAndTagDetail() {
        val current = release("DroidDeck-Bionic-12.8-r34", asset("DroidDeck-Bionic-12.8-r34-aarch64.tar.xz"), prerelease = true)
            .put("name", "DroidDeck Bionic 12.8 r34")
        val selectedAsset = ProtonExtras.assetOf(tool("droiddeck"), current, experimental = true)!!
        val selected = ProtonExtras.assets(tool("droiddeck"), JSONArray().put(current), true).single()
        assertEquals("DroidDeck-Bionic-12.8-r34-aarch64.tar.xz", selectedAsset.name)
        assertEquals("DroidDeck Bionic 12.8 r34", selected.releaseName)
        assertEquals("DroidDeck-Bionic-12.8-r34", selected.tag)
    }

    @Test
    fun experimentalAssetsIgnoreChecksumSidecars() {
        val sidecarOnly = release("DroidDeck-Bionic-12.8-r36", asset("DroidDeck-Bionic-12.8-r36-aarch64.tar.xz.sha512sum"))
        assertEquals(null, ProtonExtras.assetOf(tool("droiddeck"), sidecarOnly, experimental = true))
    }

    @Test
    fun experimentalAssetsSkipOtherArchitectures() {
        val foreign = release("DroidDeck-Bionic-12.8-r37", asset("DroidDeck-Bionic-12.8-r37-x86_64.tar.xz"), asset("DroidDeck-Bionic-12.8-r37-amd64.tar.gz"), prerelease = true)
        val mixed = release("DroidDeck-Bionic-12.8-r38", asset("DroidDeck-Bionic-12.8-r38-x86_64.tar.xz"), asset("DroidDeck-Bionic-12.8-r38.tar.xz"), prerelease = true)
        val named = release("DroidDeck-Bionic-12.8-r39", asset("DroidDeck-Bionic-12.8-r39-aarch64.tar.xz"), asset("DroidDeck-Bionic-12.8-r39-x86_64.tar.xz"), prerelease = true)
        assertEquals(null, ProtonExtras.assetOf(tool("droiddeck"), foreign, experimental = true))
        assertEquals("DroidDeck-Bionic-12.8-r38.tar.xz", ProtonExtras.assetOf(tool("droiddeck"), mixed, experimental = true)!!.name)
        assertEquals("DroidDeck-Bionic-12.8-r39-aarch64.tar.xz", ProtonExtras.assetOf(tool("droiddeck"), named, experimental = true)!!.name)
        assertTrue(ProtonExtras.assets(tool("droiddeck"), JSONArray().put(foreign), true).isEmpty())
    }

    @Test
    fun theSourcesInOrder() {
        assertEquals(listOf("ge", "cachyos", "droiddeck", "bionic"), ProtonExtras.tools.map { it.id })
        val droiddeck = tool("droiddeck")
        assertEquals("DroidDeck-Proton", droiddeck.name)
        assertEquals("DroidDeck-Proton", droiddeck.prefix)
        assertEquals("Droid-Deck/DroidDeck-Proton", droiddeck.repo)
        assertTrue(droiddeck.assetPattern.containsMatchIn("DroidDeck-Proton-11-7.5-aarch64.tar.gz"))
        assertTrue(droiddeck.assetPattern.containsMatchIn("DroidDeck-Proton-11-8-aarch64.tar.xz"))
        assertFalse(droiddeck.assetPattern.containsMatchIn("DroidDeck-Proton-11-7.5-aarch64.sha512sum"))
        assertFalse(droiddeck.assetPattern.containsMatchIn("DroidDeck-Proton-11-7.5-aarch64.build-info.json"))
        assertFalse(tool("cachyos").assetPattern.containsMatchIn("proton-cachyos-11.0-20261005-slr-x86_64.tar.xz"))
    }

    @Test
    fun bionicAndDroidDeckProtonShareTheReleasesButNotTheirArchives() {
        val bionic = tool("bionic")
        assertEquals("DroidDeck-Bionic", bionic.prefix)
        assertEquals("Droid-Deck/DroidDeck-Proton", bionic.repo)
        assertTrue(bionic.assetPattern.containsMatchIn("DroidDeck-Bionic-12.8-r3-aarch64.tar.xz"))
        assertFalse(bionic.assetPattern.containsMatchIn("DroidDeck-Proton-11-12.8-aarch64.tar.gz"))
        assertFalse(bionic.assetPattern.containsMatchIn("DroidDeck-Bionic-12.8-r3-aarch64.sha512sum"))
        assertFalse(tool("droiddeck").assetPattern.containsMatchIn("DroidDeck-Bionic-12.8-r3-aarch64.tar.xz"))
    }

    @Test
    fun bionicTakesItsPrereleaseAndDroidDeckProtonSkipsIt() {
        val releases = JSONArray()
            .put(release("DroidDeck-Bionic-12.8-r3", asset("DroidDeck-Bionic-12.8-r3-aarch64.sha512sum"),
                asset("DroidDeck-Bionic-12.8-r3-aarch64.tar.xz"), prerelease = true))
            .put(droiddeckRelease("11-12.8"))
        val bionic = ProtonExtras.pickAsset(tool("bionic"), releases)!!
        assertEquals("DroidDeck-Bionic-12.8-r3-aarch64.tar.xz", bionic.name)
        assertTrue(bionic.sha512!!.endsWith("DroidDeck-Bionic-12.8-r3-aarch64.sha512sum"))
        assertEquals("DroidDeck-Proton-11-12.8-aarch64.tar.gz", ProtonExtras.pickAsset(tool("droiddeck"), releases)!!.name)
    }

    @Test
    fun theTarballAndItsSha512FileArePicked() {
        val picked = ProtonExtras.pickAsset(tool("droiddeck"), JSONArray().put(droiddeckRelease("11-7.5")))!!
        assertEquals("DroidDeck-Proton-11-7.5", picked.tag)
        assertEquals("DroidDeck-Proton-11-7.5-aarch64.tar.gz", picked.name)
        assertEquals("https://github.com/o/r/releases/download/t/DroidDeck-Proton-11-7.5-aarch64.sha512sum", picked.sha512)
        assertEquals(625_775_670L, picked.size)
        assertNull(picked.sha256)
    }

    @Test
    fun ownExperimentalReleaseUsesItsCurrentBionicTarballShape() {
        val current = release("DroidDeck-Bionic-12.8-r34", asset("DroidDeck-Bionic-12.8-r34-aarch64.tar.xz"), asset("DroidDeck-Bionic-12.8-r34-aarch64.sha512sum"), prerelease = true)
        val rows = ProtonExtras.assets(tool("droiddeck"), JSONArray().put(current), prerelease = true)
        assertEquals(listOf("DroidDeck-Bionic-12.8-r34"), rows.map { it.tag })
        assertTrue(ProtonExtras.assets(tool("droiddeck"), JSONArray().put(release("DroidDeck-Bionic-12.8-r35", asset("DroidDeck-Bionic-12.8-r35-aarch64.sha512sum"), prerelease = true)), true).isEmpty())
    }

    @Test
    fun githubsDigestIsKeptBesideTheSha512File() {
        val sum = "ab".repeat(32)
        val release = release("GE-Proton11-7", asset("GE-Proton11-7-x86_64.tar.gz"), asset("GE-Proton11-7-aarch64.sha512sum"),
            asset("GE-Proton11-7-aarch64.tar.gz", "sha256:$sum"))
        val picked = ProtonExtras.pickAsset(tool("ge"), JSONArray().put(release))!!
        assertEquals("GE-Proton11-7-aarch64.tar.gz", picked.name)
        assertEquals(sum, picked.sha256)
        assertTrue(picked.sha512!!.endsWith("GE-Proton11-7-aarch64.sha512sum"))
    }

    @Test
    fun prereleasesDraftsAndReleasesWithoutAnArm64BuildAreSkipped() {
        val releases = JSONArray()
            .put(droiddeckRelease("11-8", prerelease = true))
            .put(release("DroidDeck-Proton-11-7.9", asset("DroidDeck-Proton-11-7.9-aarch64.tar.gz"), draft = true))
            .put(release("DroidDeck-Proton-11-7.8", asset("DroidDeck-Proton-11-7.8-x86_64.tar.gz")))
            .put(droiddeckRelease("11-7.5"))
        assertEquals("DroidDeck-Proton-11-7.5", ProtonExtras.pickAsset(tool("droiddeck"), releases)?.tag)
        assertNull(ProtonExtras.pickAsset(tool("droiddeck"), JSONArray().put(droiddeckRelease("11-8", prerelease = true))))
    }

    @Test
    fun versionsCompareByTheirNumbers() {
        val sorted = listOf("GE-Proton11-10", "GE-Proton10-25", "GE-Proton11-9", "GE-Proton11-1")
            .sortedWith { a, b -> ProtonExtras.compareVersions(a, b) }
        assertEquals(listOf("GE-Proton10-25", "GE-Proton11-1", "GE-Proton11-9", "GE-Proton11-10"), sorted)
        assertTrue(ProtonExtras.compareVersions("DroidDeck-Proton 11-7.5", "DroidDeck-Proton 11-7.10") < 0)
        assertTrue(ProtonExtras.compareVersions("DroidDeck-Proton 11-7.10", "DroidDeck-Proton 11-8") < 0)
        assertTrue(ProtonExtras.compareVersions("DroidDeck-Proton 11-7", "DroidDeck-Proton 11-7.1") < 0)
        assertTrue(ProtonExtras.compareVersions("cachyos-11.0-20260703-slr", "cachyos-11.0-20261005-slr") < 0)
        assertTrue(ProtonExtras.compareVersions("cachyos-10.0-sunset-slr", "cachyos-11.0-20260601-slr") < 0)
        assertEquals(listOf(11L, 7L), ProtonExtras.versionKey("GE-Proton11-7-aarch64"))
        assertEquals(listOf(11L, 0L, 20261005L), ProtonExtras.versionKey("proton-cachyos-11.0-20261005-slr-arm64"))
        assertEquals(listOf(11L, 7L, 5L), ProtonExtras.versionKey("DroidDeck-Proton 11-7.5"))
        assertEquals(ProtonExtras.versionKey("DroidDeck-Proton-11-7.5"), ProtonExtras.versionKey("DroidDeck-Proton 11-7.5"))
    }

    @Test
    fun installedBuildsAreFoundByPrefixNewestLast() {
        val tools = temp.newFolder("compatibilitytools.d")
        for (name in listOf("GE-Proton11-10", "GE-Proton11-9", "DroidDeck-Proton 11-7.10", "DroidDeck-Proton 11-7.5",
                "droiddeck-proton-arm64", "droiddeck-proton-11-arm64", "proton-cachyos-11.0-20261005-slr-arm64")) installTool(tools, name)
        File(tools, "DroidDeck-Proton 11-6").mkdirs()
        assertEquals(listOf("GE-Proton11-9", "GE-Proton11-10"), ProtonExtras.installedIn(tools, tool("ge")))
        assertEquals(listOf("DroidDeck-Proton 11-7.5", "DroidDeck-Proton 11-7.10"), ProtonExtras.installedIn(tools, tool("droiddeck")))
        assertEquals(listOf("proton-cachyos-11.0-20261005-slr-arm64"), ProtonExtras.installedIn(tools, tool("cachyos")))
        assertEquals(emptyList<String>(), ProtonExtras.installedIn(File(tools, "missing"), tool("ge")))
    }

    @Test
    fun interruptedBuildsAreNotReportedAsInstalled() {
        val tools = temp.newFolder("compatibilitytools.d")
        installTool(tools, "GE-Proton11-10")
        File(tools, "GE-Proton11-11").apply {
            mkdirs()
            File(this, "toolmanifest.vdf").writeText("\"manifest\" { \"commandline\" \"/proton %verb%\" }")
        }
        assertEquals(listOf("GE-Proton11-10"), ProtonExtras.installedIn(tools, tool("ge")))
    }

    @Test
    fun anUpdateIsANewerReleaseThanTheNewestInstalledBuild() {
        assertEquals("DroidDeck-Proton-11-7.6", ProtonExtras.updateFor(listOf("DroidDeck-Proton 11-7.5"), "DroidDeck-Proton-11-7.6"))
        assertEquals("DroidDeck-Proton-11-7.10", ProtonExtras.updateFor(listOf("DroidDeck-Proton-11-7.9"), "DroidDeck-Proton-11-7.10"))
        assertNull(ProtonExtras.updateFor(listOf("DroidDeck-Proton 11-7.5"), "DroidDeck-Proton-11-7.5"))
        assertNull(ProtonExtras.updateFor(listOf("DroidDeck-Proton 11-7.5", "DroidDeck-Proton-11-7.6"), "DroidDeck-Proton-11-7.6"))
        assertNull(ProtonExtras.updateFor(listOf("GE-Proton11-10"), "GE-Proton11-9"))
        assertNull(ProtonExtras.updateFor(listOf("GE-Proton11-7-aarch64"), "GE-Proton11-7"))
        assertEquals("GE-Proton11-10", ProtonExtras.updateFor(listOf("GE-Proton11-7-aarch64", "GE-Proton11-9"), "GE-Proton11-10"))
        assertEquals("cachyos-11.0-20261101-slr", ProtonExtras.updateFor(listOf("proton-cachyos-11.0-20261005-slr-arm64"), "cachyos-11.0-20261101-slr"))
        assertNull(ProtonExtras.updateFor(listOf("proton-cachyos-11.0-20261005-slr-arm64"), "cachyos-10.0-sunset-slr"))
        assertNull(ProtonExtras.updateFor(emptyList(), "GE-Proton11-10"))
        assertNull(ProtonExtras.updateFor(listOf("GE-Proton11-7"), null))
    }

    @Test
    fun aRecentCheckIsReusedAndComparedWithTheInstalledBuild() {
        val context = RuntimeEnvironment.getApplication()
        val tools = File(LinuxRuntime.rootDir(context), "root/.local/share/Steam/compatibilitytools.d")
        installTool(tools, "DroidDeck-Proton 11-7.5")
        installTool(tools, "GE-Proton11-7")
        val now = 1_800_000_000_000L
        val latest = JSONObject()
            .put("ge", JSONObject().put("tag", "GE-Proton11-7").put("at", now - 60_000))
            .put("cachyos", JSONObject().put("tag", "cachyos-11.0-20261005-slr").put("at", now - 60_000))
            .put("droiddeck", JSONObject().put("tag", "DroidDeck-Proton-11-7.6").put("at", now - ProtonExtras.CHECK_EVERY_MS + 60_000))
        File(context.filesDir, "proton-latest.json").writeText(latest.toString())
        assertFalse(ProtonExtras.checkLatest(context, now = now))
        assertEquals("DroidDeck-Proton-11-7.6", ProtonExtras.update(context, tool("droiddeck")))
        assertNull(ProtonExtras.update(context, tool("ge")))
        assertNull(ProtonExtras.update(context, tool("cachyos")))
        assertEquals(listOf("DroidDeck-Proton 11-7.5"), ProtonExtras.installedTags(context, tool("droiddeck")))
        File(context.filesDir, "proton-extras.json").writeText(JSONObject().put("DroidDeck-Proton 11-7.5", "DroidDeck-Proton-11-7.6").toString())
        assertEquals(listOf("DroidDeck-Proton-11-7.6"), ProtonExtras.installedTags(context, tool("droiddeck")))
        assertNull(ProtonExtras.update(context, tool("droiddeck")))
    }

    @Test
    fun removingDeletesLinksButNeverWhatTheyPointTo() {
        val context = RuntimeEnvironment.getApplication()
        val tools = File(LinuxRuntime.rootDir(context), "root/.local/share/Steam/compatibilitytools.d")
        val outside = temp.newFolder("outside").apply { File(this, "keep.txt").writeText("x") }
        for (name in listOf("DroidDeck-Bionic-12.8-r3", "DroidDeck-Bionic-12.8-r5")) {
            val dosdevices = File(installTool(tools, name), "files/default_pfx/dosdevices").apply { mkdirs() }
            java.nio.file.Files.createSymbolicLink(File(dosdevices, "z:").toPath(), outside.toPath())
        }
        ProtonExtras.removeOlder(context, tool("bionic"))
        ProtonExtras.remove(context, tool("bionic"), "DroidDeck-Bionic-12.8-r5")
        assertFalse(File(tools, "DroidDeck-Bionic-12.8-r3").exists())
        assertFalse(File(tools, "DroidDeck-Bionic-12.8-r5").exists())
        assertTrue(File(outside, "keep.txt").isFile)
    }

    @Test
    fun removingDeletesOneBuildOrEveryOlderOne() {
        val context = RuntimeEnvironment.getApplication()
        val tools = File(LinuxRuntime.rootDir(context), "root/.local/share/Steam/compatibilitytools.d")
        for (name in listOf("DroidDeck-Proton 11-7.5", "DroidDeck-Proton 11-7.6", "DroidDeck-Proton 11-7.10", "GE-Proton11-7")) installTool(tools, name)
        ProtonExtras.remove(context, tool("droiddeck"), "DroidDeck-Proton 11-7.6")
        assertEquals(listOf("DroidDeck-Proton 11-7.5", "DroidDeck-Proton 11-7.10"), ProtonExtras.installedAll(context, tool("droiddeck")))
        ProtonExtras.remove(context, tool("droiddeck"), "GE-Proton11-7")
        assertTrue(File(tools, "GE-Proton11-7").isDirectory)
        assertEquals(listOf("DroidDeck-Proton 11-7.5", "DroidDeck-Proton 11-7.10"), ProtonExtras.installedAll(context, tool("droiddeck")))
        ProtonExtras.removeOlder(context, tool("droiddeck"))
        assertEquals(listOf("DroidDeck-Proton 11-7.10"), ProtonExtras.installedAll(context, tool("droiddeck")))
        assertEquals("DroidDeck-Proton 11-7.10", ProtonExtras.installed(context, tool("droiddeck")))
    }

    @Test
    fun removingABuildDropsItsStoredOriginalsAndSelections() {
        val context = RuntimeEnvironment.getApplication()
        val tools = File(LinuxRuntime.rootDir(context), "root/.local/share/Steam/compatibilitytools.d")
        File(LinuxRuntime.rootDir(context), "root/.local/share/droiddeck-components").mkdirs()
        installTool(tools, "GE-Proton11-7")
        val kept = installTool(tools, "GE-Proton11-8").apply {
            File(this, "files/lib/wine").mkdirs()
            File(this, "proton").writeText("")
        }
        val originals = File(context.filesDir, "components/originals")
        for (id in listOf("GE-Proton11-7", "GE-Proton11-8")) File(originals, "$id/$id/dxvk.wcp").apply { parentFile?.mkdirs(); writeText("x") }
        val pick = JSONObject().put("dxvk", JSONObject().put("file", "dxvk.wcp").put("protonVersion", "GE-Proton11-7"))
        File(context.filesDir, "components/state.json").writeText(JSONObject()
            .put("active", JSONObject().put("GE-Proton11-7", pick).put("GE-Proton11-8", pick))
            .put("queued", JSONObject().put("GE-Proton11-7", pick)).toString())
        ProtonExtras.remove(context, tool("ge"), "GE-Proton11-7")
        assertFalse(File(originals, "GE-Proton11-7").exists())
        assertTrue(File(originals, "GE-Proton11-8/GE-Proton11-8/dxvk.wcp").isFile)
        val state = JSONObject(File(context.filesDir, "components/state.json").readText())
        assertFalse(state.getJSONObject("active").has("GE-Proton11-7"))
        assertFalse(state.getJSONObject("queued").has("GE-Proton11-7"))
        assertTrue(state.getJSONObject("active").has("GE-Proton11-8"))
        assertTrue(ComponentsManager.forgetProton(context, kept.name))
        assertTrue(File(originals, "GE-Proton11-8/GE-Proton11-8/dxvk.wcp").isFile)
        val published = File(LinuxRuntime.rootDir(context), "root/.local/share/droiddeck-components/desired.tsv")
        published.appendText("*\tExperimental-Gone\t11\tdxvk\tfiles/lib/wine/dxvk/x86_64-windows/dxgi.dll\t-\t-\n")
        File(originals, "Experimental-Gone/11/dxvk.wcp").apply { parentFile?.mkdirs(); writeText("x") }
        assertTrue(ComponentsManager.forgetProton(context, "Experimental-Gone"))
        assertFalse(published.readLines().any { "Experimental-Gone" in it })
        assertFalse(File(originals, "Experimental-Gone").exists())

        val store = File(LinuxRuntime.rootDir(context), "root/.local/share/droiddeck-components/store")
        File(originals, "Experimental-Stale/11/dxvk.wcp").apply { parentFile?.mkdirs(); writeText("x") }
        val stale = File(store, "original-Experimental-Stale-11-dxvk").apply { mkdirs(); File(this, ".complete").writeText("1\n") }
        val other = File(store, "original-Experimental-Stale-2-11-dxvk").apply { mkdirs(); File(this, ".complete").writeText("1\n") }
        File(originals, "Experimental-Stale/2-11/dxvk.wcp").apply { parentFile?.mkdirs(); writeText("x") }
        published.appendText("*\tExperimental-Stale-2\t11\tdxvk\tfiles/a.dll\t0\t/root/.local/share/droiddeck-components/store/${other.name}/files/a.dll\n")
        assertTrue(ComponentsManager.forgetProton(context, "Experimental-Stale"))
        assertFalse(stale.exists())
        assertTrue(File(other, ".complete").isFile)
        assertFalse(File(originals, "Experimental-Stale").exists())
    }

    @Test
    fun anInstallTakesTheUsersProtonSettingsFileAndRemovesOnlyUnusedBuilds() {
        val context = RuntimeEnvironment.getApplication()
        val tools = File(LinuxRuntime.rootDir(context), "root/.local/share/Steam/compatibilitytools.d")
        tools.deleteRecursively()
        File(LinuxRuntime.rootDir(context), "root/.local/share/droiddeck-compat").deleteRecursively()
        File(LinuxRuntime.rootDir(context), "root/.local/share/Steam/config").deleteRecursively()
        File(installTool(tools, "DroidDeck-Proton 11-11.1"), "user_settings.py").writeText("old")
        File(installTool(tools, "DroidDeck-Proton 11-11.4"), "user_settings.py").writeText("mine")
        for (name in listOf("DroidDeck-Proton 11-11.1", "DroidDeck-Proton 11-11.4"))
            File(tools, "$name/compatibilitytool.vdf").writeText(vdf(name.replace(' ', '-')))
        installTool(tools, "DroidDeck-Proton 11-11.5")
        ProtonExtras.settleAfterInstall(context, tool("droiddeck"), "DroidDeck-Proton 11-11.5")
        assertEquals(listOf("DroidDeck-Proton 11-11.5"), ProtonExtras.installedAll(context, tool("droiddeck")))
        assertEquals("mine", File(tools, "DroidDeck-Proton 11-11.5/user_settings.py").readText())
    }

    // as a real build's file: 0.7.1 counts a build as usable only with a Windows from_oslist (ProtonExtras.usable)
    private fun vdf(internal: String) = "\"compatibilitytools\"\n{\n  \"compat_tools\"\n  {\n    \"$internal\" // Internal name\n    {\n      \"from_oslist\" \"windows\"\n    }\n  }\n}\n"

    private fun mapping(vararg entries: Pair<String, String>) =
        "\"InstallConfigStore\" { \"Software\" { \"Valve\" { \"Steam\" { \"CompatToolMapping\" { " +
            entries.joinToString(" ") { (app, name) -> "\"$app\" { \"name\" \"$name\" \"config\" \"\" \"priority\" \"250\" }" } + " } } } } }"

    // 11-04 golden: DroidDeck-Proton 11-12.1 appeared upstream; v0.5.5.2 moved the app's picks to it and deleted 11-11.x.
    @Test
    fun aBuildAGameOrAPickIsOnIsNeverRemovedAndNothingIsMoved() {
        ProtonExtras.validatedOwn = listOf("DroidDeck-Proton-11-11.10", "DroidDeck-Proton-11-11.11")
        val context = RuntimeEnvironment.getApplication()
        val root = LinuxRuntime.rootDir(context)
        val tools = File(root, "root/.local/share/Steam/compatibilitytools.d").apply { deleteRecursively() }
        val compat = File(root, "root/.local/share/droiddeck-compat").apply { deleteRecursively(); mkdirs() }
        for (v in listOf("11-11.8", "11-11.9", "11-11.10", "11-11.11", "11-12.1")) {
            File(installTool(tools, "DroidDeck-Proton $v"), "compatibilitytool.vdf").writeText(vdf("DroidDeck-Proton-$v"))
        }
        File(root, "root/.local/share/Steam/config").mkdirs()
        File(root, "root/.local/share/Steam/config/config.vdf").writeText(mapping("0" to "DroidDeck-Proton-11-11.10", "42" to "DroidDeck-Proton-11-11.10"))
        val games = """{"version":1,"games":{"43":{"valve":false,"dir":"DroidDeck-Proton 11-11.9"}}}"""
        File(compat, "games.json").writeText(games)
        File(compat, "state.json").writeText("""{"default":"DroidDeck-Proton-11-11.10","tools":[{"name":"DroidDeck-Proton-11-11.8"}],"own_builds":["DroidDeck-Proton-11-11.8"]}""")
        ProtonExtras.tidy(context)
        // 11-11.8: nothing uses it (the catalog lists in state.json don't count). 11-11.9: the app's pick for 43. 11-11.10: game 42
        // and the default. 11-11.11: the newest validated. 11-12.1: the newest installed.
        assertEquals(listOf("DroidDeck-Proton 11-11.9", "DroidDeck-Proton 11-11.10", "DroidDeck-Proton 11-11.11", "DroidDeck-Proton 11-12.1"),
            ProtonExtras.installedAll(context, tool("droiddeck")))
        assertEquals(games, File(compat, "games.json").readText())
        assertTrue(File(root, "root/.local/share/Steam/config/config.vdf").readText().contains("\"42\" { \"name\" \"DroidDeck-Proton-11-11.10\""))
        // a state file that cannot be read keeps everything
        File(compat, "state.json").writeText("{not json")
        File(installTool(tools, "DroidDeck-Proton 11-11.7"), "compatibilitytool.vdf").writeText(vdf("DroidDeck-Proton-11-11.7"))
        assertTrue(ProtonExtras.removable(context, tool("droiddeck")).isEmpty())
    }

    @Test
    fun underThePinOnlyValidatedBuildsAreOfferedAndInstalled() {
        val pin = listOf("DroidDeck-Proton-11-11.10", "DroidDeck-Proton-11-11.11")
        ProtonExtras.validatedOwn = pin
        val context = RuntimeEnvironment.getApplication()
        assertEquals("DroidDeck-Proton-11-11.11", ProtonExtras.pinnedLatest())
        assertEquals("DroidDeck-Proton-11-11.10", ProtonExtras.cachedLatest(context, tool("droiddeck")))
        assertNull(ProtonExtras.pinnedUpdate(listOf("DroidDeck-Proton 11-11.11"), pin))
        assertNull(ProtonExtras.pinnedUpdate(listOf("DroidDeck-Proton 11-11.11", "DroidDeck-Proton 11-12.1"), pin))
        assertEquals("DroidDeck-Proton-11-11.11", ProtonExtras.pinnedUpdate(listOf("DroidDeck-Proton 11-11.10"), pin))
        assertEquals("DroidDeck-Proton-11-11.10", ProtonExtras.pinnedUpdate(listOf("DroidDeck-Proton 11-12.1"), pin))
        assertNull(ProtonExtras.pinnedUpdate(emptyList(), pin))
        val feed = JSONArray().put(droiddeckRelease("11-12.1")).put(droiddeckRelease("11-11.11")).put(droiddeckRelease("11-11.10"))
        assertEquals("DroidDeck-Proton-11-11.11", ProtonExtras.pickAsset(tool("droiddeck"), feed)?.tag)
        assertNull(ProtonExtras.pickAsset(tool("droiddeck"), JSONArray().put(droiddeckRelease("11-12.1"))))
        assertEquals("GE-Proton11-12", ProtonExtras.pickAsset(tool("ge"), JSONArray().put(
            release("GE-Proton11-12", asset("GE-Proton11-12-aarch64.tar.gz"))))?.tag)
        assertTrue(ProtonExtras.isValidated("DroidDeck-Proton 11-11.10"))
        assertFalse(ProtonExtras.isValidated("DroidDeck-Proton 11-12.1"))
        // Nexus: 11-19.12 is the shipped default (the owner's choice, 2026-12-30)
        assertEquals("DroidDeck-Proton-11-19.12", ProtonExtras.VALIDATED_OWN.first())
    }

    // Nexus (the owner's choice, 2026-12-30): new installs get 11-19.12; 11-12.1, 11-11.10 and 11-11.11 stay
    // validated and selectable. MaliBridge 0.5.7 shipped 11-11.10 first (release prep T11, 11-04).
    @Test
    fun theDefaultIsTheTabletTestedBuildAndTheNewerOneStaysSelectable() {
        // the shipped pin (the class's @Before turns it off for the older unpinned tests)
        ProtonExtras.validatedOwn = ProtonExtras.VALIDATED_OWN
        val context = RuntimeEnvironment.getApplication()
        val own = tool("droiddeck")
        assertEquals("DroidDeck-Proton-11-19.12", ProtonExtras.VALIDATED_OWN.first())
        assertEquals("DroidDeck-Proton-11-19.12", ProtonExtras.pinnedDefault())
        // a fresh install: what the Proton list offers to install, what the session install asks for
        assertEquals("DroidDeck-Proton-11-19.12", ProtonExtras.cachedLatest(context, own))
        val requests = File(LinuxRuntime.rootDir(context), "root/.dd-proton-extra").apply { delete() }
        ProtonExtras.enqueue(context, own)
        assertEquals("droiddeck --tag DroidDeck-Proton-11-19.12\n", requests.readText())
        ProtonExtras.unqueue(context, own)
        // the tags tried in turn: the default first; an update the player tapped first when it is validated
        assertEquals(listOf("DroidDeck-Proton-11-19.12", "DroidDeck-Proton-11-12.1", "DroidDeck-Proton-11-11.10", "DroidDeck-Proton-11-11.11"),
            ProtonExtras.pinnedTries(null, ProtonExtras.VALIDATED_OWN))
        assertEquals(listOf("DroidDeck-Proton-11-11.11", "DroidDeck-Proton-11-19.12", "DroidDeck-Proton-11-12.1", "DroidDeck-Proton-11-11.10"),
            ProtonExtras.pinnedTries("DroidDeck-Proton-11-11.11", ProtonExtras.VALIDATED_OWN))
        assertEquals(listOf("DroidDeck-Proton-11-19.12", "DroidDeck-Proton-11-12.1", "DroidDeck-Proton-11-11.10", "DroidDeck-Proton-11-11.11"),
            ProtonExtras.pinnedTries("DroidDeck-Proton-11-21.1", ProtonExtras.VALIDATED_OWN))
        // 11-11.x stay validated; a player on one of them is offered 11-19.12 (selectable), never moved on his own
        assertTrue(ProtonExtras.isValidated("DroidDeck-Proton 11-11.11"))
        assertTrue(ProtonExtras.isValidated("DroidDeck-Proton 11-11.10"))
        assertEquals("DroidDeck-Proton-11-19.12", ProtonExtras.pinnedUpdate(listOf("DroidDeck-Proton 11-11.10"), ProtonExtras.VALIDATED_OWN))
        // a player on an unvalidated newer build gets the default next to it
        assertEquals("DroidDeck-Proton-11-19.12", ProtonExtras.pinnedUpdate(listOf("DroidDeck-Proton 11-21.1"), ProtonExtras.VALIDATED_OWN))
    }

    // Nexus: WoW Forever+ runs on ForeverPlusBundle.PROTON; a build carrying the launcher installs it next to the player's build.
    @Test
    fun aBuildWithTheForeverPlusLauncherInstallsItsProtonNextToThePlayers() {
        ProtonExtras.validatedOwn = ProtonExtras.VALIDATED_OWN
        val context = RuntimeEnvironment.getApplication()
        val own = tool("droiddeck")
        val root = LinuxRuntime.rootDir(context)
        val tools = File(root, "root/.local/share/Steam/compatibilitytools.d").apply { deleteRecursively() }
        File(root, "root/.local/share/droiddeck-compat").deleteRecursively()
        ProtonExtras.setDeclined(context, false)
        File(installTool(tools, "DroidDeck-Proton 11-11.10"), "compatibilitytool.vdf").writeText(vdf("DroidDeck-Proton-11-11.10"))
        assertNull(ProtonExtras.autoUpdate(context, own))
        com.droiddeck.launcher.runtime.ForeverPlusBundle.installsProton = true
        assertEquals("DroidDeck-Proton-11-19.12", ProtonExtras.autoUpdate(context, own))
        // the player turned installs off: nothing on its own
        ProtonExtras.setDeclined(context, true)
        assertNull(ProtonExtras.autoUpdate(context, own))
        ProtonExtras.setDeclined(context, false)
        File(installTool(tools, "DroidDeck-Proton 11-19.12"), "compatibilitytool.vdf").writeText(vdf("DroidDeck-Proton-11-19.12"))
        assertNull(ProtonExtras.autoUpdate(context, own))
        // both stay: 11-19.12 is the default, 11-11.10 the build the player's games are on
        ProtonExtras.tidy(context)
        assertEquals(listOf("DroidDeck-Proton 11-11.10", "DroidDeck-Proton 11-19.12"), ProtonExtras.installedAll(context, own))
    }

    @Test
    fun theGuestGetsTheValidatedList() {
        val root = temp.newFolder("rootfs")
        SessionFiles.writeValidatedProtons(root, ProtonExtras.VALIDATED_OWN)
        assertEquals(ProtonExtras.VALIDATED_OWN, File(root, "etc/droiddeck/proton-validated").readLines())
        SessionFiles.writeValidatedProtons(root, null)
        assertFalse(File(root, "etc/droiddeck/proton-validated").exists())
    }

    @Test
    fun aSessionInstallAsksForTheValidatedTag() {
        ProtonExtras.validatedOwn = listOf("DroidDeck-Proton-11-11.10", "DroidDeck-Proton-11-11.11")
        val context = RuntimeEnvironment.getApplication()
        val requests = File(LinuxRuntime.rootDir(context), "root/.dd-proton-extra").apply { delete() }
        ProtonExtras.enqueue(context, tool("droiddeck"))
        assertEquals("droiddeck --tag DroidDeck-Proton-11-11.10\n", requests.readText())
        assertTrue(ProtonExtras.queued(context, tool("droiddeck")))
        ProtonExtras.enqueue(context, tool("droiddeck"))
        assertEquals(1, requests.readText().lines().count { it.isNotBlank() })
        ProtonExtras.unqueue(context, tool("droiddeck"))
        assertFalse(requests.exists())
    }

    @Test
    fun droidDeckProtonIsFetchedWhenMissingUnlessTheUserRemovedIt() {
        val context = RuntimeEnvironment.getApplication()
        val tools = File(LinuxRuntime.rootDir(context), "root/.local/share/Steam/compatibilitytools.d")
        tools.deleteRecursively()
        File(context.filesDir, "proton-latest.json").writeText(
            """{"droiddeck":{"tag":"DroidDeck-Proton-11-11.4","at":1},"ge":{"tag":"GE-Proton11-7","at":1}}""")
        ProtonExtras.setDeclined(context, false)
        assertEquals("DroidDeck-Proton-11-11.4", ProtonExtras.missing(context, tool("droiddeck")))
        assertNull(ProtonExtras.missing(context, tool("ge")))
        ProtonExtras.setDeclined(context, true)
        assertNull(ProtonExtras.missing(context, tool("droiddeck")))
        ProtonExtras.setDeclined(context, false)
        installTool(tools, "DroidDeck-Proton 11-11.2")
        assertNull(ProtonExtras.missing(context, tool("droiddeck")))
        assertEquals("DroidDeck-Proton-11-11.4", ProtonExtras.update(context, tool("droiddeck")))
    }

    // A title the known-games table starts on a validated build (Resident Evil 5 -> DroidDeck-Proton 11-11.10, its FEX and movie fixes
    // act only there): the app's known-games.json in the guest names it, the title has an appmanifest.
    private fun knownGame(context: android.content.Context, app: String, dir: String) {
        val root = LinuxRuntime.rootDir(context)
        File(root, "root/.local/share/droiddeck-compat/known-games.json").apply { parentFile!!.mkdirs() }
            .writeText("""{"version": 1, "games": {"$app": {"valve": false, "dir": "$dir"}}}""")
        File(root, "root/.local/share/Steam/steamapps/appmanifest_$app.acf").apply { parentFile!!.mkdirs() }
            .writeText("\"AppState\" { \"appid\" \"$app\" }")
    }

    @Test
    fun theBuildAKnownGameNeedsIsNamedOnlyWhenItIsValidatedMissingAndTheGameIsThere() {
        val pin = listOf("DroidDeck-Proton-11-11.10", "DroidDeck-Proton-11-11.11")
        val re5 = mapOf("21690" to "DroidDeck-Proton 11-11.10")
        assertEquals(listOf("21690" to "DroidDeck-Proton-11-11.10"),
            ProtonExtras.neededOwn(re5, setOf("21690"), listOf("DroidDeck-Proton 11-11.11"), pin))
        // already installed, title not installed, a Valve depot, a build that is not validated, no pin: nothing
        assertTrue(ProtonExtras.neededOwn(re5, setOf("21690"), listOf("DroidDeck-Proton 11-11.10", "DroidDeck-Proton 11-11.11"), pin).isEmpty())
        assertTrue(ProtonExtras.neededOwn(re5, emptySet(), listOf("DroidDeck-Proton 11-11.11"), pin).isEmpty())
        assertTrue(ProtonExtras.neededOwn(mapOf("21690" to "Proton Experimental (ARM64)"), setOf("21690"), emptyList(), pin).isEmpty())
        assertTrue(ProtonExtras.neededOwn(mapOf("21690" to "DroidDeck-Proton 11-12.1"), setOf("21690"), emptyList(), pin).isEmpty())
        assertTrue(ProtonExtras.neededOwn(re5, setOf("21690"), listOf("DroidDeck-Proton 11-11.11"), null).isEmpty())
    }

    // Player log 11-15 (v0.5.6): only DroidDeck-Proton 11-11.11 installed, Resident Evil 5 closed at start in every session and the end
    // screen sent him to the Proton list, which offered nothing (pinnedUpdate offers only NEWER builds, missing() only when no
    // DroidDeck-Proton is installed). Fails on 189164c0a: autoUpdate null, no offer.
    @Test
    fun aValidatedBuildAKnownGameNeedsIsInstalledNextToTheNewerOneAndOfferedInTheList() {
        // Nexus ships 11-19.12 first; this mechanism is tested with MaliBridge 0.5.7's list, where 11-11.11 is the newest.
        ProtonExtras.validatedOwn = listOf("DroidDeck-Proton-11-11.10", "DroidDeck-Proton-11-11.11")
        val context = RuntimeEnvironment.getApplication()
        val own = tool("droiddeck")
        val root = LinuxRuntime.rootDir(context)
        val tools = File(root, "root/.local/share/Steam/compatibilitytools.d").apply { deleteRecursively() }
        File(root, "root/.local/share/droiddeck-compat").deleteRecursively()
        File(root, "root/.local/share/Steam/steamapps").deleteRecursively()
        File(root, "root/.local/share/Steam/config").deleteRecursively()
        ProtonExtras.setDeclined(context, false)
        File(installTool(tools, "DroidDeck-Proton 11-11.11"), "compatibilitytool.vdf").writeText(vdf("DroidDeck-Proton-11-11.11"))
        // no known game: nothing changes for anyone else (11-11.11 is the newest validated build)
        assertNull(ProtonExtras.autoUpdate(context, own))
        assertNull(ProtonExtras.offer(context, own))
        knownGame(context, "21690", "DroidDeck-Proton 11-11.10")
        assertEquals("DroidDeck-Proton-11-11.10", ProtonExtras.autoUpdate(context, own))
        assertEquals(ProtonExtras.Offer("DroidDeck-Proton-11-11.10", "Resident Evil 5"), ProtonExtras.offer(context, own))
        // the player turned DroidDeck-Proton installs off (removed every build earlier): nothing on its own, the list still offers it
        ProtonExtras.setDeclined(context, true)
        assertNull(ProtonExtras.autoUpdate(context, own))
        assertEquals("DroidDeck-Proton-11-11.10", ProtonExtras.offer(context, own)?.tag)
        ProtonExtras.setDeclined(context, false)
        // installed next to 11-11.11: nothing more to get, and tidy keeps both (default + newest; known-games.json uses 11-11.10)
        File(installTool(tools, "DroidDeck-Proton 11-11.10"), "compatibilitytool.vdf").writeText(vdf("DroidDeck-Proton-11-11.10"))
        assertNull(ProtonExtras.autoUpdate(context, own))
        assertNull(ProtonExtras.offer(context, own))
        ProtonExtras.tidy(context)
        assertEquals(listOf("DroidDeck-Proton 11-11.10", "DroidDeck-Proton 11-11.11"), ProtonExtras.installedAll(context, own))
        // the player removes it by hand: it is not fetched again on its own, but stays offered; installing it clears the mark
        ProtonExtras.remove(context, own, "DroidDeck-Proton 11-11.10")
        assertEquals(listOf("DroidDeck-Proton 11-11.11"), ProtonExtras.installedAll(context, own))
        assertNull(ProtonExtras.autoUpdate(context, own))
        assertEquals("DroidDeck-Proton-11-11.10", ProtonExtras.offer(context, own)?.tag)
        ProtonExtras.forgetRemoved(context, "DroidDeck-Proton-11-11.10")
        assertEquals("DroidDeck-Proton-11-11.10", ProtonExtras.autoUpdate(context, own))
        // the title is uninstalled: nothing
        File(root, "root/.local/share/Steam/steamapps/appmanifest_21690.acf").delete()
        assertNull(ProtonExtras.autoUpdate(context, own))
        assertNull(ProtonExtras.offer(context, own))
    }

    // "Remove old DroidDeck-Proton versions" removes 11-11.10 when 11-11.11 is the newest: that is a removal by hand too.
    @Test
    fun removingOlderBuildsCountsAsRemovedByHand() {
        // Nexus ships 11-19.12 first; this mechanism is tested with MaliBridge 0.5.7's list, where 11-11.11 is the newest.
        ProtonExtras.validatedOwn = listOf("DroidDeck-Proton-11-11.10", "DroidDeck-Proton-11-11.11")
        val context = RuntimeEnvironment.getApplication()
        val own = tool("droiddeck")
        val root = LinuxRuntime.rootDir(context)
        val tools = File(root, "root/.local/share/Steam/compatibilitytools.d").apply { deleteRecursively() }
        ProtonExtras.setDeclined(context, false)
        for (v in listOf("11-11.10", "11-11.11")) File(installTool(tools, "DroidDeck-Proton $v"), "compatibilitytool.vdf").writeText(vdf("DroidDeck-Proton-$v"))
        knownGame(context, "21690", "DroidDeck-Proton 11-11.10")
        ProtonExtras.removeOlder(context, own)
        assertEquals(listOf("DroidDeck-Proton 11-11.11"), ProtonExtras.installedAll(context, own))
        assertNull(ProtonExtras.autoUpdate(context, own))
        assertEquals(ProtonExtras.Offer("DroidDeck-Proton-11-11.10", "Resident Evil 5"), ProtonExtras.offer(context, own))
    }

    @Test
    fun laterPagesAreReadOnlyUntilAStableBaselineIsFound() {
        val tool = tool("droiddeck")
        val pages = mapOf(
            1 to JSONArray().apply { repeat(15) { put(droiddeckRelease("11-12.${10 - it}", prerelease = true)) } },
            2 to JSONArray().put(droiddeckRelease("11-12.8")),
            3 to JSONArray().put(droiddeckRelease("11-12.7")),
        )
        val asked = mutableListOf<Int>()
        val all = ProtonExtras.releases(tool) { asked += it; pages[it] ?: JSONArray() }!!
        assertEquals(listOf(1, 2), asked)
        assertEquals("DroidDeck-Proton-11-12.8", ProtonExtras.pickAsset(tool, all)!!.tag)

        asked.clear()
        ProtonExtras.releases(tool) { asked += it; pages.getValue(2) }
        assertEquals(listOf(1), asked)

        asked.clear()
        assertEquals(0, ProtonExtras.releases(tool) { asked += it; JSONArray() }!!.length())
        assertEquals(listOf(1), asked)
        assertNull(ProtonExtras.releases(tool) { null })

        asked.clear()
        assertNull(ProtonExtras.releases(tool) { page ->
            asked += page
            if (page == 1) JSONArray().apply { repeat(15) { put(droiddeckRelease("11-12.${10 - it}", prerelease = true)) } } else null
        })
        assertEquals(listOf(1, 2), asked)
    }

    @Test
    fun anOldTestButtonInstallRemainsAUsableInstalledBuild() {
        val context = RuntimeEnvironment.getApplication()
        val tools = File(LinuxRuntime.rootDir(context), "root/.local/share/Steam/compatibilitytools.d")
        val installed = installTool(tools, "DroidDeck-Proton 11-12.9")
        val releases = File(context.filesDir, "proton-extras.json")
        releases.writeText(JSONObject().put(installed.name, "DroidDeck-Proton-11-12.9").toString())
        assertEquals(listOf(installed.name), ProtonExtras.installedAll(context, tool("droiddeck")))
        assertEquals(listOf("DroidDeck-Proton-11-12.9"), ProtonExtras.installedTags(context, tool("droiddeck")))
    }

    @Test
    fun malformedReleaseEntriesAreSkipped() {
        val releases = JSONArray("[null, 5, {\"tag_name\": \"x\", \"assets\": [null]}]").put(droiddeckRelease("11-12.8"))
        assertEquals("DroidDeck-Proton-11-12.8", ProtonExtras.pickAsset(tool("droiddeck"), releases)!!.tag)
        assertNull(ProtonExtras.pickAsset(tool("droiddeck"), JSONArray("[null]")))
    }

    @Test
    fun failedOrPartialReleaseFetchDoesNotPretendMissingBuildsAreGone() {
        val tool = tool("droiddeck")
        assertNull(ProtonExtras.releasesForRemoval(tool) { null })
        val asked = mutableListOf<Int>()
        val result = ProtonExtras.releasesForRemoval(tool) { page ->
            asked += page
            if (page == 1) JSONArray().apply { repeat(15) { put(droiddeckRelease("11-12.${10 - it}", prerelease = true)) } } else null
        }
        assertNull(result)
        assertEquals(listOf(1, 2), asked)
    }

    @Test
    fun aShortReleasePageCompletesTheRemovalLookup() {
        val asked = mutableListOf<Int>()
        val result = ProtonExtras.releasesForRemoval(tool("droiddeck")) { page ->
            asked += page
            JSONArray().put(droiddeckRelease("11-12.8", prerelease = true))
        }
        assertTrue(result!!.complete)
        assertEquals(listOf(1), asked)
    }
}
