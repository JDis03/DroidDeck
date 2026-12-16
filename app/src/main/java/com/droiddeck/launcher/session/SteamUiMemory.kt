package com.droiddeck.launcher.session

import android.content.Context

/**
 * Gives memory back from Steam's own UI while a game has focus (the guest helper droiddeck-ui-memory).
 *
 * On 7-8 GB phones the Steam client and its web helper keep 0.6-1.2 GB with the menu up and Android pages most of it out
 * once a game runs, which fills the swap the game then needs (Pixel 9a, NieR: swap full 60 s after the game start). The
 * helper tells the web helper to drop its caches 15 s after a game takes focus (DevTools Memory.simulatePressureNotification);
 * nothing is frozen, hidden or stopped, so the overlay and the return to Steam are unchanged.
 *
 * Switch: DD_STEAM_UI_MEMORY=off|measure|on in droiddeck-env, or the hidden pref steamUiMemory; the env file wins.
 *   off = the old behaviour (no helper), measure = log what the Steam stack holds per role (read-only), on = measure + the notification.
 */
internal object SteamUiMemory {
    enum class Mode(val key: String) { OFF("off"), MEASURE("measure"), ON("on") }

    /** measure until a device round proves the saving and that the overlay and the return to Steam are fine. */
    val DEFAULT_MODE = Mode.MEASURE
    const val ENV_KEY = "DD_STEAM_UI_MEMORY"
    const val GUEST_ENV = "DD_STEAM_UI_MEMORY"
    private const val PREF_KEY = "steamUiMemory"

    fun parseMode(text: String?): Mode? = Mode.values().firstOrNull { it.key == text?.trim()?.trim('"', '\'')?.lowercase() }

    fun envFileMode(text: String?): Mode? = text.orEmpty().lineSequence()
        .map { it.trim() }
        .filter { it.startsWith("$ENV_KEY=") }
        .lastOrNull()?.substringAfter('=')?.let(::parseMode)

    fun choose(envFile: String?, pref: String?): Pair<Mode, String> {
        envFileMode(envFile)?.let { return it to "$ENV_KEY in droiddeck-env" }
        parseMode(pref)?.let { return it to "pref $PREF_KEY" }
        return DEFAULT_MODE to "default"
    }

    fun mode(context: Context): Pair<Mode, String> = choose(
        SessionService.envSwitchFile(context)?.takeIf { it.isFile }?.let { runCatching { it.readText() }.getOrNull() },
        runCatching { context.getSharedPreferences("session", Context.MODE_PRIVATE).getString(PREF_KEY, null) }.getOrNull(),
    )

    /** The guest environment line, for Steam sessions only (the desktop has no gamescope focus to follow). */
    fun guestEnv(mode: Mode, steamSession: Boolean): String? = if (steamSession && mode != Mode.OFF) "$GUEST_ENV=${mode.key}" else null

    fun deviceLines(context: Context): List<Pair<String, String>> {
        val (mode, source) = mode(context)
        return listOf("Steam UI memory" to "${mode.key} (from $source); lines \"== ui-memory:\" in session.log")
    }
}
