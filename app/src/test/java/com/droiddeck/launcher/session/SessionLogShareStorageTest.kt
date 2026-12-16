package com.droiddeck.launcher.session

import java.io.File
import java.nio.file.Files
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * STORAGE-LOW (11-21): a full /data broke game starts on a G925 tablet (FEX 'Unhandled non-JIT atomic' and
 * 'Exception 0x80000002' in libc memcpy: a mapped page the full disk cannot back) and no report line named the storage, although
 * device.txt carried 'App storage free'. The Send logs copy of the report now says it as a Summary item under 2 GB free, and names
 * those two lines when a game log of the session has them.
 */
class SessionLogShareStorageTest {
    private val dir: File = Files.createTempDirectory("storage").toFile()

    @After fun clean() { dir.deleteRecursively() }

    private val report = """
        |# MaliBridge session report
        |
        |## Summary: 1 issue
        |
        |1. steam.exe: a device for 2 s and no frame presented
        |
        |## Notes (not problems)
        |""".trimMargin()

    private fun device(vararg free: String) =
        File(dir, "device.txt").writeText(free.joinToString("") { "Thermal status          NONE\nApp storage free        $it\n" })

    @Test fun underTwoGbIsASummaryItemWithTheLowestValue() {
        device("1.9 GB", "618 MB")
        val out = SessionLogShare.reportWithStorage(report, dir)
        assertTrue(out, out.contains("## Summary: 2 issues"))
        assertTrue(out, out.contains("2. app storage was low: 618 MB free (under 2 GB, device.txt)"))
    }

    @Test fun theStorageFullLinesOfAGameLogAreNamed() {
        device("400 MB")
        File(dir, "games/20261121-0101-x-1245620").mkdirs()
        File(dir, "games/20261121-0101-x-1245620/steam-1245620.log").writeText(
            "ERROR: Unhandled non-JIT atomic: 0x1234\nwine: Unhandled exception 0x80000002 in thread 1 at address 7f (libc.so.6 memcpy)\n")
        val out = SessionLogShare.reportWithStorage(report, dir)
        assertTrue(out, out.contains("app storage was low: 400 MB free"))
        assertTrue(out, out.contains("'Unhandled non-JIT atomic'"))
        assertTrue(out, out.contains("'0x80000002'"))
    }

    @Test fun enoughStorageOrNoDeviceFileLeavesTheReportAlone() {
        assertEquals(report, SessionLogShare.reportWithStorage(report, dir))
        device("87.9 GB", "2.0 GB")
        assertEquals(report, SessionLogShare.reportWithStorage(report, dir))
    }
}
