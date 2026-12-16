package com.droiddeck.launcher.session

import android.content.Context
import android.util.Log
import com.droiddeck.launcher.core.LogRedactor
import com.droiddeck.launcher.core.SessionLogCapture
import com.droiddeck.launcher.runtime.LinuxRuntime
import com.droiddeck.launcher.wayland.WaylandCompositor
import java.io.File
import java.io.Writer
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

object SessionArtifacts {
    private const val TAG = "SessionArtifacts"

    const val COMPLETE_MARKER = ".complete"

    private const val RECOVERY_RUNTIME_CAPTURED_MARKER = ".recovery-runtime-captured"
    private const val RECOVERY_RUNTIME_EXPIRED_MARKER = ".recovery-runtime-expired"

    private val SCRUBBED_MARKER = ".scrubbed-r${LogRedactor.RULES_VERSION}"
    private val OLD_SCRUBBED_MARKER = Regex("""\.scrubbed-(r?\d+)""")

    const val SCRUBBED_TREE_MARKER = ".scrubbed-tree"

    /** The folder's own markers (empty or one line each): Send logs packs these, never another dot-file (a working temp). */
    internal fun isMarker(name: String) = name == COMPLETE_MARKER || name == SCRUBBED_TREE_MARKER ||
        OLD_SCRUBBED_MARKER.matches(name) || name == RECOVERY_RUNTIME_CAPTURED_MARKER || name == RECOVERY_RUNTIME_EXPIRED_MARKER

    private val collectingLock = java.util.concurrent.locks.ReentrantLock()
    private val collectingDone = collectingLock.newCondition()
    private val collecting = HashSet<File>()

    fun collectionStarted(dir: File) {
        collectingLock.lock()
        try { collecting.add(dir) } finally { collectingLock.unlock() }
    }

    private fun collectionDone(dir: File) {
        collectingLock.lock()
        try { collecting.remove(dir); collectingDone.signalAll() } finally { collectingLock.unlock() }
    }

    private fun inFlight(dir: File): Boolean {
        collectingLock.lock()
        try { return dir in collecting } finally { collectingLock.unlock() }
    }

    fun awaitCollections(timeoutMs: Long = 30_000) {
        collectingLock.lock()
        try {
            var left = java.util.concurrent.TimeUnit.MILLISECONDS.toNanos(timeoutMs)
            while (collecting.isNotEmpty() && left > 0) left = collectingDone.awaitNanos(left)
        } finally {
            collectingLock.unlock()
        }
    }

    fun collect(context: Context, dir: File, reason: String, steamArch: String? = null) {
        try {
            collectNow(context, dir, reason, steamArch)
        } finally {
            collectionDone(dir)
        }
    }

    private fun collectNow(context: Context, dir: File, reason: String, steamArch: String?) {
        try {
            val wayland = File(dir, "wayland.log")
            if (!wayland.exists()) {
                WaylandCompositor.currentLogFile()?.takeIf { it.isFile }?.let { src ->
                    src.copyTo(wayland, overwrite = true)
                }
            }
            LogRedactor.learnFromRuntime(LinuxRuntime.rootDir(context))
            val record = Record(dir)
            // a nearly full phone (every later write fails without a word): Steam's log copies, the bulk, are left out
            val free = runCatching { android.os.StatFs(dir.path).let { it.availableBlocksLong * it.blockSizeLong } }.getOrDefault(Long.MAX_VALUE)
            if (free >= LOW_STORAGE) copySteamLogs(context, dir, record, steamArch)
            else runCatching { File(dir, "storage-nearly-full.txt").writeText("Only ${free shr 20} MB free at the session's end: Steam's logs were not copied.\n") }
            copyRpcs3Log(context, dir, record)
            copyStuckPipelines(context, dir)
            VacDiagnostics.collect(context, dir)
            SessionLogCapture.dumpCrashBuffer(File(dir, "crash.log"))
            BlackBox.render(dir)
            com.droiddeck.launcher.core.DeviceReport.appendEnd(context, File(dir, "device.txt"))
            writeExits(context, dir)
            ExitTraces.write(context, dir)  // LOG-AUDIT: a crash's tombstone / an ANR's dump, once, before the scrub pass
            SessionLogCapture.dumpMemoryPressure(File(dir, "memory-pressure.log"))
            val scrubbed = markScrubbed(scrubTree(record))
            SessionEvents.record("session.artifacts_collected", mapOf("reason" to reason), dir)
            if (scrubbed) File(dir, COMPLETE_MARKER).writeText("collected: $reason at ${now()}\n")
        } catch (e: Exception) {
            Log.w(TAG, "collecting session artifacts", e)
        }
    }

    private fun copyStuckPipelines(context: Context, dir: File) {
        try {
            val src = com.droiddeck.launcher.gpu.VkBridgeComponent.stuckPipelines(context)
            if (!src.isFile) return
            if (src.length() > STUCK_PIPELINES_MAX_BYTES) {
                File(dir, "vkbridge-stuck-pipelines.txt").writeText("stuck-pipelines is ${src.length()} bytes; not copied\n")
                return
            }
            src.copyTo(File(dir, "vkbridge-stuck-pipelines.txt"), overwrite = true)
        } catch (e: Exception) {
            Log.w(TAG, "could not copy the bridge's stuck-pipelines list", e)
        }
    }

    private const val STUCK_PIPELINES_MAX_BYTES = 64L * 1024

    @Synchronized
    fun scrubOlder(context: Context) {
        val current = SessionPaths.current()
        val dirs = LinuxRuntime.logDir(context).listFiles { f ->
            // not one collect() is finishing (the session just stopped, SessionPaths.current() is already cleared): both would
            // write the same .<name>.scrub temp at once
            SessionPaths.isSessionFolder(f) && f != current && !File(f, SCRUBBED_MARKER).exists() && !inFlight(f)
        }?.toList() ?: return
        if (dirs.isEmpty()) return
        LogRedactor.learnFromRuntime(LinuxRuntime.rootDir(context))
        var done = 0
        for (dir in dirs) {
            if (SessionState.running) break
            if (scrubAndMark(dir, stopWhenSessionStarts = true)) done++
        }
        val failed = dirs.size - done
        Log.i(TAG, "logs: scrubbed $done folders under r${LogRedactor.RULES_VERSION}" +
            if (failed > 0) ", $failed not fully (again at the next start)" else "")
    }

    fun unmarkMoved(dirs: List<File>) {
        dirs.filter { SessionPaths.isSessionFolder(it) }.forEach { dir ->
            dir.listFiles { f -> OLD_SCRUBBED_MARKER.matches(f.name) || f.name == SCRUBBED_TREE_MARKER }?.forEach { it.delete() }
        }
    }

    private class Scrubbed(val length: Long, val modified: Long)

    private class Record(val dir: File) {
        val files = HashMap<File, Scrubbed>()
        var failed = false
        var deferred = false
    }

    private sealed class ScrubResult {
        class Done(val scrubbed: Scrubbed) : ScrubResult()
        object Failed : ScrubResult()
        object Deferred : ScrubResult()
    }

    private fun scrubFolder(
        dir: File,
        record: Record,
        shouldStop: () -> Boolean,
        beforeReplace: (File) -> Unit,
        listFiles: (File) -> Array<File>?,
    ): Boolean {
        // the black-box ring is the bridge server's, which may still be writing it: never rewritten (it is never sent either)
        val files = listFiles(dir)?.filter { f -> f.isFile && !f.name.startsWith(".") && !f.name.endsWith(".bin") && f !in record.files }
        if (files == null) {
            record.failed = true
            return true
        }
        for (f in files) {
            if (shouldStop()) return false
            if (LogRedactor.isBinary(f)) continue
            when (val result = scrubFile(dir, f, shouldStop, beforeReplace)) {
                is ScrubResult.Done -> record.files[f] = result.scrubbed
                ScrubResult.Failed -> record.failed = true
                ScrubResult.Deferred -> {
                    record.failed = true
                    record.deferred = true
                    return false
                }
            }
        }
        return true
    }
    private fun scrubFile(
        dir: File,
        f: File,
        shouldStop: () -> Boolean,
        beforeReplace: (File) -> Unit,
    ): ScrubResult {
        val tmp = File(dir, ".${f.name}.scrub")
        return try {
            val before = Scrubbed(f.length(), f.lastModified())
            val scrubbed = tmp.bufferedWriter().use { w -> LogRedactor.scrubTo(f, w, shouldStop) }
            if (!scrubbed) {
                tmp.delete()
                return ScrubResult.Deferred
            }
            val scrubbedLength = tmp.length()
            when (sameContents(tmp, f, shouldStop)) {
                null -> {
                    tmp.delete()
                    ScrubResult.Deferred
                }
                true -> {
                    tmp.delete()
                    before.takeIf { f.length() == it.length && f.lastModified() == it.modified }
                        ?.let { ScrubResult.Done(it) } ?: ScrubResult.Failed
                }
                false -> {
                    if (shouldStop()) {
                        tmp.delete()
                        return ScrubResult.Deferred
                    }
                    beforeReplace(f)
                    if (f.length() != before.length || f.lastModified() != before.modified) {
                        tmp.delete()
                        return ScrubResult.Failed
                    }
                    if (!tmp.renameTo(f)) {
                        tmp.delete()
                        return ScrubResult.Failed
                    }
                    Scrubbed(scrubbedLength, f.lastModified()).takeIf { f.length() == it.length }
                        ?.let { ScrubResult.Done(it) } ?: ScrubResult.Failed
                }
            }
        } catch (e: Exception) {
            Log.w(TAG, "could not scrub ${f.name}", e)
            tmp.delete()
            ScrubResult.Failed
        }
    }

    internal fun sameContents(a: File, b: File, shouldStop: () -> Boolean = { false }): Boolean? {
        if (shouldStop()) return null
        if (a.length() != b.length()) return false
        fun readChunk(input: java.io.InputStream, buffer: ByteArray): Int? {
            var count = 0
            while (count < buffer.size) {
                if (shouldStop()) return null
                val read = input.read(buffer, count, buffer.size - count)
                if (shouldStop()) return null
                if (read < 0) break
                if (read == 0) continue
                count += read
            }
            return count
        }
        return a.inputStream().buffered().use { left ->
            b.inputStream().buffered().use { right ->
                val leftBuffer = ByteArray(64 * 1024)
                val rightBuffer = ByteArray(64 * 1024)
                while (true) {
                    val leftCount = readChunk(left, leftBuffer) ?: return null
                    val rightCount = readChunk(right, rightBuffer) ?: return null
                    if (leftCount != rightCount) return false
                    if (leftCount == 0) break
                    if (shouldStop()) return null
                    for (i in 0 until leftCount) if (leftBuffer[i] != rightBuffer[i]) return false
                }
                true
            }
        }
    }

    private fun markScrubbed(record: Record): Boolean {
        val dir = record.dir
        val tree = File(dir, SCRUBBED_TREE_MARKER)
        dir.listFiles { f -> OLD_SCRUBBED_MARKER.matches(f.name) }?.forEach { it.delete() }
        if (record.failed) {
            tree.delete()
            Log.w(TAG, "$dir is not fully scrubbed; it is scrubbed again when shared")
            return false
        }
        return try {
            File(dir, SCRUBBED_MARKER).writeText("scrubbed ${now()}\n")
            val lines = StringBuilder("rules ${LogRedactor.RULES_VERSION}\n")
            record.files.forEach { (f, s) ->
                lines.append(s.length).append('\t').append(s.modified).append('\t')
                    .append(f.relativeTo(dir).invariantSeparatorsPath).append('\n')
            }
            tree.writeText(lines.toString())
            true
        } catch (e: Exception) {
            tree.delete()
            File(dir, SCRUBBED_MARKER).delete()
            false
        }
    }

    fun scrubbedFiles(dir: File): Set<String> {
        val lines = try { File(dir, SCRUBBED_TREE_MARKER).takeIf { it.isFile }?.readLines() } catch (e: Exception) { null }
            ?: return emptySet()
        if (lines.firstOrNull() != "rules ${LogRedactor.RULES_VERSION}") return emptySet()
        return lines.drop(1).mapNotNull { line ->
            val parts = line.split('\t', limit = 3)
            if (parts.size != 3) return@mapNotNull null
            val f = File(dir, parts[2])
            parts[2].takeIf { f.isFile && f.length().toString() == parts[0] && f.lastModified().toString() == parts[1] }
        }.toSet()
    }

    internal fun scrubAndMark(
        dir: File,
        stopWhenSessionStarts: Boolean = false,
        beforeReplace: (File) -> Unit = {},
        listFiles: (File) -> Array<File>? = { it.listFiles() },
        sessionStarted: () -> Boolean = { SessionState.running },
    ): Boolean {
        val shouldStop = { stopWhenSessionStarts && sessionStarted() }
        val record = scrubTree(
            Record(dir),
            listFiles = listFiles,
            beforeReplace = beforeReplace,
            shouldStop = shouldStop,
        )
        if (shouldStop()) {
            record.failed = true
            record.deferred = true
        }
        return markScrubbed(record)
    }

    private fun scrubTree(
        record: Record,
        listFiles: (File) -> Array<File>? = { it.listFiles() },
        beforeReplace: (File) -> Unit = {},
        shouldStop: () -> Boolean = { false },
    ): Record {
        for (dir in record.dir.walkTopDown().filter { it.isDirectory }) {
            if (shouldStop() || !scrubFolder(dir, record, shouldStop, beforeReplace, listFiles)) {
                record.failed = true
                record.deferred = true
                break
            }
        }
        if (shouldStop()) {
            record.failed = true
            record.deferred = true
        }
        return record
    }

    private const val CLIENT_FILE = "steam-client.txt"

    fun recordClient(dir: File, arch: String) {
        runCatching { File(dir, CLIENT_FILE).writeText("$arch\n") }
    }

    internal fun recordedClient(dir: File): String? =
        runCatching { File(dir, CLIENT_FILE).readText().trim() }.getOrNull()?.takeIf { it == "arm64" || it == "x86_64" }

    private const val LOG_MARKS = "steam-log-marks.txt"
    private const val RPCS3_LOG_MARKS = "rpcs3-log-marks.txt"
    private const val RPCS3_LOGS = "root/.cache/rpcs3"
    private const val RPCS3_LOG = "RPCS3.log"
    private const val MAX_STEAM_LOG = 8L * 1024 * 1024
    private const val HEAD = 4096L

    private class Mark(val size: Long, val head: String)
    private class CopyResult(val files: List<File>, val failed: Boolean, val deferred: Boolean)

    fun markSteamLogs(dir: File, logs: File) {
        logs.listFiles { f -> f.isFile }?.let { markLogs(dir, LOG_MARKS, it.toList()) }
    }

    fun markRpcs3Log(dir: File, root: File) {
        markLogs(dir, RPCS3_LOG_MARKS, listOf(File(root, "$RPCS3_LOGS/$RPCS3_LOG")).filter { it.isFile })
    }

    private fun markLogs(dir: File, marks: String, files: List<File>) {
        val lines = files.mapNotNull { f ->
            val size = f.length()
            head(f, size)?.let { "$size\t$it\t${f.name}" }
        }
        runCatching { File(dir, marks).writeText(lines.joinToString("") { "$it\n" }) }
    }

    private fun head(f: File, length: Long): String? = runCatching {
        val buf = ByteArray(minOf(length, HEAD).toInt())
        f.inputStream().use { input ->
            var off = 0
            while (off < buf.size) {
                val n = input.read(buf, off, buf.size - off)
                if (n < 0) return@runCatching null
                off += n
            }
        }
        java.security.MessageDigest.getInstance("SHA-1").digest(buf).joinToString("") { "%02x".format(it) }
    }.getOrNull()

    private fun logMarks(dir: File, marks: String): List<Mark>? = runCatching {
        File(dir, marks).readLines().mapNotNull { line ->
            val parts = line.split('\t', limit = 3)
            parts.getOrNull(0)?.toLongOrNull()?.let { size -> parts.getOrNull(1)?.let { Mark(size, it) } }
        }
    }.getOrNull()

    private fun startOf(src: File, size: Long, marks: List<Mark>): Long {
        val heads = HashMap<Long, String?>()
        return marks.filter { it.size <= size }.sortedByDescending { it.size }
            .firstOrNull { m -> heads.getOrPut(minOf(m.size, HEAD)) { head(src, m.size) } == m.head }?.size ?: 0L
    }

    private fun copySteamLogs(
        context: Context,
        dir: File,
        record: Record,
        steamArch: String? = null,
        stopWhenSessionStarts: Boolean = false,
    ) {
        val logs = File(steamArch?.let { SessionPrefs.steamRoot(context, it) } ?: SessionPrefs.activeSteamRoot(context), "logs")
        if (!logs.isDirectory) return
        val out = File(dir, "steam").apply { mkdirs() }
        addCopied(record, copySessionLogsResult(logs, dir, out) { stopWhenSessionStarts && SessionState.running })
        Log.i(TAG, "collected ${out.listFiles()?.size ?: 0} Steam log(s), scrubbed, into $out")
    }

    private fun copyRpcs3Log(context: Context, dir: File, record: Record, stopWhenSessionStarts: Boolean = false) {
        val out = File(dir, "rpcs3")
        val logs = File(LinuxRuntime.rootDir(context), RPCS3_LOGS)
        val copied = copyRpcs3LogResult(logs, dir, out) { stopWhenSessionStarts && SessionState.running } ?: return
        addCopied(record, copied)
        if (copied.files.isNotEmpty()) Log.i(TAG, "collected RPCS3's log, scrubbed, into $out")
    }

    internal fun copyRpcs3Log(logs: File, dir: File, out: File): List<File> = copyRpcs3LogResult(logs, dir, out) { false }?.files.orEmpty()

    private fun copyRpcs3LogResult(logs: File, dir: File, out: File, shouldStop: () -> Boolean): CopyResult? {
        if (!File(dir, RPCS3_LOG_MARKS).isFile || !File(logs, RPCS3_LOG).isFile) return null
        out.mkdirs()
        val result = copySessionLogsResult(logs, dir, out, marksName = RPCS3_LOG_MARKS, accept = { it.name == RPCS3_LOG }, shouldStop = shouldStop)
        if (result.files.isEmpty()) out.delete()
        return result
    }

    private fun addCopied(record: Record, result: CopyResult) {
        result.files.forEach { dst -> record.files[dst] = Scrubbed(dst.length(), dst.lastModified()) }
        record.failed = record.failed || result.failed
        record.deferred = record.deferred || result.deferred
    }

    internal fun copySessionLogs(
        logs: File,
        dir: File,
        out: File,
        openWriter: (File) -> Writer = { it.bufferedWriter() },
    ): List<File> = copySessionLogsResult(logs, dir, out, openWriter = openWriter) { false }.files

    private fun copySessionLogsResult(
        logs: File,
        dir: File,
        out: File,
        marksName: String = LOG_MARKS,
        accept: (File) -> Boolean = { true },
        openWriter: (File) -> Writer = { it.bufferedWriter() },
        shouldStop: () -> Boolean,
    ): CopyResult {
        val marks = logMarks(dir, marksName)
        val copied = ArrayList<File>()
        var failed = false
        var deferred = false
        val sources = logs.listFiles { f -> f.isFile && accept(f) } ?: return CopyResult(copied, true, false)
        for (src in sources) {
            if (shouldStop()) {
                failed = true
                deferred = true
                break
            }
            val size = src.length()
            val from = marks?.let { startOf(src, size, it) } ?: 0L
            if (marks != null && from == size || size - from >= MAX_STEAM_LOG) continue
            val dst = File(out, src.name)
            val staging = File(out, ".${src.name}.copy")
            try {
                src.inputStream().buffered().use { input ->
                    var left = if (from > 0) from - 1 else 0L
                    while (left > 0) {
                        val skipped = input.skip(left)
                        if (skipped <= 0) break
                        left -= skipped
                    }
                    if (from > 0 && input.read() != '\n'.code) {
                        while (true) {
                            val c = input.read()
                            if (c < 0 || c == '\n'.code) break
                        }
                    }
                    val complete = openWriter(staging).use { w -> scrubSteamLog(input, w, shouldStop) }
                    if (!complete) {
                        staging.delete()
                        failed = true
                        deferred = true
                    }
                }
                if (deferred) break
                Files.move(
                    staging.toPath(),
                    dst.toPath(),
                    StandardCopyOption.ATOMIC_MOVE,
                    StandardCopyOption.REPLACE_EXISTING,
                )
                copied += dst
            } catch (e: Exception) {
                staging.delete()
                Log.w(TAG, "could not scrub ${src.name}", e)
                failed = true
            }
        }
        return CopyResult(copied, failed, deferred)
    }

    private fun scrubSteamLog(
        input: java.io.InputStream,
        out: java.io.Writer,
        shouldStop: () -> Boolean,
    ): Boolean {
        input.reader().use { reader ->
            val chunk = CharArray(8192)
            val line = StringBuilder(4096)
            var oversized = false
            var pendingContent = false
            var pendingCarriageReturn = false

            fun emit() {
                out.write(if (oversized) LogRedactor.OVERSIZED_LINE else LogRedactor.redact(line.toString()))
                out.write("\n")
                line.setLength(0)
                oversized = false
                pendingContent = false
            }

            while (true) {
                if (shouldStop()) return false
                val count = reader.read(chunk)
                if (count < 0) break
                if (shouldStop()) return false
                for (i in 0 until count) {
                    if (shouldStop()) return false
                    val char = chunk[i]
                    if (pendingCarriageReturn) {
                        emit()
                        pendingCarriageReturn = false
                        if (char == '\n') continue
                    }
                    when (char) {
                        '\r' -> pendingCarriageReturn = true
                        '\n' -> emit()
                        else -> {
                            pendingContent = true
                            if (!oversized) {
                                if (line.length < LogRedactor.MAX_LINE_LENGTH) line.append(char)
                                else {
                                    line.setLength(0)
                                    oversized = true
                                }
                            }
                        }
                    }
                }
            }
            if (pendingCarriageReturn || pendingContent) {
                if (shouldStop()) return false
                emit()
            }
        }
        return true
    }

    /**
     * Finishes the folders of sessions whose process died without its teardown. Returns true when
     * the newest of them ended because Android killed the app for memory, so the app can say so
     * (a game "crashing" on a phone with little free RAM is usually this, not a driver fault).
     */
    @Synchronized
    fun finishAbandoned(context: Context, beforeGuestStart: Boolean = false): Boolean {
        val stopWhenSessionStarts = !beforeGuestStart
        val parent = LinuxRuntime.logDir(context)
        val abandoned = parent.listFiles { f ->
            SessionPaths.isSessionFolder(f) && !File(f, COMPLETE_MARKER).exists() && !inFlight(f)
        }?.sortedWith(SessionPaths.chronological) ?: return false
        if (abandoned.isEmpty()) return false
        var killedForMemory = false
        val current = SessionPaths.current()
        val latestPreviousSession = SessionPaths.sessionFolders(context).lastOrNull { it != current }
        LogRedactor.learnFromRuntime(LinuxRuntime.rootDir(context))
        val exits = exitRecords(context)
        for (dir in abandoned) {
            if (stopWhenSessionStarts && SessionState.running) break
            if (dir == current) continue
            if (beforeGuestStart && dir != latestPreviousSession) continue
            val newest = dir == latestPreviousSession
            try {
                val (sessionStart, lastLogWrite) = sessionWindow(dir)
                val recoveryNote = File(dir, "ended-without-teardown.txt")
                val runtimeCaptured = File(dir, RECOVERY_RUNTIME_CAPTURED_MARKER)
                val runtimeExpired = File(dir, RECOVERY_RUNTIME_EXPIRED_MARKER)
                val recoveryPreviouslyAttempted = recoveryNote.exists()
                val recoveryAttempted = recoveryPreviouslyAttempted &&
                    (runtimeCaptured.exists() || runtimeExpired.exists() || !beforeGuestStart)
                if (!recoveryAttempted) {
                    // The session's own last write (sessionWindow): the folder's newest file is last-log-write.txt, written just
                    // now, and a scrub rewrites every file (a player log GTA V: 'last write 13:24:04.3' = this recovery).
                    val lastWrite = lastLogWrite ?: com.droiddeck.launcher.core.BootInfo.lastWrite(dir)
                    recoveryNote.writeText(
                        "This session's process ended without running its own teardown - killed by\n" +
                            "Android, a native crash, or the device going down - so the files below were\n" +
                            "gathered when the app next started, at ${now()}.\n" +
                            "The logs written during the session (session.log, app.log, wayland.log,\n" +
                            "audio.log, device.txt) were on disk already and are as they were left.\n" +
                            (if (newest) "" else "Steam's logs are not included: a later session has overwritten them.\n") +
                            "crash.log holds Android's crash buffer as of the next app start - if this\n" +
                            "session died of a crash, the entry is in there unless the device rebooted.\n" +
                            (if (newest) exitText(exits, lastLogWrite) else "") +
                            restartText(context, dir, lastWrite)
                    )
                    if (newest) SessionLogCapture.dumpAfterDeath(File(dir, "logcat-after.txt"))
                    if (newest) ExitTraces.write(context, dir)  // LOG-AUDIT: the app's own native crash or ANR, if that ended it
                    BlackBox.render(dir)
                } else if (newest && exits.isNotEmpty() && !recoveryNote.readText().contains(EXIT_HEADER)) {
                    // The first pass found no record (Android writes it a little after the process ends); add it once.
                    recoveryNote.appendText("\nAdded at ${now()}, by a later pass:" + exitText(exits, lastLogWrite))
                }
                if (recoveryPreviouslyAttempted && !runtimeCaptured.exists() &&
                    (runtimeExpired.exists() || !beforeGuestStart) &&
                    !recoveryNote.readText().contains("runtime capture did not finish")) {
                    recoveryNote.appendText(
                        "Steam's logs and VAC evidence are not included: runtime capture did not finish " +
                            "before its evidence expired.\n"
                    )
                }
                if (recoveryPreviouslyAttempted && !runtimeCaptured.exists() && !beforeGuestStart) {
                    runtimeExpired.writeText("runtime evidence no longer belongs to this session, at ${now()}\n")
                }
                val record = Record(dir)
                if (newest && !recoveryAttempted) {
                    LowMemoryNotice.record(context, exits)
                    if (LowMemoryNotice.killTime(exits) != null) killedForMemory = true
                }
                if (newest && !recoveryAttempted) {
                    copySteamLogs(
                        context,
                        dir,
                        record,
                        steamArch = recordedClient(dir),
                        stopWhenSessionStarts = stopWhenSessionStarts,
                    )
                    copyRpcs3Log(context, dir, record, stopWhenSessionStarts)
                    // The bridge's list of pipelines its compile watchdog cut off, as it stood when the session died.
                    copyStuckPipelines(context, dir)
                    if (!record.deferred && (!stopWhenSessionStarts || !SessionState.running)) {
                        if (!record.failed && VacDiagnostics.collect(context, dir)) {
                            try {
                                runtimeCaptured.writeText("collected at ${now()}\n")
                            } catch (e: Exception) {
                                record.failed = true
                                if (beforeGuestStart) {
                                    runtimeExpired.writeText("runtime capture marker failed, at ${now()}\n")
                                }
                                Log.w(TAG, "could not mark runtime capture for $dir", e)
                            }
                        } else {
                            record.failed = true
                            if (beforeGuestStart) {
                                runtimeExpired.writeText("runtime capture failed, at ${now()}\n")
                            }
                        }
                    }
                }
                if (record.deferred || stopWhenSessionStarts && SessionState.running) {
                    record.failed = true
                    record.deferred = true
                    markScrubbed(record)
                    break
                }
                val crashLog = File(dir, "crash.log")
                if (!crashLog.exists()) {
                    SessionLogCapture.dumpCrashBuffer(crashLog)
                }
                val memoryLog = File(dir, "memory-pressure.log")
                if (newest && !memoryLog.exists()) {
                    SessionLogCapture.dumpMemoryPressure(memoryLog, context)
                }
                if (stopWhenSessionStarts && SessionState.running) {
                    record.failed = true
                    record.deferred = true
                    markScrubbed(record)
                    break
                }
                SessionEvents.record("session.artifacts_recovered", mapOf("newest" to newest) +
                    if (newest && exits.isNotEmpty()) exitEventFields(exits[0], sessionStart, lastLogWrite) else emptyMap(), dir)
                if (beforeGuestStart) break
                val scrubbed = scrubTree(record) { stopWhenSessionStarts && SessionState.running }
                val marked = markScrubbed(scrubbed)
                if (scrubbed.deferred) break
                if (!marked) continue
                File(dir, COMPLETE_MARKER).writeText("collected: late, at next app start, ${now()}\n")
                Log.i(TAG, "finished the abandoned session folder $dir")
            } catch (e: Exception) {
                Log.w(TAG, "could not finish $dir", e)
            }
        }
        // The notice itself is LowMemoryNotice's (recorded above, shown once by the launcher).
        return killedForMemory
    }

    /* Whether the phone restarted while [dir]'s session ran (its boot.txt against this boot): shown, not inferred (a player log). */
    private fun restartText(context: Context, dir: File, lastWrite: Long?): String {
        val then = com.droiddeck.launcher.core.BootInfo.read(dir) ?: return ""
        val now = runCatching { com.droiddeck.launcher.core.BootInfo.current(context) }.getOrNull() ?: return ""
        return "\n" + (com.droiddeck.launcher.core.BootInfo.restartSentence(then, now, lastWrite)
            ?: com.droiddeck.launcher.core.BootInfo.SAME_BOOT)
    }

    /* Android's exit records of the app's processes that ended while this session ran (LOG-DESIGN G5): the main process is
     * alive at a session's end, so these are its other processes (:xboxlogin and the like) and any earlier one. Written once at
     * the end; an abandoned session's note has them already. Children (the bridge server, proot) have none: SignalLedger and the
     * server log's exit lines cover those. */
    private fun writeExits(context: Context, dir: File) {
        val from = (File(dir, com.droiddeck.launcher.core.BootInfo.FILE).takeIf { it.isFile }?.lastModified()
            ?: dir.listFiles()?.minOfOrNull { it.lastModified() } ?: return) - 5_000
        val all = exitRecords(context, EXITS_AT_END)
        val inSession = exitsBetween(all, from, System.currentTimeMillis())
        runCatching {
            File(dir, "exits.txt").writeText(
                if (inSession.isEmpty()) "Android recorded no exit of the app's processes while this session ran" +
                    (if (all.isEmpty() && android.os.Build.VERSION.SDK_INT < 30) " (Android 11 or later keeps them)" else "") + ".\n"
                else exitText(inSession).trimStart()
            )
        }
    }

    internal fun exitsBetween(exits: List<Exit>, from: Long, to: Long): List<Exit> = exits.filter { it.time in from..to }

    private const val EXITS_AT_END = 16

    /** One of Android's records of how an app process ended (ApplicationExitInfo; sizes in KB). */
    internal class Exit(
        val time: Long, val pid: Int, val process: String, val reason: Int, val status: Int,
        val importance: Int, val pssKb: Long, val rssKb: Long, val description: String?,
    )

    /* Android keeps how the app's last processes ended (API 30+), newest first. A kill by the
     * low-memory killer, from the recents screen or by the vendor's battery manager never reaches
     * the crash buffer, so for those this is the only trace. Read before this start's own process
     * can end, so the newest record is the process the abandoned session ran in. */
    private fun exitRecords(context: Context, count: Int = EXITS_SHOWN): List<Exit> {
        if (android.os.Build.VERSION.SDK_INT < 30) {
            com.droiddeck.launcher.core.Readability.absent("Android's exit records", "Android ${android.os.Build.VERSION.SDK_INT} (needs 11)")
            return emptyList()
        }
        val am = context.getSystemService(android.app.ActivityManager::class.java) ?: return emptyList()
        return runCatching {
            am.getHistoricalProcessExitReasons(null, 0, count).map { e ->
                Exit(e.timestamp, e.pid, e.processName, e.reason, e.status, e.importance, e.pss, e.rss, e.description)
            }
        }.onFailure { Log.w(TAG, "Android's exit records", it) }.getOrDefault(emptyList())
    }

    private const val EXIT_HEADER = "How Android says the app's last processes ended"
    /** A record this much later than the session's last log write is not what ended the session. */
    private const val EXIT_AFTER_SLACK_MS = 30_000L
    private const val LAST_WRITE_FILE = "last-log-write.txt"
    private const val AFTER_SESSION_NOTE = "after the session (not its end)"
    private val NOT_SESSION_WRITES = setOf(
        "ended-without-teardown.txt", "crash.log", COMPLETE_MARKER, RECOVERY_RUNTIME_CAPTURED_MARKER,
        RECOVERY_RUNTIME_EXPIRED_MARKER, "vkbridge-stuck-pipelines.txt", LAST_WRITE_FILE, "events.jsonl",
    )

    /** When the session folder's logs started and last had a line written (epoch ms; null = unknown).
     *  Fixed on the first recovery pass: later passes add files of their own, which are not the session. */
    internal fun sessionWindow(dir: File): Pair<Long?, Long?> {
        val events = runCatching {
            File(dir, "events.jsonl").readLines().mapNotNull { runCatching { org.json.JSONObject(it) }.getOrNull() }
        }.getOrDefault(emptyList())
        val start = events.firstOrNull()?.optLong("t")?.takeIf { it > 0 }
        val saved = runCatching { File(dir, LAST_WRITE_FILE).readLines().firstOrNull()?.trim()?.toLongOrNull() }.getOrNull()
        if (saved != null) return start to saved
        val eventsLast = events.filter { it.optString("event") != "session.artifacts_recovered" }
            .maxOfOrNull { it.optLong("t") }?.takeIf { it > 0 }
        val filesLast = dir.listFiles { f -> f.isFile && f.name !in NOT_SESSION_WRITES }?.maxOfOrNull { it.lastModified() }
        val last = listOfNotNull(eventsLast, filesLast).maxOrNull()
        if (last != null) {
            runCatching { File(dir, LAST_WRITE_FILE).writeText("$last\n(${isoTime(last)}) the last time the session's own logs were written, before recovery\n") }
        }
        return start to last
    }

    internal fun isoTime(ms: Long): String =
        SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ss.SSS'Z'", Locale.US).apply { timeZone = java.util.TimeZone.getTimeZone("UTC") }.format(Date(ms))

    /** before_session / at_session_end / after_session: where Android's record sits against the session's logs. */
    internal fun exitRelation(time: Long, sessionStartMs: Long?, lastLogWriteMs: Long?): String = when {
        sessionStartMs != null && time < sessionStartMs -> "before_session"
        lastLogWriteMs != null && time > lastLogWriteMs + EXIT_AFTER_SLACK_MS -> "after_session"
        else -> "at_session_end"
    }

    internal fun exitEventFields(e: Exit, sessionStartMs: Long?, lastLogWriteMs: Long?): Map<String, Any?> {
        val relation = exitRelation(e.time, sessionStartMs, lastLogWriteMs)
        return mapOf(
            "android_exit" to exitReason(e.reason),
            "android_exit_time" to isoTime(e.time),
            "android_exit_pid" to e.pid,
            "android_exit_process" to e.process,
            "android_exit_relation" to relation,
        ) + if (relation == "after_session") mapOf("android_exit_note" to AFTER_SESSION_NOTE) else emptyMap()
    }

    internal fun exitText(exits: List<Exit>, lastLogWriteMs: Long? = null): String {
        if (exits.isEmpty()) return ""
        val f = SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.US)
        return "\n$EXIT_HEADER (newest first):\n" + exits.joinToString("") { e ->
            /* The exit() argument for a process that exited itself, the signal for every other one. */
            val status = when {
                e.reason == android.app.ApplicationExitInfo.REASON_EXIT_SELF -> ", exit status ${e.status}"
                e.status != 0 -> ", signal ${e.status}"
                else -> ""
            }
            val name = e.process.takeIf { it.contains(':') }?.let { " (${it.substringAfter(':')})" } ?: ""
            "  ${f.format(Date(e.time))} pid ${e.pid}$name: ${exitReason(e.reason)}$status, " +
                "${importance(e.importance)}, pss ${e.pssKb / 1024} MB, rss ${e.rssKb / 1024} MB" +
                (e.description?.takeIf { it.isNotBlank() }?.let { " - ${LogRedactor.redact(it.trim())}" } ?: "") +
                (if (exitRelation(e.time, null, lastLogWriteMs) == "after_session") " [$AFTER_SESSION_NOTE]" else "") + "\n"
        }
    }

    /* ApplicationExitInfo.REASON_MEMORY_LIMITER: Android 17's app memory limiter (newer than our compileSdk). */
    internal const val REASON_MEMORY_LIMITER = 17

    /** Android ended the app for memory: its low-memory killer, or Android 17's app memory limiter, which reports reason 17 or
     *  OTHER with the limiter named in the description (a player log, Pixel 9: 'OTHER [KILL PID] MemoryLimiter:AnonSwap').
     *  Upstream DroidDeck #3218 had the idea. */
    internal fun memoryKill(reason: Int, description: String?): Boolean =
        reason == android.app.ApplicationExitInfo.REASON_LOW_MEMORY || reason == REASON_MEMORY_LIMITER ||
            reason == android.app.ApplicationExitInfo.REASON_OTHER && description?.contains("MemoryLimiter") == true

    internal fun exitReason(reason: Int): String = when (reason) {
        android.app.ApplicationExitInfo.REASON_EXIT_SELF -> "exited itself"
        android.app.ApplicationExitInfo.REASON_SIGNALED -> "killed by a signal"
        android.app.ApplicationExitInfo.REASON_LOW_MEMORY -> "low memory (Android's low-memory killer)"
        android.app.ApplicationExitInfo.REASON_CRASH -> "app crash"
        android.app.ApplicationExitInfo.REASON_CRASH_NATIVE -> "native crash"
        android.app.ApplicationExitInfo.REASON_ANR -> "not responding"
        android.app.ApplicationExitInfo.REASON_INITIALIZATION_FAILURE -> "failed to start"
        android.app.ApplicationExitInfo.REASON_PERMISSION_CHANGE -> "a permission changed"
        android.app.ApplicationExitInfo.REASON_EXCESSIVE_RESOURCE_USAGE -> "too much CPU or other resources"
        android.app.ApplicationExitInfo.REASON_USER_REQUESTED -> "stopped by the user (force stop or swiped away)"
        android.app.ApplicationExitInfo.REASON_USER_STOPPED -> "the user's profile stopped"
        android.app.ApplicationExitInfo.REASON_DEPENDENCY_DIED -> "a process it depended on died"
        android.app.ApplicationExitInfo.REASON_OTHER -> "killed by the system (other)"
        android.app.ApplicationExitInfo.REASON_FREEZER -> "killed while frozen"
        android.app.ApplicationExitInfo.REASON_PACKAGE_STATE_CHANGE -> "the app was disabled or changed"
        android.app.ApplicationExitInfo.REASON_PACKAGE_UPDATED -> "the app was updated"
        REASON_MEMORY_LIMITER -> "over the app memory limit (Android's memory limiter)"
        else -> "reason $reason"
    }

    /* How much Android valued the process when it ended: a cached or background one goes first. */
    private fun importance(importance: Int): String = when {
        importance <= android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND -> "in the foreground"
        importance <= android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND_SERVICE -> "foreground service"
        importance <= android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_VISIBLE -> "visible"
        importance <= android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_PERCEPTIBLE -> "perceptible"
        importance <= android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_SERVICE -> "background service"
        importance <= android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_TOP_SLEEPING -> "on top, screen off"
        importance <= android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_CACHED -> "in the background (cached)"
        else -> "gone (importance $importance)"
    }

    private const val EXITS_SHOWN = 3

    /**
     * Which session folders stay (LOG-DESIGN G7 with LOG-REVIEW P4): the current one, any being packed for Send logs, the
     * newest KEEP_SESSIONS, and those written since the last successful Send (48 h, at most SINCE_SENT_MAX) so the next Send
     * still has them. Folders kept past the newest KEEP_SESSIONS lose their steam/ copies (deleted, never rewritten: the bulk
     * of a folder). Over the storage cap the oldest go first, but never the floor: the current one, the ones being sent and
     * the newest FLOOR_SESSIONS, whatever the cap says.
     */
    @Synchronized
    fun prune(context: Context) = prune(context, storageCap(context))

    @Synchronized
    internal fun prune(context: Context, cap: Long, now: Long = System.currentTimeMillis()) {
        val current = SessionPaths.current()
        val held = sendHeld()
        val finished = SessionPaths.sessionFolders(context).filter { it != current && File(it, COMPLETE_MARKER).exists() }
        val newest = finished.takeLast(SessionPaths.KEEP_SESSIONS).toSet()
        val sent = LogSent.at(context)
        val sinceSent = if (sent == null) emptySet() else finished.filter { dir ->
            val last = com.droiddeck.launcher.core.BootInfo.lastWrite(dir) ?: 0L
            last > sent && last > now - SINCE_SENT_MS
        }.takeLast(SINCE_SENT_MAX).toSet()
        val keep = finished.filter { it in newest || it in sinceSent || it.canonicalPath in held }
        val old = finished - keep.toSet()
        old.forEach { com.droiddeck.launcher.core.FileUtils.delete(it) }
        if (old.isNotEmpty()) Log.i(TAG, "deleted ${old.size} session folder(s) past the newest ${SessionPaths.KEEP_SESSIONS}")
        // compacted: kept for Send logs, without the Steam log copies (the zip of an earlier session takes its exit-diag) but Steam's
        // controller log of that run (small; why Steam took a game's virtual pad away: a player's three compact KOTOR 1
        // sessions whose reason was in no file)
        keep.filter { it !in newest && it.canonicalPath !in held }.forEach { dir ->
            val steam = File(dir, "steam")
            steam.listFiles()?.filter { "steam/" + it.name != SessionLogShare.STEAM_CONTROLLER_LOG }?.forEach { com.droiddeck.launcher.core.FileUtils.delete(it) }
            if (steam.list()?.isEmpty() == true) steam.delete()
        }
        val floor = finished.takeLast(FLOOR_SESSIONS).toSet()
        var total = SessionPaths.sessionFolders(context).sumOf { size(it) }
        if (total <= cap) return
        var dropped = 0
        for (dir in keep) {
            if (total <= cap) break
            if (dir in floor || dir.canonicalPath in held) continue
            total -= size(dir)
            com.droiddeck.launcher.core.FileUtils.delete(dir)
            dropped++
        }
        if (dropped > 0) Log.i(TAG, "deleted $dropped more session folder(s): logs over ${cap shr 20} MB")
    }

    private fun size(dir: File): Long = dir.walkTopDown().filter { it.isFile }.sumOf { it.length() }

    /** Logs may take 400 MB, or a tenth of the free storage when that is less; the floor is kept even past it. */
    internal fun storageCap(context: Context): Long {
        val free = runCatching { android.os.StatFs(LinuxRuntime.logDir(context).path).let { it.availableBlocksLong * it.blockSizeLong } }
            .getOrDefault(Long.MAX_VALUE)
        return minOf(STORAGE_CAP, free / 10)
    }

    private val held = HashMap<String, Int>()

    /** Folders Send logs is packing: prune leaves them, whatever their age, until [releaseForSend]. */
    fun holdForSend(dirs: Collection<File>) = synchronized(held) { dirs.forEach { d -> held.merge(d.canonicalPath, 1, Int::plus) } }

    fun releaseForSend(dirs: Collection<File>) = synchronized(held) {
        dirs.forEach { d -> val k = d.canonicalPath; val n = (held[k] ?: 0) - 1; if (n > 0) held[k] = n else held.remove(k) }
    }

    private fun sendHeld(): Set<String> = synchronized(held) { held.keys.toSet() }

    private const val LOW_STORAGE = 300L shl 20
    private const val SINCE_SENT_MAX = 10
    private const val SINCE_SENT_MS = 48L * 60 * 60 * 1000
    private const val FLOOR_SESSIONS = 2
    private const val STORAGE_CAP = 400L shl 20

    /* Also at each session's end, not only at app start: a day of sessions without the app being
     * closed (Android keeps it alive) went well past the newest KEEP_SESSIONS, 40 MB or so each. */
    fun pruneQuietly(context: Context) {
        try {
            prune(context)
        } catch (e: Exception) {
            Log.w(TAG, "pruning session folders", e)
        }
    }

    @Synchronized
    fun clearAll(context: Context): Int {
        val current = SessionPaths.current()
        val gone = SessionPaths.sessionFolders(context).filter { it != current }
        gone.forEach { com.droiddeck.launcher.core.FileUtils.delete(it) }
        com.droiddeck.launcher.core.FileUtils.delete(File(LinuxRuntime.logDir(context), SessionPaths.TOOLS_DIR))
        Log.i(TAG, "cleared ${gone.size} session folder(s)")
        return gone.size
    }

    private fun bootedAt(): Long = System.currentTimeMillis() - android.os.SystemClock.elapsedRealtime()

    internal fun restartNote(sessionStartedAt: Long, bootedAt: Long): String? {
        if (sessionStartedAt <= 0L) return null
        val stamp = SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.US)
        return if (bootedAt > sessionStartedAt + BOOT_CLOCK_SLACK_MS) {
            "The device itself probably restarted after this session began (estimated boot ${stamp.format(Date(bootedAt))}, from the clock and uptime, so a clock change can fake it):\n" +
                "if so, the whole system went down and crash.log is the new boot's buffer and says nothing about the session.\n"
        } else {
            "The device does not appear to have restarted since this session began (estimated boot ${stamp.format(Date(bootedAt))}, from the clock and uptime):\n" +
                "only this app's processes ended, so crash.log and the exit records cover the end.\n"
        }
    }

    private const val BOOT_CLOCK_SLACK_MS = 60_000L

    private fun now(): String = SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.US).format(Date())
}
