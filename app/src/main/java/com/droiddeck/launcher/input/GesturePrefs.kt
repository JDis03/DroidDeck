package com.droiddeck.launcher.input

import android.content.Context

object GesturePrefs {
    private fun prefs(context: Context) = context.getSharedPreferences("touch_gestures", Context.MODE_PRIVATE)

    fun hasOverride(context: Context, game: String): Boolean = prefs(context).contains("game.$game")

    /**
     * [knownTouchGame]: the known-games table marks [game] "touchUnderLock". In a game where fingers stay touches under
     * the pointer lock (TouchGestureConfig.touchUnderLock) a still finger is a left press at once (hold "none", as on a
     * Deck) unless the player chose another hold: an all-games hold other than the default, or one saved for the game
     * while its Relative mouse is not Off.
     */
    fun read(context: Context, game: String? = null, knownTouchGame: Boolean = false): TouchGestureConfig {
        val config = readSavedFor(context, game)
        if (game == null || !TouchGestureConfig.touchUnderLock(config.relativeMouseMode, knownTouchGame)) return config
        if (config.directHoldBehavior != TouchGestureConfig.MOUSE_BEHAVIOR_CLICK) return config
        val chosenForGame = game != null && hasOverride(context, game) &&
            config.relativeMouseMode != TouchGestureConfig.RELATIVE_MOUSE_OFF
        return if (chosenForGame) config else config.copy(directHoldBehavior = TouchGestureConfig.MOUSE_BEHAVIOR_NONE)
    }

    /** What is saved for [game] (or for all games), without the touch-under-lock hold. */
    fun readSavedFor(context: Context, game: String?): TouchGestureConfig {
        val p = prefs(context)
        // a game of a session without Steam ("program:<program>#<id>", NoSteamLaunch.sessionGameKey) without its own override
        // keeps what was saved for its program before the key had the id (GH #50), until one is saved for it
        val own = game?.let { p.getString("game.$it", null) ?: it.substringBefore('#', "").takeIf(String::isNotEmpty)?.let { old -> p.getString("game.$old", null) } }
        val json = own ?: p.getString("default", null)
        val config = if (json == null) TouchGestureConfig() else TouchGestureConfig.fromJson(json)
        // Nexus: WoW Forever (Battle.net's session, with or without "#WoWF") keeps Relative mouse Off until the player saves
        // a choice for it, so a drag stays a touch and does not turn the camera; the game is not in known-games.json.
        return if (own == null && nexusWow(game)) config.copy(relativeMouseMode = TouchGestureConfig.RELATIVE_MOUSE_OFF) else config
    }

    private val NEXUS_WOW_KEY = "program:" + com.droiddeck.launcher.runtime.BattleNet.PROGRAM

    internal fun nexusWow(game: String?): Boolean =
        com.droiddeck.launcher.core.Nexus.on && game != null && (game == NEXUS_WOW_KEY || game.startsWith("$NEXUS_WOW_KEY#"))

    fun save(context: Context, game: String?, config: TouchGestureConfig) {
        prefs(context).edit().putString(game?.let { "game.$it" } ?: "default", config.toJson()).apply()
    }

    fun clear(context: Context, game: String?) {
        prefs(context).edit().remove(game?.let { "game.$it" } ?: "default").apply()
    }
}
