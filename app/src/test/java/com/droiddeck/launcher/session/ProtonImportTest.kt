package com.droiddeck.launcher.session

import com.droiddeck.launcher.session.ProtonImport.Refusal
import org.apache.commons.compress.archivers.tar.TarArchiveEntry
import org.apache.commons.compress.archivers.tar.TarArchiveOutputStream
import org.apache.commons.compress.archivers.tar.TarConstants
import org.apache.commons.compress.compressors.gzip.GzipCompressorOutputStream
import org.apache.commons.compress.compressors.xz.XZCompressorOutputStream
import org.junit.After
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Before
import org.junit.Test
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.OutputStream
import java.nio.file.Files
import java.security.MessageDigest

/**
 * Import a Proton build from a file: the archive is untrusted. Every entry is checked before it is written
 * (absolute paths, '..', links that leave the build, writes through a link, device nodes), the build must be an ARM64
 * Proton (manifest, compatibilitytool.vdf, an AArch64 wine), its folder name must not pose as a MaliBridge build or replace
 * one that is there, and a refused import leaves nothing behind.
 */
class ProtonImportTest {
    private lateinit var base: File
    private lateinit var tools: File
    private val gb = 1024L * 1024 * 1024

    @Before fun setup() {
        base = Files.createTempDirectory("proton-import").toFile()
        tools = File(base, "Steam/compatibilitytools.d").apply { mkdirs() }
    }

    @After fun clean() { base.deleteRecursively() }

    private sealed class E(val name: String) {
        class Dir(name: String) : E(name)
        class F(name: String, val bytes: ByteArray, val mode: Int = 0b110_100_100) : E(name)
        class Link(name: String, val target: String) : E(name)
        class Hard(name: String, val target: String) : E(name)
        class Dev(name: String) : E(name)
    }

    private fun elf(machine: Int) = ByteArray(64).also {
        byteArrayOf(0x7f, 'E'.code.toByte(), 'L'.code.toByte(), 'F'.code.toByte(), 2, 1, 1).copyInto(it)
        it[18] = (machine and 0xff).toByte(); it[19] = (machine shr 8).toByte()
    }

    private fun proton(top: String, internal: String = top, machine: Int = 183): List<E> = listOf(
        E.Dir("$top/"),
        E.F("$top/toolmanifest.vdf", "\"manifest\"\n{\n  \"version\" \"2\"\n  \"commandline\" \"/proton %verb%\"\n}\n".toByteArray()),
        E.F("$top/compatibilitytool.vdf", ("\"compatibilitytools\"\n{\n  \"compat_tools\"\n  {\n    \"$internal\"\n    {\n" +
            "      \"install_path\" \".\"\n      \"display_name\" \"$internal\"\n      \"from_oslist\" \"windows\"\n      \"to_oslist\" \"linux\"\n    }\n  }\n}\n").toByteArray()),
        E.F("$top/proton", "#!/usr/bin/env python3\n".toByteArray(), 0b111_101_101),
        E.Dir("$top/files/"), E.Dir("$top/files/bin/"),
        E.F("$top/files/bin/wine", elf(machine), 0b111_101_101),
        E.Link("$top/files/bin/wine64", "wine"),
        E.Dir("$top/files/lib/"),
        E.Dir("$top/files/lib/wine/"),
        E.Hard("$top/files/lib/wine-copy", "$top/files/bin/wine"),
    )

    private fun tar(entries: List<E>, compress: (OutputStream) -> OutputStream = { GzipCompressorOutputStream(it) }): ByteArray {
        val out = ByteArrayOutputStream()
        TarArchiveOutputStream(compress(out)).use { t ->
            t.setLongFileMode(TarArchiveOutputStream.LONGFILE_POSIX)
            for (e in entries) {
                val entry = when (e) {
                    is E.Dir -> TarArchiveEntry(e.name)
                    // preserveAbsolutePath: an archive made with tar -P keeps a leading '/' (commons-compress drops it by default)
                    is E.F -> TarArchiveEntry(e.name, true).apply { size = e.bytes.size.toLong(); mode = 0x8000 or e.mode }
                    is E.Link -> TarArchiveEntry(e.name, TarConstants.LF_SYMLINK).apply { linkName = e.target }
                    is E.Hard -> TarArchiveEntry(e.name, TarConstants.LF_LINK).apply { linkName = e.target }
                    is E.Dev -> TarArchiveEntry(e.name, TarConstants.LF_CHR)
                }
                t.putArchiveEntry(entry)
                if (e is E.F) t.write(e.bytes)
                t.closeArchiveEntry()
            }
        }
        return out.toByteArray()
    }

    private fun run(bytes: ByteArray, free: Long = 100 * gb, limits: ProtonImport.Limits = ProtonImport.Limits()) =
        ProtonImport.import(ByteArrayInputStream(bytes), tools, free, limits)

    private fun refused(why: Refusal, bytes: ByteArray, free: Long = 100 * gb, limits: ProtonImport.Limits = ProtonImport.Limits()) {
        val before = tools.list()!!.toSet()
        try {
            run(bytes, free, limits)
            fail("expected $why")
        } catch (e: ProtonImport.Refused) {
            assertEquals(e.detail, why, e.why)
        }
        // nothing is left behind: no staging folder, no half build
        assertEquals(before, tools.list()!!.toSet())
        assertFalse(File(base, "evil").exists())
        assertFalse(File(base, "Steam/evil").exists())
    }

    @Test fun anArm64ProtonBuildIsUnpackedWithItsLinksAndExecBits() {
        val bytes = tar(proton("GE-Proton11-12"))
        val done = run(bytes)
        assertEquals("GE-Proton11-12", done.dir)
        assertEquals("GE-Proton11-12", done.internalName)
        val sha = MessageDigest.getInstance("SHA-256").digest(bytes).joinToString("") { "%02x".format(it) }
        assertEquals(sha, done.sha256)
        val dir = File(tools, "GE-Proton11-12")
        assertTrue(File(dir, "proton").canExecute())
        assertTrue(File(dir, "files/bin/wine").canExecute())
        assertFalse(File(dir, "toolmanifest.vdf").canExecute())
        val link = File(dir, "files/bin/wine64").toPath()
        assertTrue(Files.isSymbolicLink(link))
        assertEquals("wine", Files.readSymbolicLink(link).toString())
        assertArrayEquals(File(dir, "files/bin/wine").readBytes(), File(dir, "files/lib/wine-copy").readBytes())
        assertEquals(setOf("GE-Proton11-12"), tools.list()!!.toSet())
    }

    @Test fun everyAcceptedImportIsABuildTheProtonListShowsWithItsRemoveButton() {
        // INT64A 11-15: a build without files/lib/wine was accepted but had no row (and no remove button) in the Proton list
        val done = run(tar(proton("GE-Proton11-12")))
        assertTrue(ComponentsManager.isProtonDir(File(tools, done.dir)))
    }

    @Test fun aBuildWithoutFilesLibWineIsRefusedSinceTheProtonListWouldNotShowIt() {
        refused(Refusal.NOT_PROTON, tar(proton("P").filterNot { it.name == "P/files/lib/wine/" }))
    }

    @Test fun aBuildWithoutTheProtonScriptIsRefusedSinceTheProtonListWouldNotShowIt() {
        val entries = proton("P").map {
            if (it.name == "P/toolmanifest.vdf") E.F(it.name, "\"manifest\"\n{\n  \"commandline\" \"/run %verb%\"\n}\n".toByteArray())
            else if (it.name == "P/proton") E.F("P/run", "#!/bin/sh\n".toByteArray(), 0b111_101_101)
            else it
        }
        refused(Refusal.NOT_PROTON, tar(entries))
    }

    @Test fun xzAndDotSlashNamesWork() {
        val entries = proton("proton-cachyos-10.0-sunset-slr-arm64").map {
            when (it) {
                is E.Dir -> E.Dir("./" + it.name)
                is E.F -> E.F("./" + it.name, it.bytes, it.mode)
                is E.Link -> E.Link("./" + it.name, it.target)
                is E.Hard -> E.Hard("./" + it.name, it.target)
                is E.Dev -> it
            }
        }
        val done = run(tar(listOf(E.Dir("./")) + entries) { XZCompressorOutputStream(it) })
        assertEquals("proton-cachyos-10.0-sunset-slr-arm64", done.dir)
        assertTrue(File(tools, done.dir + "/proton").canExecute())
    }

    @Test fun dotDotAndAbsolutePathsAreRefused() {
        refused(Refusal.UNSAFE_PATH, tar(proton("P") + E.F("P/../../evil", "x".toByteArray())))
        refused(Refusal.UNSAFE_PATH, tar(proton("P") + E.F("P/files/../../../evil", "x".toByteArray())))
        refused(Refusal.UNSAFE_PATH, tar(listOf(E.F("/tmp/evil", "x".toByteArray())) + proton("P")))
    }

    @Test fun linksThatLeaveTheBuildAreRefused() {
        refused(Refusal.UNSAFE_LINK, tar(proton("P") + E.Link("P/files/etc", "/etc")))
        refused(Refusal.UNSAFE_LINK, tar(proton("P") + E.Link("P/files/up", "../../evil")))
        // each link alone stays inside, together they lead out (x -> '.' makes 'x/..' the parent of the build)
        refused(Refusal.UNSAFE_LINK, tar(proton("P") + E.Link("P/c", "x/../evil") + E.Link("P/x", ".")))
        // a hard link to something outside, or to an entry not written yet
        refused(Refusal.UNSAFE_LINK, tar(proton("P") + E.Hard("P/h", "../evil")))
        refused(Refusal.UNSAFE_LINK, tar(proton("P") + E.Hard("P/h", "P/later")))
    }

    @Test fun nothingIsWrittenThroughALink() {
        refused(Refusal.UNSAFE_PATH, tar(proton("P") + E.Link("P/d", "files") + E.F("P/d/evil", "x".toByteArray())))
    }

    @Test fun deviceNodesAreRefused() {
        refused(Refusal.UNSUPPORTED_ENTRY, tar(proton("P") + E.Dev("P/files/null")))
    }

    @Test fun oneFolderOnly() {
        refused(Refusal.NOT_ONE_FOLDER, tar(proton("P") + proton("Q")))
        refused(Refusal.NOT_ONE_FOLDER, tar(listOf(E.F("README", "x".toByteArray())) + proton("P")))
    }

    @Test fun anX8664BuildIsRefusedWithItsOwnReason() {
        refused(Refusal.X86_64, tar(proton("GE-Proton10-25", machine = 62)))
        refused(Refusal.NOT_ARM64, tar(proton("Odd", machine = 40)))
    }

    @Test fun aWinlatorPackageIsNamedAsOne() {
        refused(Refusal.WINLATOR, tar(listOf(E.F("profile.json", "{}".toByteArray()), E.Dir("system32/"), E.F("system32/d3d11.dll", ByteArray(8)))))
        refused(Refusal.WINLATOR, tar(listOf(E.Dir("wine/"), E.F("wine/profile.json", "{}".toByteArray()), E.Dir("wine/bin/"))))
    }

    @Test fun aFolderWithoutAProtonManifestIsNotAProton() {
        refused(Refusal.NOT_PROTON, tar(listOf(E.Dir("P/"), E.F("P/readme", "x".toByteArray()))))
    }

    @Test fun aFolderCannotPoseAsAMaliBridgeBuildOrReplaceOne() {
        refused(Refusal.OWN_NAME, tar(proton("DroidDeck-Proton-11-11.10")))
        refused(Refusal.OWN_NAME, tar(proton("droiddeck-proton-11-12.8")))
        refused(Refusal.RESERVED_NAME, tar(proton("droiddeck-fex")))
        refused(Refusal.RESERVED_NAME, tar(proton("droiddeck-proton-arm64")))
        refused(Refusal.RESERVED_NAME, tar(proton("P", internal = "proton_experimental")))
        File(tools, "GE-Proton11-12").mkdirs()
        File(tools, "GE-Proton11-12/keep").writeText("mine")
        refused(Refusal.EXISTS, tar(proton("GE-Proton11-12")))
        assertEquals("mine", File(tools, "GE-Proton11-12/keep").readText())
    }

    @Test fun anInternalNameAnotherToolUsesIsRefused() {
        File(tools, "Other").mkdirs()
        File(tools, "Other/compatibilitytool.vdf").writeText("\"compatibilitytools\" { \"compat_tools\" { \"GE-Proton11-12\" { } } }")
        refused(Refusal.NAME_CLASH, tar(proton("GE-Proton11-12-renamed", internal = "GE-Proton11-12")))
    }

    @Test fun sizeAndSpaceLimits() {
        refused(Refusal.NO_SPACE, tar(proton("P")), free = 3 * gb)
        refused(Refusal.TOO_BIG, tar(proton("P") + E.F("P/files/big", ByteArray(200_000))), limits = ProtonImport.Limits(maxBytes = 100_000))
        refused(Refusal.TOO_BIG, tar(proton("P")), limits = ProtonImport.Limits(maxEntries = 3))
    }

    @Test fun somethingThatIsNotACompressedTarIsRefused() {
        refused(Refusal.FORMAT, ByteArray(4096) { (it * 7).toByte() })
        refused(Refusal.FORMAT, "PK\u0003\u0004 a zip".toByteArray())
    }

    @Test fun leftoversOfAnEarlierImportAreCleared() {
        File(tools, ".droiddeck-import-123/P").mkdirs()
        run(tar(proton("GE-Proton11-12")))
        assertEquals(setOf("GE-Proton11-12"), tools.list()!!.toSet())
    }
}
