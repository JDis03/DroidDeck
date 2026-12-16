package com.droiddeck.launcher.session

import android.content.Context

/**
 * The Performance setting (PERF-TOGGLE-DESIGN-20261112 sec 1, 2a, 5b A1/A2): a master switch and one row per bridge
 * performance feature, globally or for one game. What it decides goes to the bridge server as `VKBRIDGE_*` lines through
 * the same block of `<bridge cache dir>/env` that droiddeck-env's lines use (BridgeEnvPassthrough), so the server and,
 * through its switches (perf/perf-switches 189821b), the client read it at the next game start and log it in their
 * `perf-switches:` line (the overlay cap, a server-global switch, at the next session). Order of inputs: a droiddeck-env
 * line (tester) > this game's choice > the global choice > nothing.
 *
 * Master Off writes nothing at all (the rows are not read), so with Off the env file is exactly what it is today. The
 * master's default is the one constant [MASTER_DEFAULT]: On (the performance setting is on by default
 * for players); Auto (the A4 tuner) is not built, so there is no Auto value yet and On stands for it. "On" turns on the features marked [Feature.inAll]
 * (no fps loss known), a row's own On/Off beats it. Present wait (P5, Portal -25% fps) is never in "All" and is only
 * shown and used in a debuggable build (design Q2). CPU waits (P4) is not a row: the bridge does not carry its client
 * switches through the env file yet (189821b keeps slots for them), so a row would do nothing.
 */
object PerfSwitches {
    const val MASTER_OFF = "off"
    const val MASTER_ON = "on"
    /** On by default for players (Auto is not built; On stands for it). Off stays one tap away. */
    const val MASTER_DEFAULT = MASTER_ON

    const val ON = "on"
    const val OFF = "off"
    /** A row without its own value follows the master. */
    const val FOLLOW = "follow"

    class Feature(
        val id: String,
        /** Part of the master's "On" (no fps loss known on any device). */
        val inAll: Boolean,
        val on: Map<String, String>,
        val off: Map<String, String>,
        /** Shown and used in a player (not debuggable) build. */
        val playerBuild: Boolean,
    )

    /** P2: the frame pacer, lower input lag in GPU-bound DXVK games; engages only when the GPU is the limit (pacer.c). */
    val PACER = Feature("pacer", inAll = true, on = mapOf("VKBRIDGE_PACER" to "1"), off = mapOf("VKBRIDGE_PACER" to "0"), playerBuild = true)
    /** P1: Steam's performance overlay (mangoapp) draws at most 12 frames a second (server, perf/hudcost a2e62b8; 0 = off). */
    val HUD_CAP = Feature("hud_cap", inAll = true, on = mapOf("VKBRIDGE_HUD_FPS" to "12"), off = mapOf("VKBRIDGE_HUD_FPS" to "0"), playerBuild = true)
    /** P5: present wait for DXVK, lower lag that can cost fps (Portal -25%): never in "All", testers only. */
    val PRESENT_WAIT = Feature("present_wait", inAll = false, on = mapOf("VKBRIDGE_PRESENT_WAIT" to "1"),
        off = mapOf("VKBRIDGE_PRESENT_WAIT" to "0"), playerBuild = false)

    val FEATURES = listOf(HUD_CAP, PACER, PRESENT_WAIT)

    fun shown(debuggable: Boolean): List<Feature> = FEATURES.filter { debuggable || it.playerBuild }

    data class Choice(val master: String = MASTER_DEFAULT, val rows: Map<String, String> = emptyMap())

    /**
     * The bridge lines for a session of [appId] (null: no one game). A game with its own choice takes its master, and its
     * own rows over the global rows; any other game takes [global].
     */
    fun settings(global: Choice, perGame: Map<String, Choice>, appId: String?, debuggable: Boolean): Map<String, String> {
        val own = appId?.let { perGame[sessionKey(it)] }
        val choice = if (own == null) global else Choice(own.master, global.rows + own.rows)
        if (choice.master != MASTER_ON) return emptyMap()
        val out = LinkedHashMap<String, String>()
        for (f in shown(debuggable)) {
            when (choice.rows[f.id] ?: FOLLOW) {
                ON -> out.putAll(f.on)
                OFF -> out.putAll(f.off)
                else -> if (f.inAll) out.putAll(f.on)
            }
        }
        return out
    }

    /**
     * The key a game's choice is kept under: its profile key (Library.SteamGame.profileKey). A session started for a Steam
     * shortcut (an added game) carries its 64-bit game id (appid << 32 | 0x02000000), whose top half is that key.
     */
    fun sessionKey(gameId: String): String {
        val id = gameId.trim().toULongOrNull() ?: return gameId.trim()
        return if (id >= (1UL shl 32)) (id shr 32).toString() else id.toString()
    }

    // ---- stored form: "master=on;pacer=off" ----

    fun encode(c: Choice): String =
        (listOf("master=${c.master}") + FEATURES.mapNotNull { f -> c.rows[f.id]?.takeIf { it == ON || it == OFF }?.let { "${f.id}=$it" } })
            .joinToString(";")

    /** null for no stored choice; unknown keys and values are dropped (a bad master is the default). */
    fun decode(text: String?): Choice? {
        if (text.isNullOrBlank()) return null
        val parts = text.split(';').mapNotNull { p -> p.split('=', limit = 2).takeIf { it.size == 2 }?.let { it[0].trim() to it[1].trim() } }.toMap()
        val master = parts["master"]?.takeIf { it == MASTER_ON || it == MASTER_OFF } ?: MASTER_DEFAULT
        val rows = FEATURES.mapNotNull { f -> parts[f.id]?.takeIf { it == ON || it == OFF }?.let { f.id to it } }.toMap()
        return Choice(master, rows)
    }

    private const val PREFS = "perf-switches"
    private const val GLOBAL_KEY = "global"
    private const val GAME_PREFIX = "game."

    private fun prefs(context: Context) = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)

    fun global(context: Context): Choice = decode(prefs(context).getString(GLOBAL_KEY, null)) ?: Choice()

    fun setGlobal(context: Context, c: Choice) { prefs(context).edit().putString(GLOBAL_KEY, encode(c)).apply() }

    /** This game's own choice, or null when it follows the global one. */
    fun game(context: Context, appId: String): Choice? = decode(prefs(context).getString(GAME_PREFIX + appId, null))

    /** null: the game follows the global choice again. */
    fun setGame(context: Context, appId: String, c: Choice?) {
        prefs(context).edit().apply { if (c == null) remove(GAME_PREFIX + appId) else putString(GAME_PREFIX + appId, encode(c)) }.apply()
    }

    fun perGame(context: Context): Map<String, Choice> =
        prefs(context).all.mapNotNull { (k, v) ->
            if (!k.startsWith(GAME_PREFIX) || v !is String) null else decode(v)?.let { k.removePrefix(GAME_PREFIX) to it }
        }.toMap()

    /** The lines for this session (the session's game, if it was started for one). */
    fun settings(context: Context, appId: String?, debuggable: Boolean): Map<String, String> =
        settings(global(context), perGame(context), appId?.takeIf { it.isNotBlank() }, debuggable)
}
