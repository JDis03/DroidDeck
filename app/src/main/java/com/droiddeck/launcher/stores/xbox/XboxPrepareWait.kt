package com.droiddeck.launcher.stores.xbox

import java.io.File

/**
 * Waits for the Xbox backend's launch preparation while it is still working, instead of a fixed 90 s (a player log, a player log: Forza
 * Horizon 6, a 160 GB package, was refused 92-93 s after every start; the backend reads a hash entry for every page of the
 * package before it even asks for the license, and its memory grew steadily until the 90 s wait ended).
 *
 * Progress is the backend's own CPU time or bytes read ([XboxProcessTree]). With no progress for [idleLimitMs] (the old 90 s,
 * also when nothing can be read) it fails as before, now saying so; with progress it waits up to [capMs]. [keepAlive] renews the
 * launch lease (it starts with 180 s) and answers false once the launch was cancelled.
 */
internal class XboxPrepareWait(
    private val now: () -> Long,
    private val idleLimitMs: Long = 90_000,
    private val capMs: Long = 600_000,
    private val pollMs: Long = 1_000,
    private val reportEveryMs: Long = 30_000,
) {
    data class Progress(val cpuMs: Long, val readBytes: Long)
    class Stalled(message: String) : IllegalStateException(message)

    /** [poll] waits up to the given ms and returns the result, or null while it is not ready (it throws if preparation failed). */
    fun <T : Any> await(poll: (Long) -> T?, sample: () -> Progress?, keepAlive: () -> Boolean, report: (String) -> Unit): T {
        val start = now()
        var lastProgress = start
        var lastReport = start
        var last: Progress? = sample()
        while (true) {
            poll(pollMs)?.let { return it }
            val t = now()
            val current = sample()
            if (current != null) {
                val before = last
                if (before != null && (current.cpuMs - before.cpuMs >= MIN_CPU_MS || current.readBytes - before.readBytes >= MIN_READ_BYTES))
                    lastProgress = t
                last = current
            }
            check(keepAlive()) { "Xbox launch was cancelled" }
            val elapsed = t - start
            if (t - lastProgress >= idleLimitMs)
                throw Stalled("The Xbox backend made no progress for ${(t - lastProgress) / 1000} s while preparing the game (${text(current ?: last)}, ${elapsed / 1000} s in all)")
            if (elapsed >= capMs)
                throw Stalled("The Xbox backend was still preparing the game after ${elapsed / 1000} s (${text(current ?: last)})")
            if (t - lastReport >= reportEveryMs) {
                lastReport = t
                report("still preparing after ${elapsed / 1000} s: ${if (t - lastProgress < 5_000) "working" else "idle for ${(t - lastProgress) / 1000} s"}, ${text(current ?: last)}")
            }
        }
    }

    companion object {
        /** A blocked backend still ticks a little (timers); progress is at least this much CPU or reading within one poll. */
        const val MIN_CPU_MS = 50L
        const val MIN_READ_BYTES = 1L shl 20

        fun text(progress: Progress?): String = if (progress == null) "its CPU time and reads could not be read"
            else "cpu %.1f s, read %d MB".format(java.util.Locale.ROOT, progress.cpuMs / 1000.0, progress.readBytes shr 20)
    }
}

/** The CPU time and bytes read of a process and all its descendants, from /proc (the app's own processes are readable). */
internal object XboxProcessTree {
    fun sample(root: Int, proc: File = File("/proc"), ticksPerSecond: Long): XboxPrepareWait.Progress? {
        if (root <= 0 || ticksPerSecond <= 0) return null
        val stats = HashMap<Int, Pair<Int, Long>>()
        proc.listFiles()?.forEach { dir ->
            val pid = dir.name.toIntOrNull() ?: return@forEach
            val stat = runCatching { File(dir, "stat").readText() }.getOrNull() ?: return@forEach
            parseStat(stat)?.let { stats[pid] = it }
        }
        if (root !in stats) return null
        val children = stats.entries.groupBy({ it.value.first }, { it.key })
        val tree = ArrayDeque(listOf(root))
        val seen = HashSet<Int>()
        var ticks = 0L
        var read = 0L
        while (tree.isNotEmpty()) {
            val pid = tree.removeFirst()
            if (!seen.add(pid)) continue
            ticks += stats[pid]?.second ?: 0
            read += runCatching { parseRchar(File(proc, "$pid/io").readText()) }.getOrNull() ?: 0
            children[pid]?.let { tree.addAll(it) }
        }
        return XboxPrepareWait.Progress(ticks * 1000 / ticksPerSecond, read)
    }

    /** (ppid, utime + stime ticks) of a /proc/<pid>/stat line; the fields after the name are counted from its last ')'. */
    internal fun parseStat(text: String): Pair<Int, Long>? {
        val fields = text.substringAfterLast(") ", "").trim().split(' ')
        if (fields.size < 13) return null
        val ppid = fields[1].toIntOrNull() ?: return null
        val utime = fields[11].toLongOrNull() ?: return null
        val stime = fields[12].toLongOrNull() ?: return null
        return ppid to utime + stime
    }

    internal fun parseRchar(text: String): Long? =
        text.lineSequence().firstOrNull { it.startsWith("rchar:") }?.substringAfter(':')?.trim()?.toLongOrNull()
}
