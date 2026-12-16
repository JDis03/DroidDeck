package com.droiddeck.launcher.session

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config
import java.io.File

/** The app's "Restore original Proton files" (FIXES ledger 509): the format is the one droiddeck-game-env's mb_ffmpeg_patch writes. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class FfmpegPatchTest {
    @get:Rule val temp = TemporaryFolder()
    private val lib = "files/lib/aarch64-linux-gnu"

    /** A proton-cachyos folder as the launcher leaves it: avcodec replaced (original kept), avutil added with its soname link. */
    private fun patchedTool(name: String = "proton-cachyos-10.0-20260425-slr-arm64"): File {
        val tool = File(temp.root, "tools/$name").apply { mkdirs() }
        File(tool, "$lib/gstreamer-1.0").mkdirs()
        File(tool, "$lib/gstreamer-1.0/libgstlibav.so").writeText("gst-libav")
        File(tool, "$lib/libavcodec.so.61.19.101").writeText("ours avcodec")
        File(tool, "$lib/libavcodec.so.61.19.101.mb-orig").writeText("cachyos avcodec")
        File(tool, "$lib/libavutil.so.59.39.100").writeText("ours avutil")
        java.nio.file.Files.createSymbolicLink(File(tool, "$lib/libavutil.so.59").toPath(), java.nio.file.Paths.get("libavutil.so.59.39.100"))
        File(tool, FfmpegPatch.MARKER).writeText("""{"version": 1, "date": "2026-11-23 23:00:00", "files": [
            {"path": "$lib/libavcodec.so.61.19.101", "ours": "aa", "original": "bb"},
            {"path": "$lib/libavutil.so.59.39.100", "ours": "cc", "original": null}],
            "links": ["$lib/libavutil.so.59"]}""")
        return tool
    }

    @Test fun restoreBringsTheToolsOwnFilesBackAndKeepsItOffAfterwards() {
        val tool = patchedTool()
        assertEquals(listOf(tool), FfmpegPatch.patched(tool.parentFile))
        assertTrue(FfmpegPatch.restoreTool(tool))
        assertEquals("cachyos avcodec", File(tool, "$lib/libavcodec.so.61.19.101").readText())
        assertFalse(File(tool, "$lib/libavcodec.so.61.19.101.mb-orig").exists())
        assertFalse(File(tool, "$lib/libavutil.so.59.39.100").exists())  // a file that tool did not have
        assertFalse(java.nio.file.Files.isSymbolicLink(File(tool, "$lib/libavutil.so.59").toPath()))
        assertFalse(File(tool, FfmpegPatch.MARKER).exists())
        assertTrue(File(tool, FfmpegPatch.OFF).isFile)  // the launcher does not patch it again
        assertEquals(emptyList<File>(), FfmpegPatch.patched(tool.parentFile))
    }

    @Test fun restoreAllTouchesOnlyPatchedToolsAndDropsTheScannedRegistries() {
        val tool = patchedTool()
        val other = File(temp.root, "tools/DroidDeck-Proton 11-11.10").apply { mkdirs() }
        File(other, "proton").writeText("keep")
        val compat = File(temp.root, "compat")
        val gst = File(compat, "1196590/gstreamer-1.0").apply { mkdirs() }
        File(gst, "registry.aarch64.bin").writeText("scanned with our libs")
        File(gst, FfmpegPatch.STAMP).writeText("sha\n")
        val untouched = File(compat, "400/gstreamer-1.0").apply { mkdirs() }
        File(untouched, "registry.aarch64.bin").writeText("never ours")
        assertEquals(1, FfmpegPatch.restoreAll(tool.parentFile, compat))
        assertFalse(File(gst, "registry.aarch64.bin").exists())
        assertFalse(File(gst, FfmpegPatch.STAMP).exists())
        assertTrue(File(untouched, "registry.aarch64.bin").exists())
        assertEquals("keep", File(other, "proton").readText())
        assertEquals(0, FfmpegPatch.restoreAll(tool.parentFile, compat))  // nothing left to restore
    }

    @Test fun theShippedLibListIsTheLauncherScriptsList() {
        val script = File("../tools/linuxfs/overlay/usr/local/bin/droiddeck-game-env").readText()
        val shipped = Regex("""^    "(lib[a-z]+\.so\.[0-9.]+)": "[0-9a-f]{64}",$""", RegexOption.MULTILINE).findAll(script).map { it.groupValues[1] }.toSet()
        assertEquals(FfmpegPatch.LIBS.toSet(), shipped)
        for (name in FfmpegPatch.LIBS) assertTrue(name, File("../tools/linuxfs/overlay/usr/local/lib/mb-ffmpeg/$name").isFile)
    }
}
