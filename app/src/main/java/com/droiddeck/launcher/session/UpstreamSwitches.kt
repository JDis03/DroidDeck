package com.droiddeck.launcher.session

import android.content.Context

/**
 * MaliBridge: DroidDeck behaviour merged from upstream that changes what a working device does stays OFF until it is
 * measured on our line. Each one is turned on with `DD_UPSTREAM_<NAME>=1` in droiddeck-env
 * (the device switch file), and every session logs which are on: [line].
 * Settings that upstream flipped to a new default keep MaliBridge's old default instead (SessionPrefs: pace cores,
 * zero-copy presentation, Steam GPU compositing, shader pre-caching, the Linear filter); they are listed in [line] too.
 */
object UpstreamSwitches {
    /** #2717: Steam's frame limits follow the panel's mode, not a per-app frame rate override (Game Mode FPS). */
    const val STEAM_LIMITS_PANEL = "DD_UPSTREAM_STEAM_LIMITS_PANEL"

    /** Upstream's content-rate panel mode (ContentCadence): a steady game rate picks a lower panel mode. Bright Memory DX11 on a G720 tablet
     *  (steady 24-27 fps) ran the 120 Hz panel at 30 Hz and lost ~1 fps against test85; off until measured on our line. */
    const val CONTENT_CADENCE = "DD_UPSTREAM_CONTENT_CADENCE"

    /** The steady content rate the output pacing gets: none while the content-rate panel mode is held back (test85's pacing). */
    fun steadyRate(cadenceRate: Int, on: Boolean): Int = if (on) cadenceRate else 0

    internal fun parse(text: String?): Map<String, String> = text.orEmpty().lineSequence()
        .map { it.trim() }
        .filter { it.startsWith("DD_UPSTREAM_") && it.contains('=') }
        .associate { it.substringBefore('=').trim() to it.substringAfter('=').trim() }

    private fun switches(context: Context): Map<String, String> = parse(
        SessionService.envSwitchFile(context)?.takeIf { it.isFile }?.let { runCatching { it.readText() }.getOrNull() })

    fun on(context: Context, name: String): Boolean = switches(context)[name] == "1"

    /** One session-log line: each held-back upstream behaviour and whether it is on. */
    fun line(context: Context): String {
        val s = switches(context)
        fun sw(name: String) = if (s[name] == "1") "on ($name=1)" else "off ($name=1 turns it on)"
        fun pref(on: Boolean) = if (on) "on (setting)" else "off (MaliBridge default)"
        return "upstream behaviour held back on MaliBridge: Steam frame limits follow the panel ${sw(STEAM_LIMITS_PANEL)}; " +
            "panel mode follows a steady game rate ${sw(CONTENT_CADENCE)}; " +
            "pace cores ${pref(SessionPrefs.paceCores(context))}; " +
            "Steam GPU compositing ${pref(SessionPrefs.steamGpuCompositing(context))}; " +
            "guest scripts: tabtip off, DLL override merge, Steam UI ANGLE on the bridge, automatic memory " +
            "(DD_UPSTREAM_TABTIP_OFF / DD_UPSTREAM_DLL_OVERRIDE_MERGE / DD_UPSTREAM_CEF_ANGLE / DD_ZRAM_PRESSURE=1 turn them on)"
    }
}
