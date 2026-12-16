package com.droiddeck.launcher.session

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.ByteArrayOutputStream

/**
 * LOG-AUDIT (a player log: 'libvkbridge_server.so CRASH_NATIVE null pointer dereference' in device.txt, the crash buffer had rolled
 * over, so where it crashed was never known): Android's tombstone for the record, read back as text, written once.
 * The fixture is a tombstone built here with the field numbers of system/core/debuggerd/proto/tombstone.proto (main), with the
 * shape of the rows 145/198 driver fault (SEGV_ACCERR in libGLES_mali.so) and made-up values.
 */
class ExitTracesTest {
    @get:Rule val tmp = TemporaryFolder()

    private class Pb {
        val out = ByteArrayOutputStream()
        private fun varint(v: Long) { var x = v; while (true) { if (x and 0x7fL.inv() == 0L) { out.write(x.toInt()); return }; out.write(((x and 0x7f) or 0x80).toInt()); x = x ushr 7 } }
        fun v(field: Int, value: Long) = apply { varint((field.toLong() shl 3) or 0); varint(value) }
        fun s(field: Int, value: String) = b(field, value.toByteArray())
        fun b(field: Int, value: ByteArray) = apply { varint((field.toLong() shl 3) or 2); varint(value.size.toLong()); out.write(value) }
        fun m(field: Int, value: Pb) = b(field, value.bytes())
        fun bytes(): ByteArray = out.toByteArray()
    }

    private fun tombstone(): ByteArray {
        val frame0 = Pb().v(1, 0xa177bc).v(2, 0x7a00a177bc).s(4, "").s(6, "/vendor/lib64/egl/libGLES_mali.so").s(8, "0123abcd0123abcd")
        val frame1 = Pb().v(1, 0x4f210).s(4, "vkb_srv_allocate_memory").v(5, 0x1c4).s(6, "/data/app/~~x/com.droiddeck.launcher.mali-y/lib/arm64/libvkbridge_server.so")
        val crashing = Pb().v(1, 24123).s(2, "vkb-dev4")
            .m(3, Pb().s(1, "x0").v(2, 0x5ec2e7)).s(7, "a backtrace note")   // registers: never written
            .m(4, frame0).m(4, frame1)
            .m(5, Pb().s(1, "sp").s(2, "[stack]").b(4, "MEMDUMPBYTES".toByteArray()))  // memory: never written
        val other = Pb().v(1, 24100).s(2, "vkbridge-server")
        val signal = Pb().v(1, 11).s(2, "SIGSEGV").v(3, 2).s(4, "SEGV_ACCERR").v(8, 1).v(9, 0x7b40001000)
        val log = Pb().s(1, "11-09 10:37:03.308").v(2, 24100).v(3, 24123).v(4, 6).s(5, "vkbridge-server").s(6, "CONTAINED driver crash: signal 11\n")
        return Pb().v(1, 1).s(2, "POCO/fingerprint").s(4, "2026-11-09 10:37:03.300+0300").v(5, 24100).v(6, 24123).v(7, 10234)
            .s(9, "/data/app/~~x/com.droiddeck.launcher.mali-y/lib/arm64/libvkbridge_server.so").s(9, "--socket")
            .v(20, 412).m(10, signal).s(14, "").m(15, Pb().s(1, "null pointer dereference"))
            .m(16, Pb().v(1, 24123).m(2, crashing)).m(16, Pb().v(1, 24100).m(2, other))
            .m(18, Pb().s(1, "main").m(2, log))
            .m(19, Pb().v(1, 42).s(2, "/storage/emulated/0/Private/notes.txt"))      // open files: never written
            .bytes()
    }

    @Test fun aTombstoneReadsBackAsTheCrashSignalAndTheCrashingThreadsBacktrace() {
        val text = ExitTraces.tombstoneText(tombstone(), "libvkbridge_server.so")
        assertTrue(text, text.contains("pid 24100, crashing thread 24123 (vkb-dev4), process up 412 s"))
        assertTrue(text, text.contains("Signal: 11 (SIGSEGV), code 2 (SEGV_ACCERR), fault address 0x7b40001000"))
        assertTrue(text, text.contains("Cause: null pointer dereference"))
        assertTrue(text, text.contains("#00 pc 0000000000a177bc  /vendor/lib64/egl/libGLES_mali.so (BuildId: 0123abcd0123abcd)"))
        assertTrue(text, text.contains("#01 pc 000000000004f210  /data/app/~~x/com.droiddeck.launcher.mali-y/lib/arm64/libvkbridge_server.so (vkb_srv_allocate_memory+452)"))
        assertTrue(text, text.contains("note: a backtrace note"))
        assertTrue(text, text.contains("Other threads (1): 24100 vkbridge-server"))
        assertTrue(text, text.contains("11-09 10:37:03.308 24100 24123 E vkbridge-server: CONTAINED driver crash: signal 11"))
        for (never in listOf("MEMDUMPBYTES", "notes.txt", "5ec2e7")) assertFalse("wrote $never", text.contains(never))
    }

    @Test fun aDamagedTombstoneSaysSoInsteadOfFailing() {
        val text = ExitTraces.tombstoneText(byteArrayOf(0x0a, 0x7f, 0x01), "x")
        assertTrue(text, text.contains("could not be read"))
    }

    @Test fun eachTraceIsWrittenOnceRecentOnesOnlyAtMostThree() {
        val seen = tmp.newFile("seen.txt").also { it.delete() }
        val dir = tmp.newFolder("2026-11-09-10-steam")
        val now = 1_794_000_000_000L
        val traces = listOf(
            ExitTraces.Trace(now - 60_000, 24100, "libvkbridge_server.so", true, tombstone()),
            ExitTraces.Trace(now - 120_000, 23000, "com.droiddeck.launcher.mali", false, "----- pid 23000 at 2026 -----\n\"main\" prio=5\n".toByteArray()),
            ExitTraces.Trace(now - 8L * 24 * 3600 * 1000, 100, "old", true, tombstone()),
            ExitTraces.Trace(now - 1_000, 1, "a", false, "x".toByteArray()),
            ExitTraces.Trace(now - 2_000, 2, "b", false, "y".toByteArray()),
        )
        val first = ExitTraces.writeNew(seen, dir, traces, now)
        assertEquals(3, first.size)
        assertTrue(first.all { it.name.startsWith("android-exit-") })
        val second = ExitTraces.writeNew(seen, dir, traces, now)
        assertEquals(listOf("anr"), second.map { it.name.substringAfterLast('-').removeSuffix(".txt") })
        assertTrue(second[0].readText().startsWith("Android's ANR record (the app did not respond) of com.droiddeck.launcher.mali"))
        assertTrue(ExitTraces.writeNew(seen, dir, traces, now).isEmpty())  // the 8-day-old one never
    }
}
