package com.droiddeck.launcher.core

import android.app.ActivityManager
import android.content.Context
import android.hardware.display.DisplayManager
import android.os.Build
import android.os.Environment
import android.os.PerformanceHintManager
import android.os.PowerManager
import android.os.StatFs
import android.provider.Settings
import android.util.Log
import com.droiddeck.launcher.gpu.DeviceInfo
import com.droiddeck.launcher.gpu.SystemVulkanDriver
import android.view.Display
import com.droiddeck.launcher.gpu.LinuxVulkanDriver
import com.droiddeck.launcher.gpu.LinuxVulkanDriverManager
import com.droiddeck.launcher.gpu.TurnipDriver
import com.droiddeck.launcher.runtime.DesktopCatalog
import com.droiddeck.launcher.runtime.LinuxRuntime
import com.droiddeck.launcher.runtime.LinuxRuntimeInstaller
import com.droiddeck.launcher.session.EsyncPacks
import com.droiddeck.launcher.session.SessionPrefs
import com.droiddeck.launcher.session.SessionService
import com.droiddeck.launcher.session.SessionState
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

object DeviceReport {
    private const val TAG = "DeviceReport"

    internal fun cpuFeaturesSummary(cpuInfo: String): String = cpuInfo.lineSequence()
        .filter { it.substringBefore(':').trim() == "Features" }
        .map { it.substringAfter(':').trim().split(Regex("\\s+")).filter(String::isNotEmpty).joinToString(" ") }
        .filter(String::isNotEmpty).distinct().joinToString(" | ").ifEmpty { "not reported" }

    fun write(context: Context, target: File, mode: String) {
        try {
            target.writeText(build(context, mode))
        } catch (e: Exception) {
            Log.w(TAG, "could not write $target", e)
        }
    }

    /**
     * The section added to device.txt when the session ends (LOG-DESIGN G12, LOG-REVIEW 7): free storage at the end (a full
     * phone makes every later write fail without a word) and every source this session could not read, with why.
     */
    fun appendEnd(context: Context, target: File) {
        try {
            val b = StringBuilder("\nAt the session's end (${SimpleDateFormat("HH:mm:ss", Locale.US).format(Date())})\n")
            b.append("-".repeat(b.length - 2)).append('\n')
            runCatching {
                val fs = StatFs(context.filesDir.path)
                b.append("App storage free".padEnd(23)).append(' ').append(FileUtils.sizeToString(fs.availableBlocksLong * fs.blockSizeLong)).append('\n')
            }
            b.append(Readability.section())
            target.appendText(b.toString())
        } catch (e: Exception) {
            Log.w(TAG, "could not add the end section to $target", e)
        }
    }

    /** Name of an ApplicationExitInfo reason code, so a report says "LOW_MEMORY" instead of "3". */
    internal fun exitReasonName(reason: Int): String = when (reason) {
        0 -> "UNKNOWN"
        1 -> "EXIT_SELF"
        2 -> "SIGNALED"
        3 -> "LOW_MEMORY"
        4 -> "CRASH"
        5 -> "CRASH_NATIVE"
        6 -> "ANR"
        7 -> "INITIALIZATION_FAILURE"
        8 -> "PERMISSION_CHANGE"
        9 -> "EXCESSIVE_RESOURCE_USAGE"
        10 -> "USER_REQUESTED"
        11 -> "USER_STOPPED"
        12 -> "DEPENDENCY_DIED"
        13 -> "OTHER"
        14 -> "FREEZER"
        15 -> "PACKAGE_STATE_CHANGE"
        16 -> "PACKAGE_UPDATED"
        17 -> "MEMORY_LIMITER"
        else -> "REASON_$reason"
    }

    /** The "Linux driver" line when the player picked none. A bridge session never uses the runtime's Turnip. */
    internal fun defaultLinuxDriverLabel(bridge: Boolean): String =
        if (bridge) com.droiddeck.launcher.gpu.GpuInfo.BRIDGE_SESSION_LINE
        else "runtime default (the Turnip built into the runtime)"

    internal fun thermalStatusName(status: Int): String = when (status) {
        0 -> "NONE"
        1 -> "LIGHT"
        2 -> "MODERATE"
        3 -> "SEVERE"
        4 -> "CRITICAL"
        5 -> "EMERGENCY"
        6 -> "SHUTDOWN"
        else -> "STATUS_$status"
    }

    /** Settings names worth reading for a performance report (DIAG-EVERYTHING R5): power/game/refresh modes of any vendor. */
    private val PERF_SETTING = Regex("(power|perf|game|thermal|boost|fps|refresh|saver|battery|turbo|cpu|gpu|frame)", RegexOption.IGNORE_CASE)
    private val PERF_SETTING_NOT = Regex("(name|owner|ssid|account|token|id$|_id_|password|email|phone)", RegexOption.IGNORE_CASE)

    internal fun perfSettingWanted(key: String): Boolean = PERF_SETTING.containsMatchIn(key) && !PERF_SETTING_NOT.containsMatchIn(key)

    /** One device.txt line: the label in a 24-column field, always at least one space before the value (T29 S10+: labels longer
     *  than the column ran into their values, 'Ignoring battery optimisationfalse'). */
    internal fun row(key: String, value: Any?): String = key.padEnd(23) + " " + (value ?: "unknown")

    /** droiddeck-env's content and where it came from, whether diagnostics are on or off (a DD_DIAG_ALL=0 file hid its origin). */
    internal fun switchFileRows(f: File, ownerUid: Int?): List<Pair<String, String>> = listOf(
        "droiddeck-env" to (FileUtils.readString(f)?.trim()?.replace('\n', ' ')?.ifEmpty { "(present, empty)" } ?: "(present)"),
        "droiddeck-env origin" to envFileOrigin(f.lastModified(), f.length(), ownerUid),
    )

    /** Where droiddeck-env came from (GH55: VKBRIDGE_* in it and nobody knew why): the app never writes it. */
    internal fun envFileOrigin(modifiedMs: Long, bytes: Long, ownerUid: Int?): String =
        "changed ${SimpleDateFormat("yyyy-MM-dd HH:mm", Locale.US).format(Date(modifiedMs))}, $bytes bytes, " +
            (if (ownerUid == null) "owner unknown" else "owner uid $ownerUid") +
            "; the app never writes this file (made by hand, adb or a file manager)"

    internal fun standbyBucketName(bucket: Int): String = when (bucket) {
        5 -> "EXEMPTED"
        10 -> "ACTIVE"
        20 -> "WORKING_SET"
        30 -> "FREQUENT"
        40 -> "RARE"
        45 -> "RESTRICTED"
        50 -> "NEVER"
        else -> "BUCKET_$bucket"
    }

    /* Test builds (DIAG-EVERYTHING R5/R9): what the phone's own power, game and refresh settings say, and how Android treats the app in
     * the background. Each Settings table is read once; a ROM that refuses says so in "What this phone did not let us read". */
    private fun diagSections(context: Context, k: (String, Any?) -> Unit, h: (String) -> Unit) {
        h("Android background state")
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            k("App standby bucket", runCatching {
                standbyBucketName((context.getSystemService(Context.USAGE_STATS_SERVICE) as android.app.usage.UsageStatsManager).appStandbyBucket)
            }.getOrNull())
            k("Background restricted", runCatching {
                (context.getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager).isBackgroundRestricted
            }.getOrNull())
        }
        h("Power, game and refresh settings")
        for ((table, uri) in listOf("system" to Settings.System.CONTENT_URI, "global" to Settings.Global.CONTENT_URI, "secure" to Settings.Secure.CONTENT_URI)) {
            val rows = runCatching {
                context.contentResolver.query(uri, arrayOf("name", "value"), null, null, null)?.use { c ->
                    val found = ArrayList<Pair<String, String>>()
                    while (c.moveToNext() && found.size < 80) {
                        val name = c.getString(0) ?: continue
                        if (perfSettingWanted(name)) found += name to (c.getString(1)?.take(120) ?: "null")
                    }
                    found
                }
            }
            rows.onSuccess { list ->
                if (list == null) Readability.refused("settings $table", "query returned nothing")
                else {
                    Readability.ok("settings $table", "${list.size} matching")
                    list.sortedBy { it.first }.forEach { (n, v) -> k("$table $n", v) }
                }
            }.onFailure { Readability.refused("settings $table", "query: ${Readability.why(it)}") }
        }
    }

    internal fun gameModeName(mode: Int): String = when (mode) {
        0 -> "UNSUPPORTED"
        1 -> "STANDARD"
        2 -> "PERFORMANCE"
        3 -> "BATTERY"
        4 -> "CUSTOM"
        else -> "MODE_$mode"
    }

    internal fun refreshModesSummary(rates: List<Float>): String =
        rates.map { Math.round(it) }.distinct().sortedDescending().joinToString(", ") { "$it Hz" }

    internal fun exitSummary(processName: String?, reason: Int, status: Int, description: String?): String =
        buildString {
            append(processName ?: "?").append("  ").append(exitReasonName(reason)).append("  status=").append(status)
            if (!description.isNullOrBlank()) append("  ").append(description.trim())
        }

    fun build(context: Context, mode: String): String {
        val b = StringBuilder()
        fun h(title: String) {
            b.append('\n').append(title).append('\n').append("-".repeat(title.length)).append('\n')
        }
        fun k(key: String, value: Any?) {
            b.append(row(key, value)).append('\n')
        }

        b.append("DroidDeck session report\n")
        b.append("========================\n")
        k("Written", SimpleDateFormat("yyyy-MM-dd HH:mm:ss zzz", Locale.US).format(Date()))
        k("Session mode", when (mode) { SessionService.MODE_DESKTOP -> "desktop (KDE Plasma)"; SessionService.MODE_RUN -> "a program under gamescope"; else -> "Steam client (gamescope)" })

        h("App")
        runCatching {
            val info = context.packageManager.getPackageInfo(context.packageName, 0)
            k("Version", "${info.versionName} (${info.longVersionCode})")
            k("App build", "${com.droiddeck.launcher.BuildConfig.BUILD_LABEL} (source ${com.droiddeck.launcher.BuildConfig.SOURCE_COMMIT})")
        }
        k("Package", context.packageName)
        k("targetSdk", context.applicationInfo.targetSdkVersion)
        k("Native lib dir", context.applicationInfo.nativeLibraryDir)

        h("Device")
        k("Model", "${Build.MANUFACTURER} ${Build.MODEL}")
        k("Device / product", "${Build.DEVICE} / ${Build.PRODUCT}")
        k("Board / hardware", "${Build.BOARD} / ${Build.HARDWARE}")
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            k("SoC", "${Build.SOC_MANUFACTURER} ${Build.SOC_MODEL}")
        }
        k("Android", "${Build.VERSION.RELEASE} (API ${Build.VERSION.SDK_INT})")
        k("Security patch", Build.VERSION.SECURITY_PATCH)
        k("Build", Build.DISPLAY)
        k("Fingerprint", Build.FINGERPRINT)
        k("Kernel", System.getProperty("os.version"))
        k("ABIs", Build.SUPPORTED_ABIS.joinToString(", "))
        k("Memory page size", runCatching { android.system.Os.sysconf(android.system.OsConstants._SC_PAGESIZE) }.getOrNull()?.let { "$it bytes" })

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            h("Recent process exits")
            val exits = runCatching {
                context.getSystemService(android.app.ActivityManager::class.java).getHistoricalProcessExitReasons(context.packageName, 0, 5)
            }.getOrNull().orEmpty()
            if (exits.isEmpty()) k("Exits", "none recorded") else {
                val stamp = SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.US)
                for (e in exits) {
                    k(stamp.format(Date(e.timestamp)), exitSummary(e.processName, e.reason, e.status, e.description))
                }
            }
        }

        h("CPU and memory")
        k("Cores", CpuCores.all.size)
        k("CPU features", cpuFeaturesSummary(FileUtils.readString(File("/proc/cpuinfo")).orEmpty()))
        b.append("Core ceilings          ")
        b.append(CpuCores.all.joinToString(", ") { c ->
            "cpu$c " + (CpuCores.maxGhz(c)?.let { String.format(Locale.US, "%.2f GHz", it) } ?: "?")
        })
        b.append('\n')
        // What droiddeck-cpu-placement tells small cores by (capacity per MHz).
        b.append("Core capacity          ")
        b.append(CpuCores.all.joinToString(", ") { c -> "cpu$c " + (CpuCores.capacity(c)?.toString() ?: "?") })
        b.append('\n')
        runCatching {
            val mi = ActivityManager.MemoryInfo()
            (context.getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager).getMemoryInfo(mi)
            k("RAM total", FileUtils.sizeToString(mi.totalMem))
            k("RAM available", FileUtils.sizeToString(mi.availMem))
        }
        val pm = runCatching { context.getSystemService(Context.POWER_SERVICE) as? PowerManager }.getOrNull()
        if (pm != null) {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                k("Thermal status", runCatching { thermalStatusName(pm.currentThermalStatus) }.getOrNull())
            }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                k("Thermal headroom (10 s)", runCatching {
                    pm.getThermalHeadroom(10).let { if (it.isNaN()) "not reported" else String.format(Locale.US, "%.2f", it) }
                }.getOrNull())
            }
            k("Power saver", runCatching { pm.isPowerSaveMode }.getOrNull())
            if (DiagDefaults.on) {
                k("Sustained performance mode", runCatching { pm.isSustainedPerformanceModeSupported }.getOrNull()?.let { if (it) "supported" else "not supported" })
                k("Ignoring battery optimisation", runCatching { pm.isIgnoringBatteryOptimizations(context.packageName) }.getOrNull())
            }
        }
        if (DiagDefaults.on) diagSections(context, ::k, ::h)
        k("Diagnostics", DiagDefaults.line())
        // Many ROMs report no thermal status or headroom; the battery's own temperature is the one reading they all give.
        k("Battery temperature", com.droiddeck.launcher.gpu.BatteryTemperature.readTenths(context)
            ?.let { com.droiddeck.launcher.gpu.BatteryTemperature.text(it) } ?: "not reported")
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            val rate = runCatching { context.getSystemService(PerformanceHintManager::class.java)?.preferredUpdateRateNanos }.getOrNull()
            k("ADPF hint sessions", if (rate == null || rate <= 0) "not supported" else "supported (preferred update ${rate / 1000} us)")
            k("Game Mode", runCatching { context.getSystemService(android.app.GameManager::class.java)?.gameMode }.getOrNull()?.let { gameModeName(it) })
        }
        runCatching {
            val fs = StatFs(context.filesDir.path)
            k("App storage free", FileUtils.sizeToString(fs.availableBlocksLong * fs.blockSizeLong))
        }
        runCatching {
            val fs = StatFs(Environment.getExternalStorageDirectory().path)
            k("Shared storage free", FileUtils.sizeToString(fs.availableBlocksLong * fs.blockSizeLong))
        }

        h("GPU")
        k("KGSL gpu_model", readSys("/sys/class/kgsl/kgsl-3d0/gpu_model"))
        k("KGSL chip id", readSys("/sys/class/kgsl/kgsl-3d0/gpu_chipid"))
        k("System Vulkan ICD", when {
            SystemVulkanDriver.isPowerVr() -> SystemVulkanDriver.hal()
            File("/vendor/lib64/hw/vulkan.adreno.so").exists() -> "/vendor/lib64/hw/vulkan.adreno.so"
            else -> "not at the usual path"
        })

        h("Display")
        k("Session output", SessionState.outputSize?.let { "${it.first}x${it.second}" })
        k("Session refresh", String.format(Locale.US, "%.2f Hz", SessionState.refreshHz))
        runCatching {
            val display = context.getSystemService(DisplayManager::class.java).getDisplay(Display.DEFAULT_DISPLAY)
            k("Panel refresh now", String.format(Locale.US, "%.2f Hz", display.refreshRate))
            k("Panel refresh modes", refreshModesSummary(display.supportedModes.map { it.refreshRate }))
        }
        k("peak_refresh_rate", runCatching { Settings.System.getString(context.contentResolver, "peak_refresh_rate") }.getOrNull() ?: "not set")
        k("refresh_rate_mode", runCatching { Settings.Secure.getString(context.contentResolver, "refresh_rate_mode") }.getOrNull() ?: "not set")
        val panelSize = com.droiddeck.launcher.session.SessionDisplay.panelSize(context)
        for ((label, mode) in listOf("Resolution (Steam)" to SessionService.MODE_STEAM, "Resolution (Desktop)" to SessionService.MODE_DESKTOP)) {
            for ((suffix, portrait) in listOf("landscape" to false, "portrait" to true)) {
                val choice = SessionPrefs.resolutionChoice(context, mode, panelSize, portrait)
                val size = com.droiddeck.launcher.session.SessionDisplay.resolveChoice(panelSize, choice, portrait)
                k("$label $suffix", "$choice (${size.first}x${size.second})")
            }
        }
        k("Foldable", context.packageManager.hasSystemFeature("android.hardware.sensor.hinge_angle"))

        h("Drivers")
        val gpu = com.droiddeck.launcher.gpu.GpuInfo.detect()
        k("GPU", "${gpu.displayName(context)} · ${gpu.family.label(gpu.name)} · ${gpu.supportText(DeviceSupport.vkBridge(context), DeviceSupport.mali(), DeviceSupport.powervr())}" + if (gpu.oneUi8Gen2) " · One UI 8 Gen 2" else "")
        if (DeviceSupport.bridgeTurnedOn(context)) k("Mali bridge", DeviceSupport.BRIDGE_TURNED_ON_LINE)
        if (gpu.model == 740) {
            val hint = com.droiddeck.launcher.gpu.TpUbwcHint
            k("TP UBWC hint", hint.forThisDevice(context) ?: "driver default")
            k("TP UBWC mode", hint.activeMode ?: SessionPrefs.TP_UBWC_AUTO)
            if (hint.restartRequired(context)) k("TP UBWC pending", "${SessionPrefs.tpUbwcMode(context)} (restart required)")
        }
        k("Driver mode", SessionPrefs.gpuDriverMode(context) +
            (com.droiddeck.launcher.gpu.DriverPairs.recommendedKey(gpu, com.droiddeck.launcher.gpu.DriverPairs.from(
                com.droiddeck.launcher.gpu.TurnipReleases.cached(context)), com.droiddeck.launcher.gpu.TurnipReleases.autoPicks(context),
                com.droiddeck.launcher.gpu.AutoDriverTrial.bad(context))?.let { " (recommended pair: $it)" } ?: ""))
        val turnip = TurnipDriver(context)
        val androidChoice = SessionPrefs.androidDriver(context)
        val displayId = androidChoice.ifEmpty { turnip.autoId() }
        val displayLabel = if (displayId == "system") DeviceInfo.builtinDriverLabel(SystemVulkanDriver.isPowerVr(), runtime = false)
            else "${turnip.displayName(displayId)} ${turnip.driverVersion(displayId)}".trim()
        k("Display driver (chosen)", if (androidChoice.isEmpty()) "Auto -> $displayLabel" else androidChoice)
        k("  name / version", displayLabel)
        turnip.effectiveId().takeIf { it != displayId }?.let { used ->
            k("  in use", if (used == "system") DeviceInfo.builtinDriverLabel(SystemVulkanDriver.isPowerVr(), runtime = false)
                else "${turnip.displayName(used)} ${turnip.driverVersion(used)}".trim())
        }
        k("  imported available", turnip.enumerateImported().ifEmpty { listOf("none") }.joinToString(", "))
        val lm = LinuxVulkanDriverManager(context)
        run {
            val id = SessionPrefs.linuxDriver(context)
            val bridge = DeviceSupport.vkBridge(context)
            // Bridge sessions say so (ours); a PowerVR phone without the bridge names its system driver (upstream).
            val label = if (id.isEmpty()) (if (!bridge && SystemVulkanDriver.isPowerVr()) DeviceInfo.builtinDriverLabel(powerVr = true, runtime = true) else defaultLinuxDriverLabel(bridge))
            else "${lm.getDriverName(id)} ${lm.getDriverVersion(id)}".trim() +
                lm.getMinGlibc(id).let { if (it.isEmpty()) "" else " (glibc $it+)" } +
                if (lm.isInstalled(id)) "" else if (SystemVulkanDriver.isPowerVr()) "  [MISSING - select an installed driver or Auto]"
                else "  [MISSING - falls back to the runtime's own]"
            val route = DeviceInfo.hostRoute(context)
            k("Linux driver", route ?: label)
            if (route != null) k("  chosen, not used", label)
        }
        k("Runtime's own ICD", LinuxRuntime.vulkanIcd(context)?.path)

        h("Runtime")
        k("Installed version", LinuxRuntimeInstaller.installedVersion(context))
        k("Runtime ready", LinuxRuntime.isInstalled(context))
        k("Desktop installed", DesktopCatalog.desktopInstalled(context))
        k("Interrupted installs", DesktopCatalog.interrupted(context).joinToString { "${it.id} ${it.version}" }.ifEmpty { "none" })
        val broken = runCatching { com.droiddeck.launcher.runtime.RuntimeHealth.brokenLibraryLinks(context) }.getOrDefault(emptyList())
        k("Broken library links", if (broken.isEmpty()) "none" else "${broken.size}: ${broken.take(8).joinToString()}")
        k("Runtime root", LinuxRuntime.rootDir(context).path)

        h("Settings in effect")
        k("Client core override", SessionPrefs.clientCpusOverride(context))
        k("  client cores", CpuCores.listOrAll(SessionPrefs.clientCpus(context)))
        k("  game cores", CpuCores.restrictionOrEmpty(SessionPrefs.gameCpus(context)).ifEmpty { "every core" })
        k("Turnip sysmem", SessionPrefs.tuSysmem(context))
        k("Zink lazy descriptors", SessionPrefs.zinkLazy(context))
        k("Threaded GL (glthread)", SessionPrefs.glThread(context))
        k("No GL error checks", SessionPrefs.noGlError(context))
        k("Steam controller", SessionPrefs.steamController(context))
        k("Upscaler", (SessionPrefs.upscalerChoices.firstOrNull { it.first == SessionPrefs.upscaler(context) }?.second ?: "Off") +
            " (sharpness ${SessionPrefs.upscaleSharpness(context)}%)")
        k("FEX preset", SessionPrefs.fexPreset(context).ifEmpty { "FEX defaults" })
        k("Skip xalia", SessionPrefs.noXalia(context))
        k("Wine sync", SessionPrefs.syncBackend(context))
        EsyncPacks.status(LinuxRuntime.rootDir(context)).let { k("droiddeck-esync packs", "${it.installed} installed, ${it.wanted} wanted") }
        k("Linux x86 (FEX)", if (com.droiddeck.launcher.runtime.LinuxFex.ready(context)) "ready" else "not set up")
        k("gamescope realtime", SessionPrefs.gamescopeRealtime(context))
        k("pace cores", SessionPrefs.paceCores(context))
        k("proot without seccomp", SessionPrefs.prootNoSeccomp(context))
        k("native userland (no proot)", SessionPrefs.nativeUserland(context))
        k("proot fast path", SessionPrefs.prootFastPath(context))
        k("proot binary", LinuxRuntime.prootSource(context) + " " + LinuxRuntime.prootBinary(context).path)
        k("proot fast path (eligible)", com.droiddeck.launcher.runtime.ProotFastPath.enabled(context))
        k("Guest host name", SessionPrefs.guestHostname(context))
        k("DirectAudio for games", SessionPrefs.directAudio(context))
        k("Stretch 16:9 to panel", SessionPrefs.stretch16x9(context))
        k("Avoid notch", SessionPrefs.avoidNotch(context))
        k("Return to launcher after a game", SessionPrefs.returnAfterGame(context))
        k("Valve Proton only when needed", SessionPrefs.valveProtonOnDemand(context))
        k("Microphone", SessionPrefs.micEnabled(context))
        k("On-screen controls", SessionPrefs.oscMode(context))
        k("Touch mode", SessionPrefs.touchMode(context))
        k("Pen mode", SessionPrefs.penMode(context))
        k("Pen side button", SessionPrefs.penButton(context))
        k("Performance HUD", SessionPrefs.hudEnabled(context))
        k("Game storage", when (val g = SessionPrefs.gameStorage(context)) {
            "" -> "automatic (" + (com.droiddeck.launcher.session.GameStorage.effective(context)?.path ?: "no card present") + ")"
            SessionPrefs.GAME_STORAGE_OFF -> "internal only"
            else -> g
        })

        h("Android process limits")
        k("Phantom proc monitor", PhantomProcessLimit.reportValue(PhantomProcessLimit.read(context)))
        for ((key, value) in com.droiddeck.launcher.session.SteamUiMemory.deviceLines(context)) k(key, value)

        h("Device switch files")
        SessionService.envSwitchFile(context)?.takeIf { it.isFile }?.let { f ->
            switchFileRows(f, runCatching { android.system.Os.stat(f.path).st_uid }.getOrNull()).forEach { (key, value) -> k(key, value) }
        }
        if (File(Environment.getExternalStorageDirectory(), "Download/droiddeck-env").isFile) {
            k("Download/droiddeck-env", "(ignored - it moved to Android/data/${context.packageName}/files)")
        }
        for (name in listOf("droiddeck-tu-debug", "droiddeck-driver",
                            "droiddeck-osc", "droiddeck-no-pad",
                            "droiddeck-no-hud")) {
            val f = File(Environment.getExternalStorageDirectory(), "Download/$name")
            if (f.isFile) k(name, FileUtils.readString(f)?.trim()?.replace('\n', ' ')?.ifEmpty { "(present, empty)" } ?: "(present)")
        }

        b.append("\nNothing identifying is collected here: no serial number, no device or advertising\n")
        b.append("id, no account name, no network names. Safe to attach to a bug report as it is.\n")
        return b.toString()
    }

    private fun readSys(path: String): String? = FileUtils.readString(File(path))?.trim()?.ifEmpty { null }
}
