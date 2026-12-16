package com.droiddeck.launcher.session

import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/**
 * What every process of the session was doing when the loading screen's first-frame watchdog called a stage stalled
 * (LOG-DESIGN G13; player-log triage "wait longer, send again"): one `stall-<stage>.txt` per stage, written once, on the
 * watchdog's own thread. For each process of the app's UID: name, state, CPU time used over one second, threads, resident
 * memory and the kernel function it sleeps in (wchan) when the ROM shows it. So one Send logs tells a Steam web helper
 * burning CPU on slow cores from one blocked in the kernel, without asking the player to wait and send again.
 * Two passes over /proc a second apart, only when a stage stalls; nothing while frames flow.
 */
object StallSnapshot {
    data class Proc(
        val pid: Int, val name: String, val state: String, val cpuTicks: Long, val threads: Int, val rssKb: Long, val wchan: String?,
    )

    fun write(
        dir: File, stage: String, afterS: Int, compositor: String,
        proc: File = File("/proc"), uid: Int = android.os.Process.myUid(), sleepMs: Long = 1000, between: () -> Unit = {},
    ): File? {
        val out = File(dir, "stall-${stage.replace(Regex("[^a-z0-9_-]"), "_")}.txt")
        if (out.exists()) return null
        val first = read(proc, uid)
        between()
        if (sleepMs > 0) try { Thread.sleep(sleepMs) } catch (e: InterruptedException) { return null }
        val second = read(proc, uid)
        val text = render(stage, afterS, compositor, first, second, sleepMs)
        return runCatching { out.writeText(text); out }.getOrNull()
    }

    internal fun read(proc: File, uid: Int): Map<Int, Proc> {
        val dirs = proc.listFiles { f -> f.name.all(Char::isDigit) } ?: return emptyMap()
        val found = HashMap<Int, Proc>()
        for (d in dirs) {
            val status = runCatching { File(d, "status").readText() }.getOrNull() ?: continue
            val owner = status.lineSequence().firstOrNull { it.startsWith("Uid:") }?.split(Regex("\\s+"))?.getOrNull(1)?.toIntOrNull()
            if (owner != uid) continue
            val stat = runCatching { File(d, "stat").readText() }.getOrNull() ?: continue
            val close = stat.lastIndexOf(')')
            if (close < 0) continue
            val name = stat.substring(stat.indexOf('(') + 1, close)
            val fields = stat.substring(close + 2).split(' ')
            // after "(comm) ": state(0) ... utime(11) stime(12) ... num_threads(17)
            val ticks = (fields.getOrNull(11)?.toLongOrNull() ?: 0) + (fields.getOrNull(12)?.toLongOrNull() ?: 0)
            val threads = fields.getOrNull(17)?.toIntOrNull() ?: 0
            val rss = status.lineSequence().firstOrNull { it.startsWith("VmRSS:") }?.split(Regex("\\s+"))?.getOrNull(1)?.toLongOrNull() ?: 0
            val wchan = runCatching { File(d, "wchan").readText().trim() }.getOrNull()?.takeIf { it.isNotEmpty() && it != "0" }
            val pid = d.name.toInt()
            found[pid] = Proc(pid, name, fields.getOrNull(0) ?: "?", ticks, threads, rss, wchan)
        }
        return found
    }

    internal fun render(stage: String, afterS: Int, compositor: String, first: Map<Int, Proc>, second: Map<Int, Proc>, sleepMs: Long): String {
        val b = StringBuilder()
        b.append("Stage stalled: $stage, ${afterS}s after Steam was started (${SimpleDateFormat("HH:mm:ss", Locale.US).format(Date())})\n")
        b.append("Compositor counters (gamescope, gpu frames, refused, cpu copies, on screen): ${compositor.ifEmpty { "none" }}\n")
        b.append("Processes of the app (CPU = ms of CPU time used in the ${sleepMs} ms between two looks; 1000 = one core busy):\n")
        b.append("  pid     state cpu_ms threads rss_mb  name  [sleeping in]\n")
        val rows = second.values.map { p -> p to first[p.pid]?.let { (p.cpuTicks - it.cpuTicks).coerceAtLeast(0) * 10 } }
            .sortedByDescending { it.second ?: -1 }
        for ((p, cpu) in rows) {
            b.append(String.format(Locale.US, "  %-7d %-5s %6s %7d %6d  %s%s\n", p.pid, p.state, cpu?.toString() ?: "new", p.threads,
                p.rssKb / 1024, p.name, p.wchan?.let { "  [$it]" } ?: ""))
        }
        val gone = first.keys - second.keys
        if (gone.isNotEmpty()) b.append("Ended between the two looks: ${gone.sorted().joinToString { "${first[it]!!.name} ($it)" }}\n")
        if (second.isEmpty()) b.append("(no process of the app could be read in /proc)\n")
        return b.toString()
    }
}
