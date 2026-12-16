package com.droiddeck.launcher.mblibrary

import android.content.Context
import android.util.Log
import com.droiddeck.launcher.frontend.Library
import java.io.File
import org.json.JSONObject

/**
 * Which game a launch started, written at launch (LIBRARY-SYNC-DESIGN s3.1): name, store, store id, Steam app id when it is a
 * Steam game, the front end's game id and the catalog id when the snapshot is already in memory. It goes into the session's
 * events.jsonl as a "game.identity" line, so the after-play sheet can ask about Epic/GOG/added games and every Send logs zip
 * names the game (ingest matches by it before the exe-name guesses).
 */
class LaunchIdentity(
    val name: String, val source: String, val storeId: String?, val steamAppId: Int?, val gameId: String, val catalogId: String?, val at: Long,
) {
    fun fields(): Map<String, Any?> = linkedMapOf(
        "name" to name, "source" to source, "storeId" to storeId, "steamAppId" to steamAppId, "gameId" to gameId, "catalogId" to catalogId, "at" to at,
    )

    fun json(): JSONObject = JSONObject().apply { fields().forEach { (k, v) -> put(k, v ?: JSONObject.NULL) } }

    companion object {
        fun of(o: JSONObject): LaunchIdentity? {
            val name = o.optString("name").takeUnless { o.isNull("name") || it.isBlank() } ?: return null
            return LaunchIdentity(
                name, o.optString("source", Library.SOURCE_STEAM), o.optString("storeId").takeUnless { o.isNull("storeId") || it.isEmpty() },
                if (o.isNull("steamAppId")) null else o.optInt("steamAppId", 0).takeIf { it > 0 },
                o.optString("gameId"), o.optString("catalogId").takeUnless { o.isNull("catalogId") || it.isEmpty() }, o.optLong("at"),
            )
        }
    }
}

object MbLaunchIdentity {
    const val EVENT = "game.identity"
    /** A launch's identity is written into the session that begins within this time of it (a cold start takes a few seconds). */
    const val FRESH_MS = 120_000L
    private const val FILE = "launch.json"

    fun of(game: Library.SteamGame, snapshot: Snapshot?, now: Long): LaunchIdentity {
        val steam = game.source == Library.SOURCE_STEAM && game.library != Library.ADDED && game.appId > 0
        val appId = if (steam) game.appId else null
        val catalog = snapshot?.let { s -> appId?.let { s.gameByAppId[it]?.id } ?: MbMatch.catalogIdFor(game.name, s) }
        return LaunchIdentity(game.name, game.source, game.storeId, appId, game.gameIdString, catalog, now)
    }

    fun save(dir: File, id: LaunchIdentity) {
        try {
            dir.mkdirs()
            val tmp = File(dir, "$FILE.part")
            tmp.writeText(id.json().toString())
            if (!tmp.renameTo(File(dir, FILE))) tmp.delete()
        } catch (e: Exception) {
            Log.w(MbSyncConfig.TAG, "launch identity not saved: ${e.javaClass.simpleName}: ${e.message}")
        }
    }

    /** The identity of a launch made just now, once: a later session (the desktop, another start) never takes an old one. */
    @Synchronized fun takeFresh(dir: File, now: Long): LaunchIdentity? {
        val f = File(dir, FILE)
        if (!f.isFile) return null
        val id = runCatching { LaunchIdentity.of(JSONObject(f.readText())) }.getOrNull()
        f.delete()
        return id?.takeIf { now - it.at in 0..FRESH_MS }
    }

    /** The last game.identity line of a session's events.jsonl. */
    fun lastIn(events: String): LaunchIdentity? = events.lineSequence().filter { it.contains("\"$EVENT\"") }
        .mapNotNull { line -> runCatching { JSONObject(line) }.getOrNull()?.takeIf { it.optString("event") == EVENT }?.let(LaunchIdentity::of) }
        .lastOrNull()

    fun libraryDir(context: Context) = File(context.applicationContext.filesDir, "malibridge-library")
}

/**
 * "A session ran, ask after it ends", kept on disk (commit, not apply): if Android kills the app during play the next start still
 * shows the sheet for that session's folder. Older than a day: dropped.
 */
class MbAfterPlayFlag(context: Context) {
    private val prefs = context.applicationContext.getSharedPreferences("malibridge_library", Context.MODE_PRIVATE)

    fun mark(dir: File?, now: Long) {
        prefs.edit().putString(KEY, dir?.path ?: "").putLong(AT, now).commit()
    }

    fun pending(): Boolean = prefs.contains(KEY)

    /** The session folder to ask about ("" when it was not known yet at mark time), once. */
    fun take(now: Long): String? {
        if (!prefs.contains(KEY)) return null
        val path = prefs.getString(KEY, null)
        val at = prefs.getLong(AT, 0L)
        prefs.edit().remove(KEY).remove(AT).commit()
        return path?.takeIf { now - at in 0..MAX_AGE_MS }
    }

    companion object {
        const val MAX_AGE_MS = 24 * 3600_000L
        private const val KEY = "afterPlayDir"
        private const val AT = "afterPlayAt"
    }
}
