package com.droiddeck.launcher.gpu

import com.github.luben.zstd.Zstd
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.ByteArrayInputStream
import java.io.File

class RecipeSeedsTest {
    @get:Rule val tmp = TemporaryFolder()

    private val seedName = "steam2357570-7aeae9450388d28a.vkrcp"
    private val body = ("VKBRCP01" + "x".repeat(5000)).toByteArray()
    private fun assets(vararg extra: Pair<String, ByteArray>): Map<String, ByteArray> =
        mapOf("$seedName.zst" to Zstd.compress(body)) + extra

    private fun run(a: Map<String, ByteArray>, dir: File) =
        RecipeSeeds.install(a.keys.toList(), { a[it]?.let(::ByteArrayInputStream) }, dir)

    @Test fun missingRecipeIsCopiedInDecompressed() {
        val dir = tmp.newFolder("pipelines")
        assertEquals(listOf(seedName), run(assets(), dir))
        assertArrayEquals(body, File(dir, seedName).readBytes())
        assertEquals(listOf(seedName), dir.list()!!.toList())
    }

    @Test fun localRecipeIsNeverReplaced() {
        val dir = tmp.newFolder("pipelines")
        File(dir, seedName).writeText("mine")
        assertEquals(emptyList<String>(), run(assets(), dir))
        assertEquals("mine", File(dir, seedName).readText())
    }

    @Test fun setAsideRecipeKeepsTheSeedOut() {
        // the server set a file of another fingerprint aside as <name>.old: the player had one, so no seed
        val dir = tmp.newFolder("pipelines")
        File(dir, "$seedName.old").writeText("old")
        assertEquals(emptyList<String>(), run(assets(), dir))
        assertFalse(File(dir, seedName).exists())
    }

    @Test fun badOrForeignAssetsLeaveNothingBehind() {
        val dir = tmp.newFolder("pipelines")
        val a = mapOf("bad-" + seedName + ".zst" to "not zstd".toByteArray(), "../evil.vkrcp.zst" to Zstd.compress(body), "readme.txt" to ByteArray(1))
        assertEquals(emptyList<String>(), run(a, dir))
        assertEquals(emptyList<String>(), dir.list()!!.toList())
    }

    // 12-01: seeds per GPU folder (Overwatch: the G720 seed matched 0 of 346 creates on a G925)
    private fun runGpu(a: Map<String, ByteArray>, dir: File, gpu: String?) = RecipeSeeds.install(
        { folder -> a.keys.filter { it.startsWith("$folder/") }.map { it.removePrefix("$folder/") } },
        { a[it]?.let(::ByteArrayInputStream) }, dir, gpu)

    private val perGpu = mapOf("recipe-seeds/13b5-c8700000/$seedName.zst" to Zstd.compress(body))

    @Test fun seedIsCopiedOnItsGpu() {
        val dir = tmp.newFolder("pipelines")
        assertEquals(listOf(seedName), runGpu(perGpu, dir, "13b5-c8700000"))
        assertArrayEquals(body, File(dir, seedName).readBytes())
    }

    @Test fun seedOfAnotherGpuIsNotCopied() {
        val dir = tmp.newFolder("pipelines")
        assertEquals(emptyList<String>(), runGpu(perGpu, dir, "13b5-d8300010"))
        assertEquals(emptyList<String>(), dir.list()!!.toList())
    }

    @Test fun unknownGpuGetsNoSeed() {
        val dir = tmp.newFolder("pipelines")
        assertEquals(emptyList<String>(), runGpu(perGpu, dir, null))
        assertEquals(emptyList<String>(), runGpu(perGpu, dir, "../x"))
        assertEquals(emptyList<String>(), dir.list()!!.toList())
    }

    @Test fun gpuTagIsTheBridgesName() {
        assertEquals("13b5-c8700000", RecipeSeeds.gpuTag(mapOf("vendor_id" to "0x13b5", "device_id" to "0xc8700000")))
        assertEquals("1002-744c", RecipeSeeds.gpuTag(mapOf("vendor_id" to "0x1002", "device_id" to "0x0000744c")))
        assertEquals(null, RecipeSeeds.gpuTag(mapOf("error" to "no Vulkan device")))
    }
}
