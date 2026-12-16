package com.droiddeck.launcher.session

import com.droiddeck.launcher.runtime.LinuxRuntime
import java.io.File
import java.util.zip.ZipFile
import org.junit.After
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

/**
 * a player log: the bridge's saved failed shaders (the .spv files in failed-spv/, small SPIR-V modules written when a pipeline compile fails or
 * hangs) came out of the scrubber as "<unsupported encoding; file withheld>" (38 B); for a driver compiler hang they are the
 * evidence. SPIR-V under failed-spv/ and stuck-spirv/ goes in as it is (shader bytecode, no personal data), 256 KB each and
 * 2 MB in all at most, and INDEX.txt names them.
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class SessionLogShareSpvTest {
    private val app get() = RuntimeEnvironment.getApplication()
    private val logs get() = LinuxRuntime.logDir(app)

    @After fun clean() {
        SessionLogShare.clear(app)
        logs.listFiles()?.forEach { it.deleteRecursively() }
    }

    private fun spirv(size: Int, seed: Int): ByteArray = ByteArray(size) { i ->
        when (i) { 0 -> 0x03; 1 -> 0x02; 2 -> 0x23; 3 -> 0x07; else -> ((i * 31 + seed) and 0xff).toByte() }
    }

    private fun bytes(zip: File, name: String): ByteArray? = ZipFile(zip).use { z -> z.getEntry(name)?.let { z.getInputStream(it).readBytes() } }

    @Test fun failedShadersGoInAsTheyAreWithinTheirCapsAndTheIndexNamesThem() {
        val dir = File(logs, "2026-11-08-07-steam").apply { mkdirs() }
        File(dir, "session.log").writeText("ran\n")
        val failed = File(dir, "failed-spv").apply { mkdirs() }
        val one = spirv(1200, 1).also { File(failed, "failed-LOP-Win64-Shipp-14260-d61-0-cs.spv").writeBytes(it) }
        val stuck = spirv(4000, 2).also { File(dir, "stuck-spirv").apply { mkdirs() }.resolve("h-0123abcd.spv").writeBytes(it) }
        File(failed, "failed-big-1-cs.spv").writeBytes(spirv(300 * 1024, 3))
        File(failed, "not-spirv.spv").writeBytes(byteArrayOf(0, 1, 2, 3, 4, 5, 6, 7) + "sessionid=abc".toByteArray())
        val zip = SessionLogShare.zipFolder(app, dir)!!
        assertArrayEquals(one, bytes(zip, "2026-11-08-07-steam/failed-spv/failed-LOP-Win64-Shipp-14260-d61-0-cs.spv"))
        assertArrayEquals(stuck, bytes(zip, "2026-11-08-07-steam/stuck-spirv/h-0123abcd.spv"))
        // over 256 KB, or not SPIR-V at all: the scrubber's copy as before, never the raw bytes
        assertEquals("<unsupported encoding; file withheld>\n", String(bytes(zip, "2026-11-08-07-steam/failed-spv/failed-big-1-cs.spv")!!))
        assertTrue(String(bytes(zip, "2026-11-08-07-steam/failed-spv/not-spirv.spv")!!).contains("withheld"))
        val index = String(bytes(zip, "INDEX.txt")!!)
        assertTrue(index, index.contains("Shaders as saved (SPIR-V, unscrubbed: no personal data; 256 KB each, 2 MB in all at most): 2 file(s)"))
        assertTrue(index, index.contains("  2026-11-08-07-steam/failed-spv/failed-LOP-Win64-Shipp-14260-d61-0-cs.spv (1 KB)"))
        assertTrue(index, index.contains("  2026-11-08-07-steam/failed-spv/failed-big-1-cs.spv: withheld (over 256 KB)"))
    }

    @Test fun theTotalStaysUnderTwoMegabytes() {
        val dir = File(logs, "2026-11-08-08-steam").apply { mkdirs() }
        File(dir, "session.log").writeText("ran\n")
        val failed = File(dir, "failed-spv").apply { mkdirs() }
        repeat(10) { File(failed, "failed-%02d-cs.spv".format(it)).writeBytes(spirv(250 * 1024, it)) }
        val zip = SessionLogShare.zipFolder(app, dir)!!
        val raw = (0 until 10).count { bytes(zip, "2026-11-08-08-steam/failed-spv/failed-%02d-cs.spv".format(it))!!.size == 250 * 1024 }
        assertEquals(8, raw)
        assertTrue(String(bytes(zip, "INDEX.txt")!!).contains("failed-09-cs.spv: withheld (over the 2 MB for shaders)"))
    }
}
