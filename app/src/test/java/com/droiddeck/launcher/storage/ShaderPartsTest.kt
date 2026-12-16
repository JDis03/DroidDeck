package com.droiddeck.launcher.storage

import java.io.File
import java.nio.file.Files
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class ShaderPartsTest {
    @get:Rule val tmp = TemporaryFolder()
    private lateinit var root: File
    private lateinit var dir: File
    private val id = 2054970
    private val chunk = ByteArray(64 * 1024) { 7 }

    private fun file(path: String, chunks: Int = 1, age: Long = 0): File =
        File(dir, path).apply { parentFile!!.mkdirs(); for (i in 0 until chunks) appendBytes(chunk); setLastModified(1_700_000_000_000L + age) }

    private val rec = "fozpipelinesv6/steamapprun_pipeline_cache.123"

    @Before fun tree() {
        root = tmp.newFolder("lib")
        dir = File(root, "steamapps/shadercache/$id").apply { mkdirs() }
        file("transcoded_video.foz", 2)
        file("$rec/a.foz", 1, 1000)
        file("$rec/b.foz", 1, 2000)
        file("$rec/c.foz", 1, 3000)
        file("fex-emu/code.bin", 1)
        file("DXVK_state_cache/x.dxvk", 1)
    }

    private fun m(f: File) = StorageScan.measure(f)

    @Test fun splitsTheFourParts() {
        val s = ShaderParts.split(dir)
        assertEquals(m(File(dir, "transcoded_video.foz")), s.videos)
        assertEquals(m(File(dir, "$rec/a.foz")) + m(File(dir, "$rec/b.foz")), s.recordings)
        assertEquals(2, s.recordingFiles)
        assertEquals(m(File(dir, "fex-emu")), s.fex)
        assertTrue(s.other >= m(File(dir, "DXVK_state_cache")))
        assertEquals(m(dir), s.total)
    }

    @Test fun recordingsKeepsTheNewestFile() {
        assertTrue(ShaderParts.clear(ShaderPart.RECORDINGS, dir, id, listOf(root)))
        assertFalse(File(dir, "$rec/a.foz").exists())
        assertFalse(File(dir, "$rec/b.foz").exists())
        assertTrue(File(dir, "$rec/c.foz").exists())
        assertTrue(File(dir, "transcoded_video.foz").exists())
        assertTrue(File(dir, "fex-emu/code.bin").exists())
        assertEquals(0, ShaderParts.split(dir).recordingFiles)
    }

    @Test fun clearingVideosDeletesOnlyTheVideoFile() {
        assertTrue(ShaderParts.clear(ShaderPart.VIDEOS, dir, id, listOf(root)))
        assertFalse(File(dir, "transcoded_video.foz").exists())
        assertTrue(File(dir, "$rec/a.foz").exists())
        assertTrue(File(dir, "fex-emu/code.bin").exists())
        assertTrue(File(dir, "DXVK_state_cache/x.dxvk").exists())
    }

    @Test fun clearingFexDeletesOnlyTheFexFolder() {
        assertTrue(ShaderParts.clear(ShaderPart.FEX, dir, id, listOf(root)))
        assertFalse(File(dir, "fex-emu").exists())
        assertTrue(File(dir, "transcoded_video.foz").exists())
        assertTrue(File(dir, "$rec/a.foz").exists())
        assertTrue(File(dir, "DXVK_state_cache/x.dxvk").exists())
    }

    @Test fun aSymlinkPointingOutsideIsNotFollowed() {
        val outside = tmp.newFolder("outside")
        val keep = File(outside, "keep.bin").apply { writeBytes(chunk) }
        Files.createSymbolicLink(File(dir, "fex-emu/escape").toPath(), outside.toPath())
        Files.createSymbolicLink(File(dir, "$rec/z.foz").toPath(), keep.toPath())
        ShaderParts.clear(ShaderPart.FEX, dir, id, listOf(root))
        ShaderParts.clear(ShaderPart.RECORDINGS, dir, id, listOf(root))
        assertTrue(keep.exists())
        assertEquals(chunk.size.toLong(), keep.length())
        assertTrue(outside.exists())
        assertEquals(0, ShaderParts.split(dir).recordingFiles)
    }

    @Test fun aSymlinkedVideoOrFexFolderIsLeftAlone() {
        val outside = tmp.newFolder("outside2")
        val keep = File(outside, "keep.bin").apply { writeBytes(chunk) }
        File(dir, "transcoded_video.foz").delete()
        Files.createSymbolicLink(File(dir, "transcoded_video.foz").toPath(), keep.toPath())
        File(dir, "fex-emu").deleteRecursively()
        Files.createSymbolicLink(File(dir, "fex-emu").toPath(), outside.toPath())
        ShaderParts.clear(ShaderPart.VIDEOS, dir, id, listOf(root))
        ShaderParts.clear(ShaderPart.FEX, dir, id, listOf(root))
        assertTrue(keep.exists())
        assertEquals(0L, ShaderParts.split(dir).videos)
        assertEquals(0L, ShaderParts.split(dir).fex)
    }

    @Test fun aPathOutsideShadercacheAppIdIsRefused() {
        val stray = File(tmp.newFolder("stray"), "123").apply { mkdirs() }
        File(stray, "transcoded_video.foz").writeBytes(chunk)
        assertFalse(ShaderParts.clear(ShaderPart.VIDEOS, stray, 123, listOf(root)))
        assertTrue(File(stray, "transcoded_video.foz").exists())
        // right place, wrong game
        assertFalse(ShaderParts.clear(ShaderPart.VIDEOS, dir, 999, listOf(root)))
        // right game, but not under a known library
        assertFalse(ShaderParts.clear(ShaderPart.VIDEOS, dir, id, listOf(tmp.newFolder("other-lib"))))
        assertTrue(File(dir, "transcoded_video.foz").exists())
    }

    @Test fun aGameFolderThatIsItselfALinkIsRefused() {
        val real = File(tmp.newFolder("elsewhere"), "steamapps/shadercache/$id").apply { mkdirs() }
        File(real, "transcoded_video.foz").writeBytes(chunk)
        val lib2 = tmp.newFolder("lib2")
        val link = File(lib2, "steamapps/shadercache/$id").apply { parentFile!!.mkdirs() }
        Files.createSymbolicLink(link.toPath(), real.toPath())
        assertFalse(ShaderParts.clear(ShaderPart.VIDEOS, link, id, listOf(lib2)))
        assertTrue(File(real, "transcoded_video.foz").exists())
    }

    @Test fun clearIsDisabledWhileASessionRuns() {
        assertFalse(ShaderParts.clearEnabled(sessionRunning = true, busy = false, bytes = 1L shl 30))
        assertFalse(ShaderParts.clearEnabled(sessionRunning = false, busy = true, bytes = 1L shl 30))
        assertFalse(ShaderParts.clearEnabled(sessionRunning = false, busy = false, bytes = 0))
        assertTrue(ShaderParts.clearEnabled(sessionRunning = false, busy = false, bytes = 1L shl 30))
    }
}
