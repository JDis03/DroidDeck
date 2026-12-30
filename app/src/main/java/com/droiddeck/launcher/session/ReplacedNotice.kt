package com.droiddeck.launcher.session

import android.content.Context
import android.util.Log
import com.droiddeck.launcher.R
import com.droiddeck.launcher.runtime.LinuxRuntime
import org.json.JSONObject
import java.io.File

/**
 * pick508 (ledger 508): the app tells the player when it uses something other than what he picked (a Proton, a DXVK or VKD3D
 * build, a Direct3D feature level). One record per change in replaced.json (the compat folder, shared with the guest scripts:
 * steam-compatibility and droiddeck-game-env write the same file), so a change is told once, not at every start:
 * a Toast at the next launch (the guest's compat-notice of kind "replaced", or [pendingToasts] for what the app itself replaced),
 * a standing line on the game's Components page until the player changes the pick or dismisses it, and one session.log line.
 * Nothing here changes a pick; it only says what happened.
 */
object ReplacedNotice {
    private const val TAG = "ReplacedNotice"
    private const val FILE = "root/.local/share/droiddeck-compat/replaced.json"

    /** `app` is a game id, "*" for every game, "0" for the default or "proton:<id>" for one Proton's own DXVK pick. */
    data class Note(
        val app: String,
        val title: String,
        val what: String,
        val pick: String,
        val to: String,
        val reason: String,
        val more: Int = 0,
        val detail: String = "",
    )

    /** The guest's compat-notice of kind "replaced", or null for any other note or an incomplete one. */
    fun parse(text: String): Note? {
        val o = runCatching { JSONObject(text) }.getOrNull() ?: return null
        if (o.optString("kind") != "replaced") return null
        val pick = o.optString("from")
        val to = o.optString("to")
        val app = o.optString("app")
        if (pick.isEmpty() || to.isEmpty() || app.isEmpty()) return null
        return Note(app, o.optString("title").ifEmpty { app }, o.optString("what").ifEmpty { "proton" }, pick, to,
            o.optString("reason"), o.optInt("more", 0), o.optString("detail"))
    }

    fun messageId(note: Note): Int = when (note.what) {
        "featurelevel" -> if (note.reason == "kept") R.string.compat_replaced_feature_level_kept else R.string.compat_replaced_feature_level
        "dxvk", "vkd3d" -> when (note.reason) {
            "powervr" -> R.string.compat_replaced_powervr
            "gpu_ceiling_warn" -> R.string.compat_replaced_layer_warn
            "not_installed", "removed" -> R.string.compat_replaced_layer_missing
            else -> if (note.app.startsWith("proton:")) R.string.compat_replaced_layer_update else R.string.compat_replaced_layer
        }
        else -> when (note.reason) {
            "removed" -> R.string.compat_replaced_removed
            "not_installed" -> R.string.compat_replaced_missing
            "unvalidated" -> R.string.compat_replaced_unvalidated
            "pipeline_library" -> R.string.compat_replaced_pipeline
            "prefix" -> R.string.compat_replaced_prefix
            "prefix_back" -> R.string.compat_replaced_prefix_back
            else -> R.string.compat_replaced_proton
        }
    }

    private fun label(note: Note) = when (note.what) {
        "dxvk" -> if (note.pick.startsWith("the ")) note.pick else "DXVK ${note.pick}"
        "vkd3d" -> "VKD3D-Proton ${note.pick}"
        else -> note.pick
    }

    /** The sentence for a note (Toast and standing line). */
    fun text(context: Context, note: Note): String {
        val who = note.title.ifEmpty { if (note.app == "*" || note.app.startsWith("proton:")) context.getString(R.string.compat_replaced_all_games) else note.app }
        val gpu = note.detail.ifEmpty { context.getString(R.string.compat_replaced_gpu_limit) }
        val body = when (messageId(note)) {
            R.string.compat_replaced_layer, R.string.compat_replaced_layer_update, R.string.compat_replaced_layer_warn ->
                context.getString(messageId(note), who, label(note), gpu, note.to)
            R.string.compat_replaced_layer_missing -> context.getString(messageId(note), who, label(note), "", note.to)
            R.string.compat_replaced_powervr, R.string.compat_replaced_feature_level, R.string.compat_replaced_feature_level_kept ->
                context.getString(messageId(note), who, note.pick, note.to)
            R.string.compat_replaced_pipeline -> context.getString(messageId(note), who, note.pick)
            else -> context.getString(messageId(note), who, note.pick, note.to)
        }
        return if (note.more > 0) context.getString(R.string.compat_replaced_more, body, note.more) else body
    }

    // --- the record file (pure functions on its JSON, for the tests) ------------------------------------------------

    private fun games(root: JSONObject): JSONObject {
        if (root.optInt("version", 0) != 1) root.put("version", 1)
        return root.optJSONObject("games") ?: JSONObject().also { root.put("games", it) }
    }

    /** True when this change is new for that game and kind (it is then stored, not dismissed, with [told] as given). */
    fun record(root: JSONObject, note: Note, now: Long, told: Boolean): Boolean {
        val kinds = games(root).optJSONObject(note.app) ?: JSONObject().also { games(root).put(note.app, it) }
        val old = kinds.optJSONObject(note.what)
        if (old != null && old.optString("pick") == note.pick && old.optString("to") == note.to && old.optString("reason") == note.reason) return false
        kinds.put(note.what, JSONObject().put("pick", note.pick).put("to", note.to).put("reason", note.reason).put("title", note.title)
            .put("detail", note.detail).put("at", now).put("told", told).put("dismissed", false))
        return true
    }

    private fun notes(root: JSONObject, app: String?, keep: (JSONObject) -> Boolean): List<Note> {
        val all = root.optJSONObject("games") ?: return emptyList()
        val out = mutableListOf<Note>()
        for (id in all.keys()) {
            if (app != null && id != app) continue
            val kinds = all.optJSONObject(id) ?: continue
            for (what in kinds.keys()) {
                val e = kinds.optJSONObject(what) ?: continue
                if (keep(e)) out += Note(id, e.optString("title"), what, e.optString("pick"), e.optString("to"), e.optString("reason"), 0, e.optString("detail"))
            }
        }
        return out
    }

    /** What is told on the game's page: every change for this id that was not dismissed. */
    fun standing(root: JSONObject, app: String): List<Note> = notes(root, app) { !it.optBoolean("dismissed") }

    /** The changes no Toast told yet. */
    fun untold(root: JSONObject): List<Note> = notes(root, null) { !it.optBoolean("told") && !it.optBoolean("dismissed") }

    fun markTold(root: JSONObject) {
        val all = root.optJSONObject("games") ?: return
        for (id in all.keys()) {
            val kinds = all.optJSONObject(id) ?: continue
            for (what in kinds.keys()) kinds.optJSONObject(what)?.put("told", true)
        }
    }

    fun dismiss(root: JSONObject, app: String, what: String) {
        root.optJSONObject("games")?.optJSONObject(app)?.optJSONObject(what)?.put("dismissed", true)
    }

    /** The player picked something else for this game and kind: the line no longer applies. */
    fun pickChanged(root: JSONObject, app: String, what: String) {
        val kinds = root.optJSONObject("games")?.optJSONObject(app) ?: return
        kinds.remove(what)
        if (kinds.length() == 0) root.optJSONObject("games")?.remove(app)
    }

    // --- the file ------------------------------------------------------------------------------------------------

    private fun file(context: Context) = File(LinuxRuntime.rootDir(context), FILE)

    fun load(context: Context): JSONObject = runCatching { JSONObject(file(context).readText()) }.getOrDefault(JSONObject())

    private fun save(context: Context, root: JSONObject) {
        val f = file(context)
        runCatching {
            f.parentFile?.mkdirs()
            val staged = File(f.parentFile, "replaced.json.staged")
            staged.writeText(root.toString())
            if (!staged.renameTo(f)) throw java.io.IOException("rename failed")
        }.onFailure { Log.w(TAG, "replaced.json not written", it) }
    }

    /** The app replaced a pick itself (the DXVK guard): stores the change, once, for the next launch's Toast. True when new. */
    @Synchronized
    fun recordLocal(context: Context, note: Note): Boolean {
        val root = load(context)
        val added = record(root, note, System.currentTimeMillis(), told = false)
        if (added) save(context, root)
        return added
    }

    /** The changes the app made on its own that no Toast told yet; they count as told after this. */
    @Synchronized
    fun pendingToasts(context: Context): List<Note> {
        val root = load(context)
        val waiting = untold(root)
        if (waiting.isNotEmpty()) {
            markTold(root)
            save(context, root)
        }
        return waiting
    }

    @Synchronized
    fun dismiss(context: Context, app: String, what: String) {
        val root = load(context)
        dismiss(root, app, what)
        save(context, root)
    }

    @Synchronized
    fun pickChanged(context: Context, app: String, what: String) {
        val root = load(context)
        if (root.optJSONObject("games")?.optJSONObject(app)?.has(what) != true) return
        pickChanged(root, app, what)
        save(context, root)
    }
}
