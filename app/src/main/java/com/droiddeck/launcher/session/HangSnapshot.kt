package com.droiddeck.launcher.session

import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/**
 * In-game hang snapshot (DIAG-EVERYTHING R4; TR Underworld / RE7 "stuck on loading"): when the game shows no frame for 20 s while it
 * runs, hang-<n>.txt lists every thread of the game's processes (a Windows program's process, wineserver) with Wine's thread name,
 * state, CPU time used over one second and the kernel function it sleeps in, plus memory, temperature and the bridge's calls in flight
 * (malibridge-report.json, per process) so one Send logs tells a busy loop from a wait on the GPU or on another thread. Two looks at
 * /proc a second apart, on the diag thread, only when the frames stopped.
 */
object HangSnapshot {
    data class Thread(val tid: Int, val name: String, val state: String, val ticks: Long, val wchan: String?)
    /** [io]: /proc/<pid>/io's rchar, wchar, read_bytes (from storage), or null when it cannot be read. */
    data class Proc(val pid: Int, val cmdline: String, val rssKb: Long, val threads: List<Thread>, val io: LongArray? = null)

    fun write(dir: File, n: Int, stalledS: Int, proc: File = File("/proc"), uid: Int = android.os.Process.myUid(), sleepMs: Long = 1000,
              extra: String = "", beforeFirstFrame: Boolean = false): File? {
        val pids = gameProcesses(proc, uid)
        val first = threads(proc, pids)
        if (sleepMs > 0) try { java.lang.Thread.sleep(sleepMs) } catch (e: InterruptedException) { return null }
        val second = threads(proc, pids)
        val out = File(dir, "hang-$n.txt")
        return runCatching { out.writeText(render(n, stalledS, first, second, sleepMs, extra, beforeFirstFrame)); out }.getOrNull()
    }

    /** The app's processes that belong to a game: a Windows program (".exe" in its command line) or wineserver. */
    internal fun gameProcesses(proc: File, uid: Int): List<Int> {
        val dirs = proc.listFiles { f -> f.name.all(Char::isDigit) } ?: return emptyList()
        return dirs.mapNotNull { d ->
            val status = runCatching { File(d, "status").readText() }.getOrNull() ?: return@mapNotNull null
            val owner = status.lineSequence().firstOrNull { it.startsWith("Uid:") }?.split(Regex("\\s+"))?.getOrNull(1)?.toIntOrNull()
            if (owner != uid) return@mapNotNull null
            val cmd = cmdline(d)
            if (cmd.contains(".exe", ignoreCase = true) || cmd.substringBefore(' ').endsWith("wineserver")) d.name.toInt() else null
        }.sorted()
    }

    private fun cmdline(d: File): String =
        runCatching { File(d, "cmdline").readBytes() }.getOrNull()?.let { String(it).trimEnd('\u0000').replace('\u0000', ' ') } ?: ""

    internal fun threads(proc: File, pids: List<Int>): Map<Int, Proc> = pids.mapNotNull { pid ->
        val d = File(proc, pid.toString())
        val tasks = File(d, "task").listFiles { f -> f.name.all(Char::isDigit) } ?: return@mapNotNull null
        val rss = runCatching { File(d, "status").readText() }.getOrNull()?.lineSequence()
            ?.firstOrNull { it.startsWith("VmRSS:") }?.split(Regex("\\s+"))?.getOrNull(1)?.toLongOrNull() ?: 0
        val list = tasks.mapNotNull { t ->
            val stat = runCatching { File(t, "stat").readText() }.getOrNull() ?: return@mapNotNull null
            val close = stat.lastIndexOf(')')
            if (close < 0) return@mapNotNull null
            val fields = stat.substring(close + 2).split(' ')
            val ticks = (fields.getOrNull(11)?.toLongOrNull() ?: 0) + (fields.getOrNull(12)?.toLongOrNull() ?: 0)
            val name = runCatching { File(t, "comm").readText().trim() }.getOrNull() ?: stat.substring(stat.indexOf('(') + 1, close)
            val wchan = runCatching { File(t, "wchan").readText().trim() }.getOrNull()?.takeIf { it.isNotEmpty() && it != "0" }
            Thread(t.name.toInt(), name, fields.getOrNull(0) ?: "?", ticks, wchan)
        }.sortedBy { it.tid }
        pid to Proc(pid, cmdline(d).take(300), rss, list, io(d))
    }.toMap()

    private fun io(d: File): LongArray? = runCatching {
        val v = File(d, "io").readLines().associate { l -> l.substringBefore(':').trim() to (l.substringAfter(':').trim().toLongOrNull() ?: -1L) }
        val r = longArrayOf(v["rchar"] ?: -1L, v["wchar"] ?: -1L, v["read_bytes"] ?: -1L)
        r.takeIf { it.all { x -> x >= 0 } }
    }.getOrNull()

    internal fun render(n: Int, stalledS: Int, first: Map<Int, Proc>, second: Map<Int, Proc>, sleepMs: Long, extra: String,
                        beforeFirstFrame: Boolean = false): String {
        val b = StringBuilder()
        val at = SimpleDateFormat("HH:mm:ss", Locale.US).format(Date())
        b.append(if (beforeFirstFrame) "No game frame yet, $stalledS s after the game started (before its first frame; snapshot $n, $at)\n"
            else "No game frame for $stalledS s while the game runs (snapshot $n, $at)\n")
        if (second.isEmpty()) b.append("(no game process could be read in /proc)\n")
        for ((pid, p) in second.toSortedMap()) {
            b.append("\nprocess $pid, ${p.rssKb / 1024} MB resident: ${p.cmdline}\n")
            val io0 = first[pid]?.io
            val io1 = p.io
            if (io0 != null && io1 != null) {
                val kb = { i: Int -> ((io1[i] - io0[i]).coerceAtLeast(0)) / 1024 }
                b.append("  read ${kb(0)} KB (${kb(2)} KB from storage), wrote ${kb(1)} KB in the $sleepMs ms between two looks\n")
            }
            b.append("  tid     state cpu_ms  name  [sleeping in]\n")
            val before = first[pid]?.threads?.associateBy { it.tid }.orEmpty()
            val rows = p.threads.map { t -> t to before[t.tid]?.let { (t.ticks - it.ticks).coerceAtLeast(0) * 10 } }
                .sortedWith(compareByDescending<Pair<Thread, Long?>> { it.second ?: -1L }.thenBy { it.first.tid })
            for ((t, cpu) in rows) {
                b.append(String.format(Locale.US, "  %-7d %-5s %6s  %s%s\n", t.tid, t.state, cpu?.toString() ?: "new", t.name,
                    t.wchan?.let { "  [$it]" } ?: ""))
            }
        }
        b.append("\n(CPU = ms of CPU time in the $sleepMs ms between two looks; 1000 = one core busy)\n")
        if (extra.isNotEmpty()) b.append('\n').append(extra.trimEnd()).append('\n')
        return b.toString()
    }

    /** Memory, temperature and the bridge's calls in flight, for the end of the file. */
    fun extras(dir: File, ctx: android.content.Context?): String {
        val b = StringBuilder()
        runCatching {
            File("/proc/meminfo").readLines().filter { it.startsWith("MemAvailable") || it.startsWith("SwapFree") || it.startsWith("MemTotal") }
                .forEach { b.append(it.replace(Regex("\\s+"), " ")).append('\n') }
        }
        if (ctx != null) runCatching {
            b.append("battery ").append(com.droiddeck.launcher.gpu.BatteryTemperature.text(com.droiddeck.launcher.gpu.BatteryTemperature.readTenths(ctx)))
            if (android.os.Build.VERSION.SDK_INT >= 29) {
                val pm = ctx.getSystemService(android.os.PowerManager::class.java)
                b.append(", thermal status ").append(pm?.currentThermalStatus)
            }
            b.append('\n')
        }
        val report = runCatching { File(dir, "malibridge-report.json").takeIf { it.length() in 1..(4L shl 20) }?.readText() }.getOrNull()
        val stuck = FirstFrameWatchdog.stuckCalls(report)
        b.append("bridge calls in flight: ").append(if (stuck.isEmpty()) "none in the report" else stuck.joinToString("; ") {
            "${it.process} ${it.call} for ${it.seconds} s" + if (it.gpuWait) " (waiting on the GPU)" else ""
        }).append('\n')
        return b.toString()
    }
}
