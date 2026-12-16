package com.droiddeck.launcher.session

import java.io.File

/** Valve's ARM Steam client is built with inline LSE atomics (ARMv8.1+); on an ARMv8.0 CPU (Cortex-A53/A55/
 *  A57/A72/A73, Exynos M-cores, Kirin 960, RK3576) it dies with SIGILL right after its download. a player log.
 *
 *  Since test46 the guest carries our own LSE emulation (libddsession preload, tools/linuxfs/preload/lse_*.c):
 *  on a CPU without `atomics` it installs a SIGILL handler that performs each LSE op with LL/SC, and runs a
 *  self-check at load. So the ARM client can start on these CPUs. We therefore stop a no-atomics CPU ONLY when
 *  the emulation is not present in this build, or a previous run recorded that its self-check FAILED on this
 *  device (marker file written by droiddeck-session). On CPUs WITH atomics nothing here changes.
 *
 *  `supported(cpuInfo)` is the pure hardware check (any "Features" line without `atomics` rules it out; no
 *  Features line at all does not). It still decides whether offering the x86-64 client is honest. */
object SteamArmCpu {
    /** True in builds that bundle the LSE emulation preload. */
    const val EMULATION_IN_BUILD = true

    /** Name of the persistent marker droiddeck-session writes after the guest self-check. */
    const val EMU_FAIL_MARKER = "atomics-emulation-failed"

    fun supported(cpuInfo: String?): Boolean = cpuInfo.orEmpty().lineSequence()
        .filter { it.substringBefore(':').trim() == "Features" && ':' in it }
        .none { line -> "atomics" !in line.substringAfter(':').trim().split(Regex("\\s+")) }

    fun supported(): Boolean = supported(runCatching { File("/proc/cpuinfo").readText() }.getOrNull())

    /** Whether the emulation can be relied on for this CPU: present in the build and not recorded as failed. */
    fun emulationUsable(emulationInBuild: Boolean, selfCheckFailed: Boolean): Boolean =
        emulationInBuild && !selfCheckFailed

    /** The gate. A no-atomics CPU is blocked only when the emulation cannot cover it. CPUs with atomics are
     *  never blocked (unchanged behaviour). `selfCheckFailed` comes from the marker; default false = allow the
     *  first attempt so the self-check can run. */
    fun blocks(cpuInfo: String?, selfCheckFailed: Boolean = false): Boolean =
        !supported(cpuInfo) && !emulationUsable(EMULATION_IN_BUILD, selfCheckFailed)

    @Suppress("UNUSED_PARAMETER")
    fun blocks(clientArch: String, cpuInfo: String?): Boolean = blocks(cpuInfo)

    /** Same rule at the very start of a launch (SessionActivity); only Steam mode is gated. */
    fun blocksStart(mode: String?, cpuInfo: String?, selfCheckFailed: Boolean = false): Boolean =
        (mode ?: "steam") == "steam" && blocks(cpuInfo, selfCheckFailed)

    /** The guest env line that tells the shim (lse_atomics.c) where to drop or clear the marker: the app's files dir,
     *  which the guest sees at the same path (as DD_LOG / DD_VENC_SOCKET). Only read on a CPU without atomics. */
    fun markerEnv(filesDir: File): String = "LSE_EMU_MARKER_DIR=" + filesDir.path

    /** Read the failure marker from the app's files dir (written by the guest). */
    fun selfCheckFailed(filesDir: File): Boolean = File(filesDir, EMU_FAIL_MARKER).exists()

    /** "Try the x86-64 client" is only honest advice when the ARM client genuinely cannot run here, i.e. a
     *  no-atomics CPU whose emulation is also unavailable. With a working CPU or working emulation, no. */
    fun suggestsX64(cpuInfo: String?): Boolean = supported(cpuInfo)

    fun suggestsX64(): Boolean = supported()

    const val FAILURE_CODE = "STEAM_CPU_UNSUPPORTED"
}
