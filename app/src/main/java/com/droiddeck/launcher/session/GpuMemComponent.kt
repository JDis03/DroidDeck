package com.droiddeck.launcher.session

import android.util.Log
import com.droiddeck.launcher.core.SessionPart
import java.io.File

class GpuMemComponent(
    private val file: File,
    private val root: File,
    private val kgslRoot: String = "/sys/class/kgsl/kgsl",
    private val procRoot: String = "/proc",
) : SessionPart() {
    @Volatile private var running = false
    private var thread: Thread? = null
    private var source = ""
    // No KGSL (Mali, Xclipse, ...): nothing to sample. Reading every pid's /proc/<pid>/maps holds the game's
    // mmap lock and stalled it ~120 ms every 5 s while an overlay was shown (always 0 MiB there), so decide once.
    private val kgslPresent = File(kgslRoot).let { it.isDirectory && it.canRead() }
    // The maps walk is the expensive source: once a pass sums 0 it never runs again.
    private var mapsUseless = false

    fun prepare(): Boolean {
        if (!kgslPresent) {
            Log.i(TAG, "hud: gpu memory not available on this GPU (no KGSL)")
            write(0L) // the HUD treats 0 as no reading; no sampling loop
            return true
        }
        val bytes = sample() ?: return false
        write(bytes)
        Log.i(TAG, "hud: gpu memory from $source (${bytes / (1024 * 1024)} MiB now)")
        return true
    }

    override fun start() {
        if (!kgslPresent) return
        running = true
        thread = Thread({
            while (running) {
                try { Thread.sleep(PERIOD_MS) } catch (e: InterruptedException) { break }
                if (running && (OverlayShown.check(root) || com.droiddeck.launcher.hud.DroidDeckHudHost.showing ||
                        com.droiddeck.launcher.hud.BottomHudPresence.showing)) sample()?.let { write(it) }
            }
        }, "gpu-mem").apply { isDaemon = true; start() }
    }

    override fun stop() {
        running = false
        thread?.interrupt()
        thread = null
        file.delete()
    }

    private fun sample(): Long? {
        readLong("$kgslRoot/page_alloc")?.let { source = "$kgslRoot/page_alloc"; return it }
        val pids = sessionPids()
        var perProcess = 0L
        var anyProcess = false
        for (pid in pids) {
            val mapped = readLong("$kgslRoot/proc/$pid/gpumem_mapped") ?: continue
            perProcess += mapped + (readLong("$kgslRoot/proc/$pid/gpumem_unmapped") ?: 0L)
            anyProcess = true
        }
        if (anyProcess) { source = "$kgslRoot/proc/<pid>/gpumem_*"; return perProcess }
        if (mapsUseless) return null
        var mappedKb = 0L
        var anyMap = false
        for (pid in pids) {
            if (isGame(pid)) continue
            val kb = kgslMappedKb(pid) ?: continue
            mappedKb += kb
            anyMap = true
        }
        if (anyMap) {
            source = "/proc/<pid>/maps (KGSL mappings)"
            if (mappedKb == 0L) mapsUseless = true
            return mappedKb * 1024
        }
        return null
    }

    private fun sessionPids(): List<String> =
        File(procRoot).list()?.filter { it.isNotEmpty() && it.all(Char::isDigit) }.orEmpty()

    /** The game (Wine .exe) is never walked: reading its maps takes its mmap lock. */
    private fun isGame(pid: String): Boolean = runCatching {
        File("$procRoot/$pid/comm").readText().trim().endsWith(".exe") ||
            File("$procRoot/$pid/cmdline").readText().contains(".exe")
    }.getOrDefault(false)

    private fun kgslMappedKb(pid: String): Long? = runCatching {
        var bytes = 0L
        File("$procRoot/$pid/maps").forEachLine { line ->
            if (line.endsWith("kgsl-3d0") || line.contains("/dev/dri/renderD")) {
                val dash = line.indexOf('-')
                val space = line.indexOf(' ')
                if (dash > 0 && space > dash) {
                    bytes += line.substring(dash + 1, space).toLong(16) - line.substring(0, dash).toLong(16)
                }
            }
        }
        bytes / 1024
    }.getOrNull()

    private fun write(bytes: Long) {
        try {
            file.parentFile?.mkdirs()
            val tmp = File(file.parentFile, file.name + ".tmp")
            tmp.writeText("$bytes\n")
            if (!tmp.renameTo(file)) tmp.delete()
        } catch (e: Exception) {
        }
    }

    companion object {
        private const val TAG = "SessionService"
        private const val PERIOD_MS = 5_000L

        private fun readLong(path: String): Long? =
            runCatching { File(path).readText().trim().toLong() }.getOrNull()
    }
}
