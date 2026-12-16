package com.droiddeck.launcher.session

/**
 * LOGS-056 item 5: what the two heavy diagnostics switches ("Game debug logs", "Enhanced diagnostics for next session"; either one
 * = SessionPrefs.gameDebugLogsEffective) add beyond the Proton/Wine/DXVK set droiddeck-game-env gives them (apply_game_debug_logs:
 * +seh, +process, FEX's error lines). Off = nothing here at all, so the default path costs nothing.
 */
object HeavyDiagnostics {
    /** SENDLOGS P1: the bridge's GPU profiler with Mali's hardware counters (server_gpuprof.c, server_hwcnt.c): GPU time per
     *  command buffer and why the GPU is busy, every 5 s in vkbridge-server.log. Costs GPU time (timestamp queries per command
     *  buffer), so only behind the switches. Goes into the bridge's env block with the Performance setting's lines; a droiddeck-env
     *  line for the same key still wins (BridgeEnvPassthrough). */
    private val BRIDGE = mapOf("VKBRIDGE_GPU_PROF" to "counters")

    fun bridgeLines(on: Boolean): Map<String, String> = if (on) BRIDGE else emptyMap()

    /** session.log: where the profiler line in the bridge's block came from (it shows among the Performance setting's lines). */
    const val LOG_LINE = "bridge settings: VKBRIDGE_GPU_PROF=counters is from Game debug logs / Enhanced diagnostics (GPU profiler with " +
        "Mali's hardware counters, every 5 s in vkbridge-server.log; costs some GPU time)"

    /** The guest's trace lines the Enhanced switch turns on (gamescope frame/process tracing, the game lifecycle), pulled out of
     *  session.log into their own files for Send logs (the size plan may cut session.log's middle): file name to line prefix. */
    val TRACES = linkedMapOf(
        "frame-trace.log" to "DROIDDECK_FRAME_TRACE ",
        "process-trace.log" to "DROIDDECK_PROCESS_TRACE ",
        "game-lifecycle.log" to "DROIDDECK_DIAGNOSTICS event=game_",
    )
}
