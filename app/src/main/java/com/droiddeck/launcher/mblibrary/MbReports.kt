package com.droiddeck.launcher.mblibrary

import android.util.Log
import java.io.File
import java.io.IOException
import java.text.Normalizer
import java.util.UUID
import org.json.JSONArray
import org.json.JSONObject

/** The game a report is about: a catalog id when the snapshot knows it, else the Steam app id, else its name. */
class ReportGame(val catalogId: String?, val steamAppId: Int?, val name: String, val source: String)

class ReportDevice(val catalogId: String?, val name: String, val gpuModel: String?, val driver: String?)

/**
 * The after-play report, in the site's wire format (POST /v1/report): id (the phone's UUID,
 * the server's dedup key), game {id, name, appid}, device {model, id, gpuModel, driver}, measured (what the frames file recorded),
 * score 1-10, settings {proton, mode, resolution, launchOptions}, note, proof {sendlogs}. The server keeps the score itself (shown as
 * N/10 on the site and in this tab) and a rating word beside it.
 * What it carries is exactly what library_report_info names. No Steam name or account; the install id goes only in the
 * X-MB-Install header (the server keeps a hash of it), never in the body.
 */
object MbReportPayload {
    const val NOTE_MAX = 500
    private val OUTSIDE_GAME = Regex("^[a-z0-9][a-z0-9-]{0,79}$")

    fun gameId(g: ReportGame): String = g.catalogId?.takeIf { OUTSIDE_GAME.matches(it) }
        ?: g.steamAppId?.takeIf { it > 0 }?.let { "steam-$it" }
        ?: customGameId(g.name)

    /** The site's customGameId (report-input.ts), so the queue groups typed-in and app-sent names the same way. */
    fun customGameId(name: String): String {
        val slug = Normalizer.normalize(name.lowercase(), Normalizer.Form.NFKD).replace(Regex("[\u0300-\u036f]"), "")
            .replace(Regex("[^a-z0-9]+"), "-").trim('-').take(60).trimEnd('-')
        if (slug.isNotEmpty()) return "custom-$slug"
        var h = 5381L
        name.trim().codePoints().forEach { cp -> h = ((h * 33) xor cp.toLong()) and 0xFFFFFFFFL }
        return "custom-" + java.lang.Long.toString(h, 36)
    }

    /** One line of plain text, like the logs worker's clean(): no control characters, mentions or markdown. */
    fun clean(s: String, max: Int = NOTE_MAX): String = s.replace(Regex("[\u0000-\u001f\u007f]"), " ").replace("@", "@\u200b")
        .replace(Regex("[`*_~|<>\\[\\]]"), "").trim().take(max).trim()

    /** The site's LIMITS.field: launch options longer than this are cut. */
    const val LAUNCH_MAX = 200
    /** Paths that can name the player (shared storage, a home folder, a Windows user folder) up to the next space or quote. */
    private val PERSONAL_PATH = Regex("""(?:/storage/|/sdcard|/home/|/data/user/|/data/data/|/mnt/|[A-Za-z]:\\Users\\)[^\s"']*""")

    /**
     * The game's launch options as sent (results record the launch options the player used): the whole Steam field,
     * env words included, on one line, personal paths as "(path)", at most [LAUNCH_MAX] characters; none = null. No markdown
     * stripping (unlike the note): the words are meant to be copied back exactly.
     */
    fun launchOptions(raw: String?): String? {
        val one = raw?.replace(Regex("[\u0000-\u001f\u007f]"), " ")?.replace(Regex(" {2,}"), " ")?.trim() ?: return null
        return PERSONAL_PATH.replace(one, "(path)").take(LAUNCH_MAX).trim().ifEmpty { null }
    }

    private fun round1(d: Double) = Math.round(d * 10) / 10.0

    fun build(
        id: String, game: ReportGame, device: ReportDevice, version: String, m: MbAfterPlay.Measured, score: Int, note: String,
        proton: String?, mode: String?, code: String?, launchOptions: String? = null,
    ): JSONObject {
        val settings = JSONObject()
            .put("proton", proton?.takeIf { it.isNotBlank() }?.take(200) ?: JSONObject.NULL)
            .put("mode", mode?.takeIf { it == "safe" || it == "performance" } ?: JSONObject.NULL)
            .put("resolution", JSONObject.NULL)
            .put("launchOptions", this.launchOptions(launchOptions) ?: JSONObject.NULL)
        return JSONObject()
            .put("id", id)
            .put("game", JSONObject().put("id", gameId(game)).put("name", game.name.take(120)).put("appid", game.steamAppId?.takeIf { it > 0 } ?: JSONObject.NULL))
            .put("device", JSONObject().put("model", device.name.take(80)).put("id", device.catalogId ?: JSONObject.NULL)
                .put("gpuModel", device.gpuModel ?: JSONObject.NULL).put("driver", device.driver ?: JSONObject.NULL))
            .put("measured", JSONObject().put("fpsP50", round1(m.fpsP50)).put("seconds", m.seconds.toLong()).put("hitches", m.hitches)
                .put("buckets", JSONArray().apply { m.buckets.forEach { put(it) } }))
            .put("score", score.coerceIn(1, 10))
            .put("settings", settings)
            .put("note", clean(note))
            .put("proof", JSONObject().apply { code?.let { put("sendlogs", it) } })
    }

}

/** Where a report's log code stands: the Send logs upload gave one, failed, or has not finished. */
sealed class LogProof {
    class Code(val code: String) : LogProof()
    object Failed : LogProof()
    object Pending : LogProof()
}

enum class OutState { WAITING, WAITING_FOR_LOG, SENT, REFUSED }

class OutEntry(
    val id: String, val createdAt: Long, val payload: JSONObject, val state: OutState, val attempts: Int, val nextAt: Long,
    val lastError: String?, val logAskedAt: Long,
    /** Why a report that waited for its log went without the code (kept after it is sent; logged and in library-sync.json). */
    val proofNote: String? = null,
) {
    fun json(): JSONObject = JSONObject().put("id", id).put("createdAt", createdAt).put("state", state.name).put("attempts", attempts)
        .put("nextAt", nextAt).put("lastError", lastError ?: JSONObject.NULL).put("logAskedAt", logAskedAt).put("proofNote", proofNote ?: JSONObject.NULL).put("payload", payload)

    fun with(
        state: OutState = this.state, attempts: Int = this.attempts, nextAt: Long = this.nextAt, lastError: String? = this.lastError,
        payload: JSONObject = this.payload, proofNote: String? = this.proofNote,
    ) = OutEntry(id, createdAt, payload, state, attempts, nextAt, lastError, logAskedAt, proofNote)

    companion object {
        fun of(o: JSONObject) = OutEntry(
            o.getString("id"), o.getLong("createdAt"), o.getJSONObject("payload"), OutState.valueOf(o.getString("state")), o.optInt("attempts"),
            o.optLong("nextAt"), o.optString("lastError").takeUnless { o.isNull("lastError") || it.isEmpty() }, o.optLong("logAskedAt"),
            o.optString("proofNote").takeUnless { o.isNull("proofNote") || it.isEmpty() },
        )
    }
}

/**
 * The report outbox (filesDir/malibridge-library/outbox.json). Sent on tab open, after a session ends and right after Send, never
 * during play. 4xx = refused, kept with the reason, not retried; 5xx, 408, 429 and no reply = retried after 1 h, 6 h, then 24 h.
 * At most 20 kept and 30 days: an unsent one dropped by either is counted, and the tab says so.
 */
class MbOutbox(private val file: File, private val clock: () -> Long = System::currentTimeMillis) {
    var problem: String? = null
        private set

    private class Box(val entries: MutableList<OutEntry>, var dropped: Int)

    private fun read(): Box {
        if (!file.isFile) return Box(ArrayList(), 0)
        return try {
            val o = JSONObject(file.readText())
            val a = o.optJSONArray("entries") ?: JSONArray()
            Box(MutableList(a.length()) { OutEntry.of(a.getJSONObject(it)) }, o.optInt("dropped"))
        } catch (e: Exception) {
            // kept aside, not deleted, and said: the reports in it are not lost silently
            val aside = File(file.parentFile, file.name + ".bad-" + clock())
            file.renameTo(aside)
            problem = "report outbox unreadable (${e.javaClass.simpleName}), kept as ${aside.name}"
            Log.w(MbSyncConfig.TAG, problem!!)
            Box(ArrayList(), 0)
        }
    }

    private fun write(b: Box) {
        try {
            file.parentFile?.mkdirs()
            val tmp = File(file.parentFile, file.name + ".part")
            tmp.writeText(JSONObject().put("entries", JSONArray().apply { b.entries.forEach { put(it.json()) } }).put("dropped", b.dropped).toString())
            if (!tmp.renameTo(file)) throw IOException("rename failed")
        } catch (e: Exception) {
            problem = "report outbox not saved: ${e.javaClass.simpleName}: ${e.message}"
            Log.w(MbSyncConfig.TAG, problem!!)
        }
    }

    private fun trim(b: Box, now: Long) {
        val old = now - MAX_AGE_MS
        b.entries.removeAll { e ->
            val gone = e.createdAt < old
            if (gone && e.state != OutState.SENT && e.state != OutState.REFUSED) b.dropped++
            gone
        }
        while (b.entries.size > MAX_KEPT) {
            val done = b.entries.firstOrNull { it.state == OutState.SENT || it.state == OutState.REFUSED }
            if (done != null) b.entries.remove(done) else { b.entries.removeAt(0); b.dropped++ }
        }
    }

    @Synchronized fun entries(): List<OutEntry> = read().entries.toList()

    @Synchronized fun add(payload: JSONObject, waitForLog: Boolean): OutEntry {
        problem = null
        val now = clock()
        val b = read()
        // a new id per report, kept through every retry: the server's dedup key (INSERT OR IGNORE)
        val id = UUID.randomUUID().toString()
        val e = OutEntry(id, now, payload.put("id", id), if (waitForLog) OutState.WAITING_FOR_LOG else OutState.WAITING, 0, now, null, if (waitForLog) now else 0L)
        b.entries += e
        trim(b, now)
        write(b)
        Log.i(MbSyncConfig.TAG, "library report: queued ${e.id.take(8)} game=${payload.optJSONObject("game")?.optString("id").orEmpty()}" + if (waitForLog) " (waits for the log code)" else "")
        return e
    }

    @Synchronized fun flush(http: MbHttp, headers: Map<String, String>, online: Boolean, logProof: (Long) -> LogProof) {
        problem = null
        val now = clock()
        val b = read()
        trim(b, now)
        for ((i, e) in b.entries.withIndex()) {
            if (e.state != OutState.WAITING_FOR_LOG) continue
            val p = JSONObject(e.payload.toString())
            val next = when (val proof = logProof(e.logAskedAt)) {
                is LogProof.Code -> e.with(OutState.WAITING, payload = p.put("proof", p.optJSONObject("proof")?.put("sendlogs", proof.code) ?: JSONObject().put("sendlogs", proof.code)), nextAt = now)
                // sent without proof (the contract: omit it), and the outbox says why
                LogProof.Failed -> e.with(OutState.WAITING, nextAt = now, proofNote = "log upload failed: sent without the log code")
                LogProof.Pending -> if (now - e.logAskedAt >= LOG_WAIT_MS) e.with(OutState.WAITING, nextAt = now, proofNote = "no log code came in 30 min: sent without it") else e
            }
            next.proofNote?.takeIf { next !== e }?.let { Log.w(MbSyncConfig.TAG, "library report: ${e.id.take(8)} $it") }
            b.entries[i] = next
        }
        if (online) for ((i, e) in b.entries.withIndex()) {
            if (e.state != OutState.WAITING || e.nextAt > now) continue
            b.entries[i] = send(http, headers, e, now)
        }
        write(b)
    }

    private fun send(http: MbHttp, headers: Map<String, String>, e: OutEntry, now: Long): OutEntry {
        val retry = { why: String ->
            val n = e.attempts + 1
            Log.w(MbSyncConfig.TAG, "library report: ${e.id.take(8)} not sent ($why), try $n, next in ${backoff(n) / 3600_000} h")
            e.with(attempts = n, nextAt = now + backoff(n), lastError = why)
        }
        val reply = try {
            http.post(MbSyncConfig.REPORT_URL, headers + ("Content-Type" to "application/json"), e.payload.toString())
        } catch (x: IOException) {
            return retry("${x.javaClass.simpleName}: ${x.message?.take(80)}")
        }
        return when (val s = reply.status) {
            200, 201, 202, 409 -> {
                val o = runCatching { JSONObject(reply.body) }.getOrNull()
                Log.i(MbSyncConfig.TAG, "library report: ${e.id.take(8)} sent (HTTP $s, status ${o?.optString("status")}, proof ${o?.optString("proof")}" +
                    (if (o?.optBoolean("duplicate") == true) ", already received" else "") + ")")
                e.with(OutState.SENT, attempts = e.attempts + 1, lastError = null)
            }
            408, 429 -> retry("HTTP $s")
            in 500..599 -> retry("HTTP $s")
            else -> {
                val o = runCatching { JSONObject(reply.body) }.getOrNull()
                val fields = o?.optJSONArray("fields")?.let { a -> List(a.length()) { a.optString(it) }.joinToString(",") }.orEmpty()
                val why = (o?.optString("error").orEmpty() + if (fields.isNotEmpty()) " ($fields)" else "").take(120)
                val text = "HTTP $s" + if (why.isNotEmpty()) ": $why" else ""
                Log.w(MbSyncConfig.TAG, "library report: ${e.id.take(8)} refused ($text)")
                e.with(OutState.REFUSED, attempts = e.attempts + 1, lastError = text)
            }
        }
    }

    /** For logs/tools/library-sync.json: each report's state, no note text and no device names. */
    @Synchronized fun summary(): JSONArray = JSONArray().apply {
        val b = read()
        b.entries.forEach { e ->
            put(JSONObject().put("id", e.id.take(8)).put("game", e.payload.optJSONObject("game")?.optString("id").orEmpty()).put("state", e.state.name)
                .put("attempts", e.attempts).put("createdAt", e.createdAt).put("lastError", e.lastError ?: JSONObject.NULL).put("proofNote", e.proofNote ?: JSONObject.NULL)
                .put("code", e.payload.optJSONObject("proof")?.optString("sendlogs").orEmpty()))
        }
        if (b.dropped > 0) put(JSONObject().put("dropped", b.dropped))
    }

    @Synchronized fun waitingCount(): Int = read().entries.count { it.state == OutState.WAITING || it.state == OutState.WAITING_FOR_LOG }

    @Synchronized fun dropped(): Int = read().dropped

    @Synchronized fun clearDropped() {
        val b = read()
        if (b.dropped == 0) return
        b.dropped = 0
        write(b)
    }

    companion object {
        const val MAX_KEPT = 20
        const val MAX_AGE_MS = 30 * 86_400_000L
        const val LOG_WAIT_MS = 30 * 60_000L
        fun backoff(attempts: Int): Long = when (attempts) { 1 -> 3600_000L; 2 -> 6 * 3600_000L; else -> 24 * 3600_000L }
    }
}
