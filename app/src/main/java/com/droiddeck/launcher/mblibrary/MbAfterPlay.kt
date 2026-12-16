package com.droiddeck.launcher.mblibrary

import com.droiddeck.launcher.frontend.Library
import java.io.File

/** What a finished session already recorded (vkbridge-frames-<pid>.txt, events.jsonl); nothing here runs during play. */
object MbAfterPlay {
    const val STEAM_CLIENT_APP = 769
    // A Witcher 3 log: mangoapp (the HUD) presents with the game and more often (91725 vs Witcher 3's 88350), so it was taken as the game.
    private val NOT_GAME = Regex("^(steam|steamwebhelper|wine.*|explorer|services|gamescope|pressure-vessel|bwrap|sh|bash|mango.*|xwayland|gldriverquery).*", RegexOption.IGNORE_CASE)
    private val KV = Regex("""(\S+?)=(\S+)""")
    val BUCKET_KEYS = listOf("<10", "10-20", "20-30", "30-45", "45-60", "60+")

    class Measured(val comm: String, val presents: Int, val fpsP50: Double, val seconds: Double, val hitches: Int, val buckets: IntArray)

    private fun parseLine(line: String): Measured? {
        val map = KV.findAll(line).associate { it.groupValues[1] to it.groupValues[2] }
        val comm = map["comm"] ?: return null
        val presents = map["presents"]?.toIntOrNull() ?: return null
        val fps = map["fps_p50"]?.toDoubleOrNull() ?: return null
        val first = map["t_first"]?.toDoubleOrNull() ?: return null
        val last = map["t_last"]?.toDoubleOrNull() ?: return null
        // Frames of 100 ms or more: hitch100 already counts the ones of 1 s or more (MaliBridge client/frames.c:121-122), so they are
        // not added again (that log: 153 + 21 was shown as 174, and mangoapp's 208 + 40 as 248).
        val hitches = maxOf(map["hitch100"]?.toIntOrNull() ?: 0, map["hitch1000"]?.toIntOrNull() ?: 0)
        val raw = map["fps_seconds"].orEmpty().split(',').associate { it.substringBefore(':') to (it.substringAfter(':', "0").toIntOrNull() ?: 0) }
        return Measured(comm, presents, fps, last - first, hitches, IntArray(BUCKET_KEYS.size) { raw[BUCKET_KEYS[it]] ?: 0 })
    }

    /** The game's own line: most frames among the processes that are not the Steam client or the session's helpers. */
    fun bestGame(lines: List<String>): Measured? = lines.mapNotNull(::parseLine)
        .filter { !NOT_GAME.containsMatchIn(it.comm) && it.presents > 300 && it.seconds >= 60.0 }
        .maxByOrNull { it.presents }

    /** The last game in focus in a session's events, not the Steam client window. */
    fun focusedGame(events: String): Int? = Regex(""""focusedApp":(\d+)""").findAll(events)
        .mapNotNull { it.groupValues[1].toIntOrNull() }.lastOrNull { it != STEAM_CLIENT_APP && it != 0 }

    /** The game the sheet asks about, what the session measured, and the per-game key its settings live under. */
    class Found(val game: ReportGame, val measured: Measured, val profileKey: String?)

    private fun frameLines(dir: File): List<String> =
        dir.listFiles { f -> f.name.startsWith("vkbridge-frames-") && f.name.endsWith(".txt") }.orEmpty()
            .flatMap { f -> try { f.readLines() } catch (e: Exception) { android.util.Log.w(MbSyncConfig.TAG, "after-play: ${f.name} unreadable: ${e.javaClass.simpleName}"); emptyList() } }

    /**
     * A Steam game from the focused app as before; any other game (Epic, GOG, added) from the game.identity line the launch wrote
     * into events.jsonl, matched to the catalog by its name. Neither: no sheet.
     */
    fun resolve(dir: File, steamGames: List<Library.SteamGame>, snap: Snapshot?): Found? {
        val measured = bestGame(frameLines(dir)) ?: return null
        val events = File(dir, "events.jsonl").let { f -> if (f.isFile) runCatching { f.readText() }.getOrDefault("") else "" }
        val focused = focusedGame(events)
        val steam = focused?.let { a -> steamGames.firstOrNull { it.appId == a && it.source == Library.SOURCE_STEAM } }
        if (steam != null) {
            val catalog = snap?.gameByAppId?.get(steam.appId)?.id ?: snap?.let { MbMatch.catalogIdFor(steam.name, it) }
            return Found(ReportGame(catalog, steam.appId, steam.name, Library.SOURCE_STEAM), measured, steam.profileKey)
        }
        val id = MbLaunchIdentity.lastIn(events) ?: return null
        val catalog = id.catalogId ?: id.steamAppId?.let { snap?.gameByAppId?.get(it)?.id } ?: snap?.let { MbMatch.catalogIdFor(id.name, it) }
        val profile = steamGames.firstOrNull { it.gameIdString == id.gameId }?.profileKey
        return Found(ReportGame(catalog, id.steamAppId, id.name, id.source), measured, profile)
    }

    private val MODE = Regex("""(?m)^Mode: (safe|performance)\b""")

    /** The MaliBridge mode the session ran in, from the first line of its malibridge-report.md. */
    fun modeIn(report: String): String? = MODE.find(report)?.groupValues?.get(1)

    fun fromDir(dir: File): Pair<Int, Measured>? {
        val lines = dir.listFiles { f -> f.name.startsWith("vkbridge-frames-") && f.name.endsWith(".txt") }.orEmpty()
            .flatMap { runCatching { it.readLines() }.getOrDefault(emptyList()) }
        val measured = bestGame(lines) ?: return null
        val game = runCatching { File(dir, "events.jsonl").readText() }.getOrNull()?.let(::focusedGame) ?: return null
        return game to measured
    }
}
