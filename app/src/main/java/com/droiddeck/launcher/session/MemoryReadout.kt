package com.droiddeck.launcher.session

import android.content.Context
import android.os.Handler
import android.os.Looper
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import com.droiddeck.launcher.R
import java.io.File
import java.util.Locale

internal object MemoryReadout {
    data class Device(val totalKb: Long, val availableKb: Long, val swapTotalKb: Long, val swapFreeKb: Long) {
        val usedKb get() = (totalKb - availableKb).coerceAtLeast(0)
        val swapUsedKb get() = (swapTotalKb - swapFreeKb).coerceAtLeast(0)
    }

    data class Split(val gameKb: Long, val droiddeckKb: Long, val gpuKb: Long?, val programs: Map<String, Program> = emptyMap())

    /** One kind of program in the app's tree: resident anonymous, resident shared and swapped memory, and how many processes. */
    data class Program(val anonKb: Long = 0, val shmemKb: Long = 0, val swapKb: Long = 0, val count: Int = 0) {
        operator fun plus(o: Program) = Program(anonKb + o.anonKb, shmemKb + o.shmemKb, swapKb + o.swapKb, count + o.count)
    }

    /** The kinds the log line names, in its order. Shared memory is counted in every process that maps it, so a kind's shmem can
     *  be the same pages as another's (Steam's processes share segments); anon and swap are each process's own. */
    val PROGRAM_ORDER = listOf("game", "steam", "webhelper", "gamescope", "Xwayland", "server", "precache", "other")

    fun programKind(name: String, isGame: Boolean): String = when {
        isGame -> "game"
        name == "steamwebhelper" -> "webhelper"
        name == "steam" -> "steam"
        name.startsWith("gamescope") -> "gamescope"
        name == "Xwayland" -> "Xwayland"
        name.startsWith("vkbridge") -> "server"
        name.startsWith("fossilize") -> "precache"
        else -> "other"
    }

    fun program(status: String): Program {
        fun field(n: String) = Regex("""(?m)^$n:\s+(\d+) kB""").find(status)?.groupValues?.get(1)?.toLongOrNull() ?: 0
        return Program(field("RssAnon"), field("RssShmem"), field("VmSwap"), 1)
    }

    fun statusName(status: String): String = Regex("""(?m)^Name:\s*(.*)$""").find(status)?.groupValues?.get(1)?.trim() ?: ""

    fun parseMeminfo(text: String): Device? {
        fun field(name: String) = Regex("""(?m)^$name:\s+(\d+) kB""").find(text)?.groupValues?.get(1)?.toLongOrNull()
        val total = field("MemTotal") ?: return null
        val available = field("MemAvailable") ?: return null
        return Device(total, available, field("SwapTotal") ?: 0, field("SwapFree") ?: 0)
    }

    fun residentKb(status: String): Long {
        fun field(name: String) = Regex("""(?m)^$name:\s+(\d+) kB""").find(status)?.groupValues?.get(1)?.toLongOrNull() ?: 0
        return field("RssAnon") + field("RssShmem")
    }

    fun inWinePrefix(environ: ByteArray): Boolean {
        var start = 0
        val key = "WINEPREFIX=".toByteArray()
        for (i in 0..environ.size) {
            if (i == environ.size || environ[i] == 0.toByte()) {
                if (i - start >= key.size && (key.indices).all { environ[start + it] == key[it] }) return true
                start = i + 1
            }
        }
        return false
    }

    /** The bridge server's own GPU-memory counter, written next to its socket (server_memory.c memlive_write, files/vkbridge/mem-live). */
    data class Live(val liveKb: Long, val t: Double)

    /** 'live_kb=<n> dmaheap_kb=<n> export_kb=<n> t=<CLOCK_MONOTONIC s>'; null for anything else. */
    fun parseLive(text: String): Live? {
        var live: Long? = null
        var t: Double? = null
        for (part in text.trim().split(' ')) {
            val eq = part.indexOf('=')
            if (eq < 0) continue
            when (part.substring(0, eq)) {
                "live_kb" -> live = part.substring(eq + 1).toLongOrNull()
                "t" -> t = part.substring(eq + 1).toDoubleOrNull()
            }
        }
        return if (live != null && t != null) Live(live, t) else null
    }

    /** Older than this the server is gone or stuck: '?' rather than a stale number. */
    const val LIVE_FRESH_SECONDS = 30.0

    /**
     * Mali/Tensor/Xclipse: the GPU driver's pages are not in smaps Rss (a G720 tablet's /dev/mali0 mappings have Rss 0, 4968 kB for every
     * GPU-named mapping against GBs held) and not in RssAnon/RssShmem, so they sat in 'android'. The server's own live counter
     * (the 'live' figure of its mem: line) is exact and works in-app and as its own process.
     */
    fun liveGpuKb(file: File?, nowSec: Double): Long? {
        file ?: return null
        val live = runCatching { parseLive(file.readText()) }.getOrNull() ?: return null
        return if (nowSec - live.t in -1.0..LIVE_FRESH_SECONDS) live.liveKb else null
    }

    fun androidKb(device: Device, split: Split): Long =
        (device.usedKb - split.gameKb - split.droiddeckKb - (split.gpuKb ?: 0)).coerceAtLeast(0)

    fun gb(kb: Long): String = String.format(Locale.US, "%.1f", kb / (1024.0 * 1024.0))

    fun availableMb(): Long? = runCatching { parseMeminfo(File("/proc/meminfo").readText())?.availableKb?.div(1024) }.getOrNull()

    fun device(): Device? = runCatching { parseMeminfo(File("/proc/meminfo").readText()) }.getOrNull()

    fun split(
        root: Int = android.os.Process.myPid(),
        proc: File = File("/proc"),
        liveFile: File? = null,
        nowSec: Double = System.nanoTime() / 1e9, // CLOCK_MONOTONIC, the server's clock for t=
    ): Split {
        val parents = HashMap<Int, Int>()
        proc.listFiles()?.forEach { entry ->
            val pid = entry.name.toIntOrNull() ?: return@forEach
            parentOf(proc, pid)?.let { parents[pid] = it }
        }
        val children = parents.entries.groupBy({ it.value }, { it.key })
        var game = 0L
        var droiddeck = 0L
        val programs = HashMap<String, Program>()
        // (pid, underGame): a Steam game's launcher (reaper SteamLaunch / waitforexitandrun) and everything below it is the
        // game, also a native Linux game run through FEX that has no WINEPREFIX. A Wine process outside it counts by its prefix.
        val queue = ArrayDeque<Pair<Int, Boolean>>().apply { add(root to false) }
        val seen = HashSet<Int>()
        while (queue.isNotEmpty()) {
            val (pid, underGame) = queue.removeFirst()
            if (!seen.add(pid)) continue
            val status = runCatching { File(proc, "$pid/status").readText() }.getOrNull()
            var isGame = underGame
            if (pid != root) {
                if (!isGame) isGame = runCatching { SteamGameProcess.matches(File(proc, "$pid/cmdline").readBytes()) }.getOrDefault(false)
                if (!isGame) isGame = runCatching { inWinePrefix(File(proc, "$pid/environ").readBytes()) }.getOrDefault(false)
            }
            if (status != null) {
                val kb = residentKb(status)
                if (isGame) game += kb else droiddeck += kb
                if (pid != root) {
                    val kind = programKind(statusName(status), isGame)
                    programs[kind] = (programs[kind] ?: Program()) + program(status)
                }
            }
            children[pid]?.forEach { queue.add(it to isGame) }
        }
        // Adreno: the kgsl counter; otherwise the server's live counter file (null when missing or stale)
        return Split(game, droiddeck, gpuKb() ?: liveGpuKb(liveFile, nowSec), programs)
    }

    private fun parentOf(proc: File, pid: Int): Int? {
        val stat = runCatching { File(proc, "$pid/stat").readText() }.getOrNull() ?: return null
        val close = stat.lastIndexOf(')')
        if (close < 0 || close + 2 >= stat.length) return null
        return stat.substring(close + 2).split(' ').getOrNull(1)?.toIntOrNull()
    }

    private fun gpuKb(): Long? = runCatching {
        File("/sys/class/kgsl/kgsl/page_alloc").readText().trim().split(Regex("\\s+"))[0].toLong() / 1024
    }.getOrNull()
}

/**
 * Memory pressure and refaults (low-memory family): Android's low-memory killer acts on PSI and on thrashing (refaults), and
 * its own reason line is not readable by an app, so the Memory line carries both. Unreadable on a phone = '?' (SELinux).
 */
object MemoryPressure {
    internal fun parsePsi(text: String): Pair<Double, Double>? {
        fun avg10(kind: String) = Regex("(?m)^$kind avg10=([0-9.]+)").find(text)?.groupValues?.get(1)?.toDoubleOrNull()
        val some = avg10("some") ?: return null
        return some to (avg10("full") ?: return null)
    }

    internal fun parseRefaults(vmstat: String): Long? {
        var total = 0L
        var seen = false
        for (line in vmstat.lineSequence()) {
            val parts = line.trim().split(' ')
            if (parts.size == 2 && (parts[0] == "workingset_refault" || parts[0] == "workingset_refault_anon" || parts[0] == "workingset_refault_file")) {
                total += parts[1].toLongOrNull() ?: continue
                seen = true
            }
        }
        return if (seen) total else null
    }

    internal fun part(psi: Pair<Double, Double>?, refaultDelta: Long?, periodMs: Long): String =
        " | psi " + (psi?.let { String.format(java.util.Locale.US, "some %.1f full %.1f", it.first, it.second) } ?: "?") +
            ", refault " + (refaultDelta?.let { "${it * 1000 / periodMs.coerceAtLeast(1)}/s" } ?: "?")

    private var lastRefaults: Long? = null
    private var lastAt = 0L

    /** One call per Memory line: reads /proc/pressure/memory and /proc/vmstat (a few hundred bytes each). */
    fun sample(): String {
        val psi = runCatching { parsePsi(java.io.File("/proc/pressure/memory").readText()) }.getOrNull()
        val now = android.os.SystemClock.elapsedRealtime()
        val refaults = runCatching { parseRefaults(java.io.File("/proc/vmstat").readText()) }.getOrNull()
        val previous = lastRefaults
        val delta = if (refaults != null && previous != null && refaults >= previous) refaults - previous else null
        val period = now - lastAt
        lastRefaults = refaults
        lastAt = now
        return part(psi, delta, period)
    }
}

object MemoryLog {
    private const val TAG = "Memory"
    private const val PERIOD_MS = 10_000L
    @Volatile private var thread: Thread? = null

    internal fun line(device: MemoryReadout.Device, split: MemoryReadout.Split): String =
        "used ${device.usedKb / 1024}/${device.totalKb / 1024} MB, available ${device.availableKb / 1024} MB, " +
            "swap ${device.swapUsedKb / 1024}/${device.swapTotalKb / 1024} MB | game ${split.gameKb / 1024}, " +
            "droiddeck ${split.droiddeckKb / 1024}, android ${MemoryReadout.androidKb(device, split) / 1024}, " +
            "gpu ${split.gpuKb?.div(1024) ?: "?"} MB"

    /** Per kind of program (MemoryReadout.PROGRAM_ORDER), MB anon/shmem/swap and the process count; kinds with no process left out. */
    internal fun programsLine(split: MemoryReadout.Split): String =
        "programs (MB anon/shmem/swap, processes): " + MemoryReadout.PROGRAM_ORDER.mapNotNull { k ->
            split.programs[k]?.takeIf { it.count > 0 }?.let { p -> "$k ${p.anonKb / 1024}/${p.shmemKb / 1024}/${p.swapKb / 1024} (${p.count})" }
        }.joinToString(", ")

    @Synchronized
    fun start(vkbridgeDir: File? = null) {
        if (thread != null) return
        thread = Thread({
            while (!Thread.currentThread().isInterrupted) {
                runCatching {
                    MemoryReadout.device()?.let {
                        val split = MemoryReadout.split(liveFile = vkbridgeDir?.let { File(it, "mem-live") })
                        android.util.Log.i(TAG, line(it, split) + MemoryPressure.sample())
                        if (split.programs.isNotEmpty()) android.util.Log.i(TAG, programsLine(split))
                    }
                }
                try { Thread.sleep(PERIOD_MS) } catch (e: InterruptedException) { break }
            }
        }, "memory-log").apply { isDaemon = true; start() }
    }

    @Synchronized
    fun stop() {
        thread?.interrupt()
        thread = null
    }
}

class MemoryHud(context: Context) {
    var text by mutableStateOf("")
        private set

    private val context = context.applicationContext
    private val handler = Handler(Looper.getMainLooper())
    @Volatile private var running = false
    @Volatile private var generation = 0
    private var thread: Thread? = null

    fun refresh() {
        if (SessionPrefs.memoryHud(context) == SessionPrefs.MEMORY_HUD_OFF) stop() else start()
    }

    fun start() {
        if (running || SessionPrefs.memoryHud(context) == SessionPrefs.MEMORY_HUD_OFF) return
        running = true
        val token = ++generation
        thread = Thread({
            while (running && generation == token) {
                val line = runCatching { sample() }.getOrDefault("")
                handler.post { if (running && generation == token) text = line }
                try { Thread.sleep(PERIOD_MS) } catch (e: InterruptedException) { break }
            }
        }, "memory-hud").apply { isDaemon = true; start() }
    }

    fun stop() {
        running = false
        generation++
        thread?.interrupt()
        thread = null
        text = ""
    }

    private fun sample(): String {
        val device = MemoryReadout.device() ?: return ""
        val memory = context.getString(
            R.string.memory_hud_simple,
            MemoryReadout.gb(device.usedKb), MemoryReadout.gb(device.totalKb),
            MemoryReadout.gb(device.swapUsedKb), MemoryReadout.gb(device.swapTotalKb),
        )
        if (SessionPrefs.memoryHud(context) != SessionPrefs.MEMORY_HUD_ADVANCED) return memory
        val split = MemoryReadout.split(liveFile = File(context.filesDir, "vkbridge/mem-live"))
        val parts = context.getString(
            R.string.memory_hud_split,
            MemoryReadout.gb(split.gameKb), MemoryReadout.gb(split.droiddeckKb), MemoryReadout.gb(MemoryReadout.androidKb(device, split)),
        )
        val gpu = split.gpuKb?.let { context.getString(R.string.memory_hud_gpu, MemoryReadout.gb(it)) }
        return listOfNotNull(memory, parts, gpu).joinToString("\n")
    }

    private companion object {
        const val PERIOD_MS = 2000L
    }
}
