package com.droiddeck.launcher.runtime

import com.droiddeck.launcher.session.SessionState
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config
import java.io.File
import java.io.IOException
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class ForeverTouchUpdaterTest {
    @get:Rule val temp = TemporaryFolder()

    private val sha = "a".repeat(64)

    @After fun idle() { SessionState.running = false }

    private fun json(
        tag: String = "v0.2.0", name: String = "ForeverTouch.zip", digest: String = "sha256:$sha", size: Long = 1000,
        url: String = "https://github.com/JDis03/ForeverTouch/releases/download/v0.2.0/ForeverTouch.zip", more: String = "",
    ) = """{"tag_name":"$tag","draft":false,"prerelease":false,"published_at":"2026-12-23T12:00:00Z",$more
        "assets":[{"name":"$name","size":$size,"digest":"$digest","browser_download_url":"$url"}]}"""

    private fun release(version: String = "0.2.0") = ForeverTouchUpdater.parse(json(tag = "v$version"))!!

    private fun zip(vararg files: Pair<String, String>): File = temp.newFile().also { file ->
        ZipOutputStream(file.outputStream()).use { out ->
            for ((name, text) in files) {
                out.putNextEntry(ZipEntry(name))
                out.write(text.toByteArray())
                out.closeEntry()
            }
        }
    }

    private fun addonZip(version: String = "0.2.0") =
        zip("ForeverTouch/ForeverTouch.toc" to "## Version: $version\nCore.lua\n", "ForeverTouch/Core.lua" to "new")

    private fun target(): WowAddons.Target {
        val root = temp.newFolder("World of Warcraft")
        File(root, "_forever_/Interface/AddOns/ForeverTouch").mkdirs()
        File(root, "_forever_/Interface/AddOns/Other").mkdirs()
        val target = WowAddons.targets(BattleNet.title("wow_forever")!!, root).single()
        File(target.addOns, "ForeverTouch/ForeverTouch.toc").writeText("## Version: 0.1.0\n")
        File(target.addOns, "ForeverTouch/Gone.lua").writeText("old")
        File(target.addOns, "Other/Other.toc").writeText("## Version: 1\n")
        return target
    }

    private fun interfaceFolder(target: WowAddons.Target) = target.addOns.parentFile!!.list()!!.toList()

    @Test fun readsTheRelease() {
        val release = release()
        assertEquals("0.2.0", release.version)
        assertEquals(sha, release.sha256)
        assertEquals(java.time.Instant.parse("2026-12-23T12:00:00Z").toEpochMilli(), release.publishedAt)
    }

    @Test fun refusesAReleaseItCannotCheck() {
        assertNull(ForeverTouchUpdater.parse("not json"))
        assertNull(ForeverTouchUpdater.parse("""{"message":"Not Found"}"""))
        assertNull(ForeverTouchUpdater.parse(json(digest = "")))
        assertNull(ForeverTouchUpdater.parse(json(tag = "v0.2")))
        assertNull(ForeverTouchUpdater.parse(json(name = "Other.zip")))
        assertNull(ForeverTouchUpdater.parse(json(size = 0)))
        assertNull(ForeverTouchUpdater.parse(json(size = ForeverTouchUpdater.MAX_BYTES + 1)))
        assertNull(ForeverTouchUpdater.parse(json(url = "http://github.com/JDis03/ForeverTouch/releases/download/v0.2.0/ForeverTouch.zip")))
        assertNull(ForeverTouchUpdater.parse(json(url = "https://github.com/Other/ForeverTouch/releases/download/v0.2.0/ForeverTouch.zip")))
        assertNull(ForeverTouchUpdater.parse(json().replace("\"prerelease\":false", "\"prerelease\":true")))
        assertNotNull(ForeverTouchUpdater.parse(json()))
    }

    @Test fun onlyANewerVersionIsDue() {
        assertTrue(ForeverTouchUpdater.due("0.1.0", release()))
        assertTrue(ForeverTouchUpdater.due("0.9.0", release("0.10.0")))
        assertFalse(ForeverTouchUpdater.due("0.2.0", release()))
        assertFalse(ForeverTouchUpdater.due("0.3.0", release()))
        assertFalse(ForeverTouchUpdater.due(null, release()))
        assertFalse(ForeverTouchUpdater.due("mine", release()))
    }

    @Test fun aTestCopyStaysUntilAReleaseIsPublishedAfterIt() {
        assertFalse(ForeverTouchUpdater.due("0.2.0-dev.202612231201", release()))
        assertFalse(ForeverTouchUpdater.due("0.1.0-dev.202612231201", release()))
        assertTrue(ForeverTouchUpdater.due("0.2.0-dev.202612231159", release()))
        assertTrue(ForeverTouchUpdater.due("0.1.0-dev.202612231159", release()))
        assertFalse(ForeverTouchUpdater.due("0.3.0-dev.202612231159", release()))
        assertFalse(ForeverTouchUpdater.due("0.1.0-dev.209999999999", release()))
    }

    @Test fun replacesTheAddonAndNothingElse() {
        val target = target()
        assertTrue(ForeverTouchUpdater.install(addonZip(), release(), target))
        assertEquals("0.2.0", WowAddons.tocVersion(target, "ForeverTouch"))
        assertEquals(setOf("ForeverTouch.toc", "Core.lua"), File(target.addOns, "ForeverTouch").list()!!.toSet())
        assertEquals(listOf("ForeverTouch", "Other"), WowAddons.installed(target))
        assertEquals("## Version: 1\n", File(target.addOns, "Other/Other.toc").readText())
        assertEquals(listOf("AddOns"), interfaceFolder(target))
    }

    @Test fun aSessionThatStartedMeanwhileKeepsTheInstalledCopy() {
        val target = target()
        SessionState.running = true
        assertFalse(ForeverTouchUpdater.install(addonZip(), release(), target))
        assertEquals("0.1.0", WowAddons.tocVersion(target, "ForeverTouch"))
        assertEquals(listOf("AddOns"), interfaceFolder(target))
    }

    @Test fun refusesAZipThatIsNotThisVersionAlone() {
        val target = target()
        val bad = listOf(
            addonZip("0.1.9"),
            zip("ForeverTouch/ForeverTouch.toc" to "## Version: 0.2.0\n", "Other/Other.toc" to "## Version: 2\n"),
            zip("Other/Other.toc" to "## Version: 0.2.0\n"),
            zip("readme.txt" to "x"),
        )
        for (zip in bad) assertThrows(IOException::class.java) { ForeverTouchUpdater.install(zip, release(), target) }
        assertEquals("0.1.0", WowAddons.tocVersion(target, "ForeverTouch"))
        assertEquals("## Version: 1\n", File(target.addOns, "Other/Other.toc").readText())
    }

    @Test fun theVersionComesFromTheTocAndNotFromARecordedSource() {
        val target = target()
        File(target.addOns, ".droiddeck-sources").writeText("ForeverTouch\t55\t9.0\n")
        assertEquals("0.1.0", WowAddons.tocVersion(target, "ForeverTouch"))
    }

    @Test fun anInterruptedReplacementGetsItsOldCopyBack() {
        val target = target()
        val stage = File(target.addOns.parentFile, ".addon-import-1")
        File(stage, "old").mkdirs()
        File(stage, "new/ForeverTouch").mkdirs()
        assertTrue(File(target.addOns, "ForeverTouch").renameTo(File(stage, "old/ForeverTouch")))
        WowAddons.recover(target, "ForeverTouch")
        assertEquals("0.1.0", WowAddons.tocVersion(target, "ForeverTouch"))
        assertEquals(listOf("AddOns"), interfaceFolder(target))
    }

    @Test fun recoveryKeepsTheInstalledCopyAndOtherAddonsFolders() {
        val target = target()
        File(target.addOns.parentFile, ".addon-import-1/old/ForeverTouch").mkdirs()
        File(target.addOns.parentFile, ".addon-import-2/old/Third").mkdirs()
        WowAddons.recover(target, "ForeverTouch")
        assertEquals("0.1.0", WowAddons.tocVersion(target, "ForeverTouch"))
        assertEquals(setOf("AddOns", ".addon-import-2"), interfaceFolder(target).toSet())
    }
}
