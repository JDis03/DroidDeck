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
class PipelineCachePartTest {
    @get:Rule val tmp = TemporaryFolder()
    private lateinit var cache: File

    private fun f(name: String) = File(cache, name).apply { writeBytes(ByteArray(4096) { 1 }) }

    @Before fun setUp() { cache = tmp.newFolder("files", "vkbridge-pipelines") }

    @Test fun findsOnlyThisGamesFilesBySteamSuffix() {
        val a = f("13b5-0a1b2c3d-0123456789abcdef0123456789abcdef-steam1196590.vkpc")
        val sidecar = f("13b5-0a1b2c3d-0123456789abcdef0123456789abcdef-steam1196590.vkpc.tmp")
        f("13b5-0a1b2c3d-0123456789abcdef0123456789abcdef-steam11965900.vkpc")
        f("13b5-0a1b2c3d-0123456789abcdef0123456789abcdef-steam19659.vkpc")
        f("13b5-0a1b2c3d-0123456789abcdef0123456789abcdef-game.vkpc")
        File(cache, "steam1196590.vkpc").mkdirs()
        assertEquals(listOf(a.name, sidecar.name).sorted(), ShaderParts.pipelineFiles(cache, 1196590).map { it.name }.sorted())
    }

    @Test fun clearDeletesOnlyThatGamesFiles() {
        val a = f("x-steam100.vkpc")
        val other = f("x-steam200.vkpc")
        assertTrue(ShaderParts.clearPipeline(ShaderParts.pipelineFiles(cache, 100), cache))
        assertFalse(a.exists())
        assertTrue(other.exists())
    }

    @Test fun aLinkOrAFileOutsideTheFolderIsNotDeleted() {
        val outside = File(tmp.newFolder("outside"), "x-steam100.vkpc").apply { writeBytes(ByteArray(10)) }
        Files.createSymbolicLink(File(cache, "y-steam100.vkpc").toPath(), outside.toPath())
        assertEquals(emptyList<File>(), ShaderParts.pipelineFiles(cache, 100))
        assertFalse(ShaderParts.clearPipeline(listOf(outside), cache))
        assertFalse(ShaderParts.clearPipeline(listOf(File(cache, "y-steam100.vkpc")), cache))
        assertTrue(outside.exists())
        // a path that climbs out of the folder
        val sneaky = File(cache, "../outside/x-steam100.vkpc")
        assertFalse(ShaderParts.clearPipeline(listOf(sneaky), cache))
        assertTrue(outside.exists())
    }
}
