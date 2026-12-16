package com.droiddeck.launcher.session

import android.content.Context
import android.util.Log
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/**
 * LOG-AUDIT (a player log: device.txt listed 'libvkbridge_server.so CRASH_NATIVE null pointer dereference' a day before the upload,
 * and the crash buffer no longer held it, so where it crashed was never known): Android keeps, with its record of how one of the
 * app's processes ended, the crash's tombstone (native crash, Android 12+, a protobuf) or the ANR's thread dump (Android 11+), and
 * hands them to the app itself (ApplicationExitInfo.getTraceInputStream). Each one is written ONCE, into the first session folder
 * collected after it happened, as android-exit-<time>-<pid>-<native|anr>.txt: for a tombstone the signal, fault address, abort
 * message, cause, the crashing thread's backtrace (file, function, build id), the other threads' names and the process's last log
 * lines; never registers, memory or open files. The folder's scrub pass and Send logs scrub it like any other file. Read at
 * collection only (a session's end or the next app start), at most [MAX_TRACES] each time; nothing while a session runs.
 */
object ExitTraces {
    private const val TAG = "ExitTraces"
    internal const val SEEN_FILE = "exit-traces-seen.txt"
    internal const val MAX_TRACES = 3
    internal const val MAX_AGE_MS = 7L * 24 * 3600 * 1000
    internal const val MAX_IN = 4 shl 20
    internal const val MAX_OUT = 64 shl 10
    internal const val MAX_FRAMES = 64
    internal const val MAX_LOG_LINES = 40

    class Trace(val time: Long, val pid: Int, val process: String, val native: Boolean, val bytes: ByteArray)

    fun write(context: Context, dir: File) {
        if (android.os.Build.VERSION.SDK_INT < 30) {
            com.droiddeck.launcher.core.Readability.absent("Android's crash and ANR traces", "Android ${android.os.Build.VERSION.SDK_INT} (needs 11)")
            return
        }
        runCatching {
            val am = context.getSystemService(android.app.ActivityManager::class.java) ?: return
            val records = am.getHistoricalProcessExitReasons(null, 0, 16)
            val traces = records.mapNotNull { e ->
                val native = e.reason == android.app.ApplicationExitInfo.REASON_CRASH_NATIVE
                if (!native && e.reason != android.app.ApplicationExitInfo.REASON_ANR) return@mapNotNull null
                val bytes = runCatching { e.traceInputStream?.use { readCapped(it) } }.getOrNull() ?: return@mapNotNull null
                Trace(e.timestamp, e.pid, e.processName, native, bytes)
            }
            writeNew(File(context.noBackupFilesDir, SEEN_FILE), dir, traces, System.currentTimeMillis())
        }.onFailure { Log.w(TAG, "Android's crash and ANR traces", it) }
    }

    /** Writes the traces not written before (by time and pid) into [dir]; returns the files written. */
    internal fun writeNew(seenFile: File, dir: File, traces: List<Trace>, now: Long): List<File> {
        val seen = runCatching { seenFile.readLines().toMutableList() }.getOrDefault(mutableListOf())
        val written = ArrayList<File>()
        for (t in traces.sortedByDescending { it.time }) {
            if (written.size >= MAX_TRACES) break
            val key = "${t.time}:${t.pid}"
            if (key in seen || now - t.time > MAX_AGE_MS) continue
            val name = "android-exit-" + SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(Date(t.time)) +
                "-${t.pid}-${if (t.native) "native" else "anr"}.txt"
            val text = if (t.native) tombstoneText(t.bytes, t.process) else anrText(t.bytes, t.process)
            val out = File(dir, name)
            if (runCatching { out.writeText(text.take(MAX_OUT)) }.isSuccess) {
                written += out
                seen += key
            }
        }
        if (written.isNotEmpty()) runCatching { seenFile.writeText(seen.takeLast(64).joinToString("") { "$it\n" }) }
        return written
    }

    private fun readCapped(input: java.io.InputStream): ByteArray {
        val out = java.io.ByteArrayOutputStream()
        val buf = ByteArray(16 shl 10)
        while (out.size() < MAX_IN) {
            val n = input.read(buf, 0, minOf(buf.size, MAX_IN - out.size()))
            if (n < 0) break
            out.write(buf, 0, n)
        }
        return out.toByteArray()
    }

    internal fun anrText(bytes: ByteArray, process: String): String =
        "Android's ANR record (the app did not respond) of $process: the thread dump Android kept, as it gave it\n\n" +
            String(bytes, Charsets.UTF_8).take(MAX_OUT)

    // ---- a minimal protobuf reader for Android's tombstone (system/core/debuggerd/proto/tombstone.proto) ----

    private class Reader(val b: ByteArray, var at: Int, val end: Int) {
        fun more() = at < end
        fun varint(): Long {
            var shift = 0
            var v = 0L
            while (at < end && shift < 64) {
                val c = b[at++].toInt() and 0xff
                v = v or ((c and 0x7f).toLong() shl shift)
                if (c and 0x80 == 0) return v
                shift += 7
            }
            throw IllegalArgumentException("varint")
        }
        /** (field, wire, value or sub-range): value for varint/fixed, range for length-delimited. */
        fun next(): Field {
            val key = varint()
            val field = (key ushr 3).toInt()
            return when ((key and 7).toInt()) {
                0 -> Field(field, varint(), 0, 0)
                1 -> { require(at + 8 <= end); var v = 0L; for (i in 0 until 8) v = v or ((b[at + i].toLong() and 0xff) shl (8 * i)); at += 8; Field(field, v, 0, 0) }
                2 -> { val n = varint().toInt(); require(n in 0..(end - at)); val f = Field(field, -1, at, at + n); at += n; f }
                5 -> { require(at + 4 <= end); var v = 0L; for (i in 0 until 4) v = v or ((b[at + i].toLong() and 0xff) shl (8 * i)); at += 4; Field(field, v, 0, 0) }
                else -> throw IllegalArgumentException("wire type")
            }
        }
    }

    private class Field(val number: Int, val value: Long, val from: Int, val to: Int)

    private fun str(b: ByteArray, f: Field) = String(b, f.from, f.to - f.from, Charsets.UTF_8)
    private fun sub(b: ByteArray, f: Field) = Reader(b, f.from, f.to)

    private class Frame(var relPc: Long = 0, var function: String? = null, var offset: Long = 0, var file: String? = null, var buildId: String? = null)
    private class Thread(var id: Long = 0, var name: String = "", val frames: MutableList<Frame> = ArrayList(), val notes: MutableList<String> = ArrayList())

    private fun frame(b: ByteArray, r: Reader): Frame {
        val f = Frame()
        while (r.more()) {
            val x = r.next()
            when (x.number) {
                1 -> f.relPc = x.value
                4 -> f.function = str(b, x)
                5 -> f.offset = x.value
                6 -> f.file = str(b, x)
                8 -> f.buildId = str(b, x)
            }
        }
        return f
    }

    private fun thread(b: ByteArray, r: Reader): Thread {
        val t = Thread()
        while (r.more()) {
            val x = r.next()
            when (x.number) {
                1 -> t.id = x.value
                2 -> t.name = str(b, x)
                4 -> if (t.frames.size < MAX_FRAMES) t.frames += frame(b, sub(b, x))
                7 -> t.notes += str(b, x)
            }
        }
        return t
    }

    /** The tombstone as text (what a debuggerd text tombstone's header and crashing-thread backtrace hold), or a line saying why not. */
    internal fun tombstoneText(b: ByteArray, process: String): String = runCatching {
        val r = Reader(b, 0, b.size)
        var pid = 0L; var tid = 0L; var uptime = 0L
        var timestamp = ""; var abort = ""
        val command = ArrayList<String>(); val causes = ArrayList<String>()
        var signal: String? = null
        val threads = ArrayList<Thread>()
        val logs = ArrayList<String>()
        while (r.more()) {
            val x = r.next()
            when (x.number) {
                4 -> timestamp = str(b, x)
                5 -> pid = x.value
                6 -> tid = x.value
                9 -> command += str(b, x)
                10 -> signal = signalText(b, sub(b, x))
                14 -> abort = str(b, x)
                15 -> sub(b, x).let { c -> while (c.more()) { val y = c.next(); if (y.number == 1) causes += str(b, y) } }
                16 -> sub(b, x).let { e -> while (e.more()) { val y = e.next(); if (y.number == 2) threads += thread(b, sub(b, y)) } }
                18 -> sub(b, x).let { lb -> while (lb.more()) { val y = lb.next(); if (y.number == 2) logs += logLine(b, sub(b, y)) } }
                20 -> uptime = x.value
            }
        }
        val crashing = threads.firstOrNull { it.id == tid }
        buildString {
            append("Android's crash record (tombstone) of $process, as Android kept it\n")
            append("pid $pid, crashing thread $tid${crashing?.let { " (${it.name})" } ?: ""}, ")
            append("process up ${uptime} s, at ${timestamp.ifEmpty { "?" }}\n")
            if (command.isNotEmpty()) append("Command line: ${command.joinToString(" ")}\n")
            append("Signal: ${signal ?: "none recorded"}\n")
            if (abort.isNotEmpty()) append("Abort message: $abort\n")
            for (c in causes) append("Cause: $c\n")
            if (crashing != null) {
                append("\nBacktrace of the crashing thread:\n")
                for (n in crashing.notes) append("  note: $n\n")
                crashing.frames.forEachIndexed { i, f ->
                    append("  #%02d pc %016x  %s".format(Locale.US, i, f.relPc, f.file ?: "?"))
                    if (!f.function.isNullOrEmpty()) append(" (${f.function}+${f.offset})")
                    if (!f.buildId.isNullOrEmpty()) append(" (BuildId: ${f.buildId})")
                    append('\n')
                }
            }
            val others = threads.filter { it !== crashing }
            if (others.isNotEmpty()) {
                append("\nOther threads (${others.size}): ")
                append(others.take(60).joinToString(", ") { "${it.id} ${it.name}" })
                append('\n')
            }
            if (logs.isNotEmpty()) {
                append("\nThe process's last log lines (${minOf(logs.size, MAX_LOG_LINES)} of ${logs.size}):\n")
                for (l in logs.takeLast(MAX_LOG_LINES)) append("  ").append(l).append('\n')
            }
        }
    }.getOrElse { "Android's crash record of $process could not be read (${it.message ?: it.javaClass.simpleName}); ${b.size} bytes\n" }

    private fun signalText(b: ByteArray, r: Reader): String {
        var number = 0L; var name = ""; var code = 0L; var codeName = ""; var fault: Long? = null; var hasFault = false
        var senderPid: Long? = null
        while (r.more()) {
            val x = r.next()
            when (x.number) {
                1 -> number = x.value
                2 -> name = str(b, x)
                3 -> code = x.value
                4 -> codeName = str(b, x)
                7 -> senderPid = x.value
                8 -> hasFault = x.value != 0L
                9 -> fault = x.value
            }
        }
        return "$number ($name), code ${code.toInt()} ($codeName)" +
            (if (hasFault && fault != null) ", fault address 0x%x".format(Locale.US, fault) else "") +
            (senderPid?.let { ", sent by pid $it" } ?: "")
    }

    private fun logLine(b: ByteArray, r: Reader): String {
        var time = ""; var pid = 0L; var tid = 0L; var prio = 0L; var tag = ""; var msg = ""
        while (r.more()) {
            val x = r.next()
            when (x.number) {
                1 -> time = str(b, x)
                2 -> pid = x.value
                3 -> tid = x.value
                4 -> prio = x.value
                5 -> tag = str(b, x)
                6 -> msg = str(b, x)
            }
        }
        val level = "??VDIWEF"[prio.toInt().coerceIn(0, 7)]  // android/log.h: 2 VERBOSE .. 7 FATAL
        return "$time $pid $tid $level $tag: ${msg.trimEnd().replace('\n', ' ')}"
    }
}
