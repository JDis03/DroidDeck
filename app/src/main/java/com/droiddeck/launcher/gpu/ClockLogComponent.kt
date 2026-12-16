package com.droiddeck.launcher.gpu

import android.content.Context
import android.os.Build
import android.os.PowerManager
import android.os.SystemClock
import android.util.Log
import com.droiddeck.launcher.core.CappedLog
import com.droiddeck.launcher.core.DeviceReport
import com.droiddeck.launcher.core.Readability
import com.droiddeck.launcher.core.SessionPart
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

class ClockLogComponent(private val logFile: File) : SessionPart() {
    @Volatile private var running = false
    private var warnedBatt = false
    private var stopped = false
    private var thread: Thread? = null
    private var log: CappedLog? = null
    @Volatile private var thermalListener: Any? = null
    private val thermalChanges = ArrayList<String>()

    @Synchronized override fun start() {
        if (stopped || running) return
        running = true
        thread = Thread({ run() }, "clock-log").apply { isDaemon = true; start() }
    }

    @Synchronized override fun stop() {
        stopped = true
        running = false
        thread?.interrupt()
        thread = null
        removeThermalListener()
        removeDisplayListener()
    }

    @Volatile private var displayListener: android.hardware.display.DisplayManager.DisplayListener? = null

    /* The panel's refresh rate at start and at each change (DIAG-EVERYTHING R5: a phone that drops to 60 Hz in a game). Android calls
     * the listener on the main thread; it only notes the line (no file write there), the clocks thread writes it with its next line. */
    private fun addDisplayListener(time: SimpleDateFormat) {
        val dm = runCatching { app().getSystemService(android.hardware.display.DisplayManager::class.java) }.getOrNull() ?: return
        val last = HashMap<Int, Float>()
        fun note(id: Int) {
            val hz = runCatching { dm.getDisplay(id)?.refreshRate }.getOrNull() ?: return
            if (last[id] == hz) return
            val from = last[id]
            last[id] = hz
            val line = String.format(Locale.US, "%s display %d refresh %s%.1f Hz\n", time.format(Date()), id,
                if (from == null) "" else String.format(Locale.US, "%.1f -> ", from), hz)
            synchronized(thermalChanges) { if (thermalChanges.size < 64) thermalChanges += line }
        }
        val listener = object : android.hardware.display.DisplayManager.DisplayListener {
            override fun onDisplayAdded(displayId: Int) = note(displayId)
            override fun onDisplayRemoved(displayId: Int) {}
            override fun onDisplayChanged(displayId: Int) = note(displayId)
        }
        android.os.Handler(android.os.Looper.getMainLooper()).post {
            runCatching {
                dm.displays.forEach { note(it.displayId) }
                dm.registerDisplayListener(listener, android.os.Handler(android.os.Looper.getMainLooper()))
                displayListener = listener
            }.onFailure { Readability.refused("refresh rate changes", "registerDisplayListener: ${Readability.why(it)}") }
        }
    }

    private fun removeDisplayListener() {
        val l = displayListener ?: return
        displayListener = null
        runCatching { app().getSystemService(android.hardware.display.DisplayManager::class.java)?.unregisterDisplayListener(l) }
    }

    private fun run() {
        val policies = File("/sys/devices/system/cpu/cpufreq").listFiles { f -> f.name.startsWith("policy") }
            ?.sortedBy { it.name.removePrefix("policy").toIntOrNull() ?: 0 } ?: emptyList()
        if (policies.isEmpty()) Readability.absent("cpufreq", "/sys/devices/system/cpu/cpufreq: no policy folders")
        else Readability.ok("cpufreq", "${policies.size} policies")
        val gpuCandidates = gpuSources()
        val gpu = gpuCandidates.firstOrNull { !it.startsWith("/proc/") && firstNumber(it) != null }
        val stepSources = GpuLimits.stepSources()
        val maxSources = GpuLimits.maxSources()
        val minSources = GpuLimits.minSources()
        val steps = GpuLimits.first(stepSources)
        var ceiling = ceilingSource(maxSources)
        val power = app().getSystemService(Context.POWER_SERVICE) as? PowerManager
        val time = SimpleDateFormat("HH:mm:ss", Locale.US)
        val head = StringBuilder()
        head.append("== clocks: ${Build.MANUFACTURER} ${Build.MODEL} (${Build.HARDWARE}), every ${PERIOD_MS / 1000}s\n")
        head.append("cpu policies: ${policies.joinToString { p -> p.name + " " + (File(p, "related_cpus").readTextOrNull()?.trim() ?: "?") }}\n")
        val existing = mutableListOf<String>()
        for (source in gpuCandidates) {
            val f = File(source)
            val state = when {
                !f.exists() -> continue
                firstNumber(source) != null -> "readable"
                else -> "refused"
            }
            existing += "$source $state"
            head.append("gpu source $source: $state\n")
        }
        head.append("gpu clock from: ${gpu ?: "nothing readable"}\n")
        (probeLines("gpu limit", stepSources, ::firstStep) + probeLines("gpu limit", maxSources, ::limit) +
            probeLines("gpu limit", minSources, ::firstStep)).distinct().forEach { head.append(it + "\n") }
        limitLines(steps, ceiling, GpuLimits.first(minSources)).forEach { head.append(it + "\n") }
        when {
            gpu != null -> Readability.ok("gpu clock", gpu)
            existing.isEmpty() -> Readability.absent("gpu clock", "none of the known nodes exists")
            else -> Readability.refused("gpu clock", existing.joinToString("; "))
        }
        // GPU busy (DIAG-EVERYTHING R5): the first known node that reads a number in under 2 ms; none: the bridge's report has its own estimate
        val diag = com.droiddeck.launcher.core.DiagDefaults.on
        val busy = if (!diag) null else gpuBusySources().firstOrNull { path ->
            val t0 = System.nanoTime()
            firstNumber(path) != null && (System.nanoTime() - t0) / 1e6 < ZONE_READ_MAX_MS
        }
        head.append("gpu busy from: ${busy ?: "nothing readable"}\n")
        if (busy != null) Readability.ok("gpu busy", busy) else Readability.absent("gpu busy", "none of the known nodes reads")
        val zones = probeZones(zoneCandidates())
        head.append(zonesHeader(zones))
        // Kernel cooling devices (frequency caps, cores taken offline): on phones and handhelds whose thermal HAL reports nothing,
        // PowerManager says 0 while the kernel caps clocks; these say what is capped. Log only (K1, RIVALSWEEP-APP 11-30).
        val coolers = probeCoolers(File("/sys/class/thermal"))
        head.append(coolersHeader(coolers))
        when {
            coolers.listed == 0 -> Readability.absent("cooling devices", "/sys/class/thermal lists none")
            coolers.picked.isEmpty() -> Readability.refused("cooling devices", "${coolers.listed} listed, none readable")
            else -> Readability.ok("cooling devices", "${coolers.picked.size} of ${coolers.listed}")
        }
        if (power == null || Build.VERSION.SDK_INT < 29) Readability.absent("thermal status", "Android ${Build.VERSION.SDK_INT} (needs 10)")
        else Readability.ok("thermal status")
        val log = CappedLog(logFile, HEAD_BYTES, TAIL_BYTES, head.toString()).also { this.log = it }
        log.write(head.toString())
        addThermalListener(power)
        if (diag) addDisplayListener(time)
        var tick = 0
        var longest = 0L
        var headroomSaid = false
        try {
            while (running) {
                val started = SystemClock.elapsedRealtimeNanos()
                val line = StringBuilder(time.format(Date()))
                for (p in policies) {
                    val cur = firstNumber(File(p, "scaling_cur_freq").path)
                    val max = firstNumber(File(p, "scaling_max_freq").path)
                    val hw = firstNumber(File(p, "cpuinfo_max_freq").path)
                    line.append(" ${p.name.removePrefix("policy").let { "p$it" }} ${mhz(cur)}/${mhz(max)}")
                    if (hw != null && max != null && max < hw) line.append("(of ${mhz(hw)})")
                }
                if (ceiling == null) ceiling = ceilingSource(maxSources)?.also { log.write("gpu ceiling from: $it\n") }
                line.append(gpuField(gpu, ceiling, steps?.mhz?.last()))
                busy?.let { line.append(" busy ${firstNumber(it) ?: "?"}%") }
                val tenths = BatteryTemperature.readTenths(app())
                if (tenths == null && !warnedBatt) {
                    warnedBatt = true
                    Log.w(TAG, "clock log: no battery temperature (the battery broadcast has none); lines say \"batt ?\"")
                }
                line.append(BatteryTemperature.clockField(tenths))
                if (diag) {
                    val (percent, plugged) = BatteryTemperature.readLevel(app())
                    line.append(BatteryTemperature.levelField(percent, plugged))
                }
                if (power != null && Build.VERSION.SDK_INT >= 29) {
                    line.append(" | thermal ${power.currentThermalStatus}")
                    if (Build.VERSION.SDK_INT >= 30) {
                        val h = power.getThermalHeadroom(10)
                        if (!h.isNaN()) line.append(String.format(Locale.US, " headroom %.2f", h))
                        if (!headroomSaid) {
                            headroomSaid = true
                            if (h.isNaN()) Readability.absent("thermal headroom", "getThermalHeadroom: not supported (NaN)")
                            else Readability.ok("thermal headroom")
                        }
                    }
                }
                // Zones every ZONE_EVERY ticks (10 s): only the ones whose first read took under ZONE_READ_MAX_MS.
                if (zones.isNotEmpty() && tick % ZONE_EVERY == 0) line.append(zonesText(zones.map { it.type to readCelsius(it.path) }))
                if (coolers.picked.isNotEmpty() && tick % ZONE_EVERY == 0) line.append(coolingText(coolers.picked.map { it to firstNumber(it.curPath) }))
                line.append('\n')
                synchronized(thermalChanges) {
                    thermalChanges.forEach { log.write(it) }
                    thermalChanges.clear()
                }
                log.write(line.toString())
                longest = maxOf(longest, (SystemClock.elapsedRealtimeNanos() - started) / 1000)
                tick++
                try { Thread.sleep(PERIOD_MS) } catch (e: InterruptedException) { break }
            }
        } catch (e: Exception) {
            Log.w(TAG, "clock log stopped: $e")
        } finally {
            log.write(String.format(Locale.US, "== clocks: %d ticks, the longest took %.1f ms\n", tick, longest / 1000.0))
            log.close()
        }
    }

    /* Android calls the listener on the main thread, at once for the current status and then at each change. It only
     * notes the change with its own time (no file write there); the clocks thread writes it with its next line. */
    private fun addThermalListener(power: PowerManager?) {
        if (power == null || Build.VERSION.SDK_INT < 29) return
        var last = runCatching { power.currentThermalStatus }.getOrDefault(-1)
        val time = SimpleDateFormat("HH:mm:ss", Locale.US)
        val listener = PowerManager.OnThermalStatusChangedListener { status ->
            if (status == last) return@OnThermalStatusChangedListener
            val from = last
            last = status
            val line = thermalChange(time.format(Date()), from, status)
            synchronized(thermalChanges) { if (thermalChanges.size < 64) thermalChanges += line }
        }
        runCatching { power.addThermalStatusListener(listener) }
            .onSuccess { thermalListener = listener }
            .onFailure { Readability.refused("thermal status changes", "addThermalStatusListener: ${Readability.why(it)}") }
    }

    private fun removeThermalListener() {
        val l = thermalListener as? PowerManager.OnThermalStatusChangedListener ?: return
        thermalListener = null
        if (Build.VERSION.SDK_INT < 29) return
        runCatching { (app().getSystemService(Context.POWER_SERVICE) as? PowerManager)?.removeThermalStatusListener(l) }
    }

    /** One kernel cooling device: its type, where its current state is, and its highest state. */
    data class Cooler(val type: String, val curPath: String, val max: Long)
    /** Cooling devices found at the start: how many the directory lists and the readable ones kept. */
    data class Coolers(val listed: Int, val picked: List<Cooler>)

    /** One thermal zone probed at the start: how long its read took and what it said (null: refused or not a number). */
    data class Zone(val type: String, val path: String, val millis: Double, val celsius: Double?)

    companion object {
        private const val TAG = "SessionService"
        private const val PERIOD_MS = 2000L
        private const val HEAD_BYTES = 2L shl 20
        private const val TAIL_BYTES = 1L shl 20
        internal const val ZONE_EVERY = 5
        internal const val ZONE_READ_MAX_MS = 2.0
        internal const val ZONES_MAX = 8

        /** The zones worth reading every 10 s: readable, a sane temperature, and a first read under 2 ms (I2C-backed
         *  sensors can block for tens of ms on the clocks thread); at most 8, the CPU/GPU/skin/battery ones first. */
        internal fun pickZones(probed: List<Zone>): List<Zone> = probed
            .filter { it.celsius != null && it.celsius > -40 && it.celsius < 150 && it.millis < ZONE_READ_MAX_MS }
            .distinctBy { it.type }
            .sortedBy { z -> PREFERRED.indexOfFirst { z.type.contains(it) }.let { if (it < 0) PREFERRED.size else it } }
            .take(ZONES_MAX)

        private val PREFERRED = listOf("cpu", "gpu", "skin", "battery", "soc", "ap", "board")

        internal fun zonesText(values: List<Pair<String, Double?>>): String =
            " | zones " + values.joinToString(" ") { (type, c) -> "$type " + (c?.let { String.format(Locale.US, "%.1f", it) } ?: "?") }

        internal const val COOLERS_MAX = 16

        /** Cooling devices whose type, max_state and cur_state read and whose max_state is above 0 (at most COOLERS_MAX). */
        internal fun probeCoolers(dir: File): Coolers {
            val all = dir.listFiles { f -> f.name.startsWith("cooling_device") } ?: return Coolers(0, emptyList())
            val picked = all.sortedBy { it.name.removePrefix("cooling_device").toIntOrNull() ?: 0 }.mapNotNull { d ->
                val type = File(d, "type").readTextOrNull()?.trim()?.ifEmpty { null } ?: return@mapNotNull null
                val max = firstNumber(File(d, "max_state").path)?.takeIf { it > 0 } ?: return@mapNotNull null
                val cur = File(d, "cur_state").path
                if (firstNumber(cur) == null) null else Cooler(type, cur, max)
            }.take(COOLERS_MAX)
            return Coolers(all.size, picked)
        }

        /** Only the devices that are capping right now ("cpufreq-cpu4 3/15"); "0" when none is, "?" for a failed read. */
        internal fun coolingText(values: List<Pair<Cooler, Long?>>): String {
            val active = values.filter { (_, cur) -> cur == null || cur > 0 }
            return " | cooling " + if (active.isEmpty()) "0" else active.joinToString(" ") { (c, cur) -> "${c.type} ${cur ?: "?"}/${c.max}" }
        }

        internal fun coolersHeader(c: Coolers): String =
            if (c.picked.isEmpty()) "cooling devices: ${if (c.listed == 0) "none listed" else "${c.listed} listed, none readable"}\n"
            else "cooling devices read every ${ZONE_EVERY * PERIOD_MS / 1000}s (only the capping ones printed): ${c.picked.joinToString { "${it.type} max ${it.max}" }}\n"

        internal fun thermalChange(time: String, from: Int, to: Int): String =
            "$time thermal status ${if (from < 0) "?" else from.toString()} -> $to (${DeviceReport.thermalStatusName(to)})\n"

        /** Millidegrees on almost every kernel; a small number is already degrees. */
        internal fun celsius(raw: Long): Double = if (raw >= 1000 || raw <= -1000) raw / 1000.0 else raw.toDouble()

        private fun zonesHeader(zones: List<Zone>): String =
            if (zones.isEmpty()) "thermal zones: none readable\n"
            else "thermal zones read every ${ZONE_EVERY * PERIOD_MS / 1000}s: ${zones.joinToString { "${it.type} (${it.path})" }}\n"

        private fun zoneCandidates(): List<Pair<String, String>> {
            val dir = File("/sys/class/thermal")
            val zones = dir.listFiles { f -> f.name.startsWith("thermal_zone") }
            if (zones == null) {
                Readability.refused("thermal zones", "/sys/class/thermal: not listable")
                return emptyList()
            }
            if (zones.isEmpty()) {
                Readability.absent("thermal zones", "/sys/class/thermal lists no zone")
                return emptyList()
            }
            return zones.sortedBy { it.name.removePrefix("thermal_zone").toIntOrNull() ?: 0 }.map { z ->
                (File(z, "type").readTextOrNull()?.trim()?.lowercase(Locale.ROOT)?.ifEmpty { null } ?: z.name) to File(z, "temp").path
            }
        }

        private fun probeZones(candidates: List<Pair<String, String>>): List<Zone> {
            if (candidates.isEmpty()) return emptyList()
            val probed = candidates.map { (type, path) ->
                val t0 = System.nanoTime()
                val raw = runCatching { File(path).readText().trim().toLong() }.getOrNull()
                Zone(type, path, (System.nanoTime() - t0) / 1e6, raw?.let(::celsius))
            }
            val picked = pickZones(probed)
            val readable = probed.count { it.celsius != null }
            val slow = probed.count { it.celsius != null && it.millis >= ZONE_READ_MAX_MS }
            val detail = "${candidates.size} listed, $readable readable" + (if (slow > 0) ", $slow too slow to read every 10 s" else "")
            if (readable == 0) Readability.refused("thermal zones", "$detail (${probed.first().path})")
            else Readability.ok("thermal zones", detail)
            return picked
        }

        private fun readCelsius(path: String): Double? = runCatching { celsius(File(path).readText().trim().toLong()) }.getOrNull()

        /** GPU utilisation nodes (percent first number): Samsung/Exynos, MediaTek GED, Adreno, Mali vendor kernels. */
        internal fun gpuBusySources(): List<String> = listOf(
            "/sys/kernel/gpu/gpu_busy", "/sys/kernel/ged/hal/gpu_utilization", "/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage",
            "/sys/class/misc/mali0/device/utilization", "/sys/class/misc/mali0/device/utilisation",
        )

        private fun gpuSources(): List<String> {
            val list = mutableListOf(
                "/sys/kernel/ged/hal/current_freqency", "/sys/kernel/ged/hal/current_frequency",
                "/proc/gpufreqv2/gpufreq_status", "/proc/gpufreq/gpufreq_var_dump",
                "/sys/kernel/gpu/gpu_clock", "/sys/class/misc/mali0/device/cur_freq",
                "/sys/class/misc/mali0/device/clock", "/sys/class/kgsl/kgsl-3d0/clock_mhz",
                "/sys/class/kgsl/kgsl-3d0/gpu_clock", "/sys/class/kgsl/kgsl-3d0/gpuclk",
                "/sys/class/kgsl/kgsl-3d0/devfreq/cur_freq", "/sys/kernel/gpu/gpu_clock",
                "/sys/devices/platform/soc@0/3d00000.gpu/devfreq/3d00000.gpu/cur_freq",
            )
            listOf("kgsl-3d0", "3d00000.qcom,kgsl-3d0", "2c00000.qcom,kgsl-3d0", "5000000.qcom,kgsl-3d0", "5900000.qcom,kgsl-3d0")
                .forEach { list.add("/sys/class/devfreq/$it/cur_freq") }
            File("/sys/class/devfreq").list()?.sorted()?.forEach { node ->
                if (node.contains("mali", true) || node.contains("gpu", true)) list.add("/sys/class/devfreq/$node/cur_freq")
            }
            return list.distinct()
        }

        internal fun probeLines(label: String, sources: List<String>, read: (String) -> Long? = ::firstNumber): List<String> = sources.mapNotNull { source ->
            when {
                !File(source).exists() -> null
                read(source) != null -> "$label $source: readable"
                else -> "$label $source: refused"
            }
        }

        internal fun limitLines(steps: GpuLimits.Found?, ceiling: String?, floor: GpuLimits.Found?): List<String> = listOf(
            "gpu steps: " + (steps?.let { "${it.mhz.joinToString(" ")} MHz from ${it.path}" } ?: "nothing readable"),
            "gpu ceiling from: " + (ceiling ?: "nothing readable"),
            "gpu floor: " + (floor?.let { "${it.mhz.first()} MHz from ${it.path}" } ?: "nothing readable"),
        )

        internal fun gpuField(clock: String?, ceiling: String?, top: Long?): String {
            if (clock == null && ceiling == null) return ""
            val field = StringBuilder(" | gpu ").append(mhz(clock?.let(::firstNumber)))
            ceiling?.let(::limit)?.let { max ->
                field.append('/').append(mhz(max))
                if (top != null && GpuLimits.mhz(max) < top) field.append("(of $top)")
            }
            return field.append(" MHz").toString()
        }

        private fun File.readTextOrNull(): String? = runCatching { readText() }.getOrNull()

        private fun firstNumber(path: String): Long? =
            runCatching { Regex("\\d+").find(File(path).readText())?.value?.toLong() }.getOrNull()

        internal fun limit(path: String): Long? = firstNumber(path)?.takeIf { it > 0 }

        internal fun firstStep(path: String): Long? = GpuLimits.read(path).firstOrNull()

        internal fun ceilingSource(sources: List<String>): String? = sources.firstOrNull { limit(it) != null }

        private fun mhz(raw: Long?): String = raw?.let { GpuLimits.mhz(it).toString() } ?: "?"
    }
}
