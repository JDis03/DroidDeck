package com.droiddeck.launcher.mblibrary

import android.util.Log
import java.io.File
import java.io.IOException
import java.net.ConnectException
import java.net.HttpURLConnection
import java.net.SocketTimeoutException
import java.net.URL
import java.net.UnknownHostException
import javax.net.ssl.SSLException
import org.json.JSONArray
import org.json.JSONObject

/**
 * Where the Library tab's data comes from: the malibridge-app Worker on its own host app.malibridge.com, outside the site's
 * WAF and bot checks, serving the same compact snapshot the APK carries. A full copy with a conditional GET, no deltas.
 */
object MbSyncConfig {
    const val BASE = "https://app.malibridge.com"
    const val LIBRARY_URL = "$BASE/v1/library"
    const val REPORT_URL = "$BASE/v1/report"
    /** The newest data schema this app reads. A newer one from the server is kept out and the tab asks for an update. */
    const val SCHEMA = 1
    /** A tab open checks at most this often; "Check now" skips the wait (never while a game runs). */
    const val CHECK_EVERY_MS = 6 * 3600_000L
    /** After a failed check the next tab open tries again this soon, not 6 h later. */
    const val RETRY_AFTER_FAIL_MS = 30 * 60_000L
    /** The server's "sync": false pauses checks this long; then the app asks again. */
    const val PAUSE_MS = 24 * 3600_000L
    /** A download with fewer games than this share of the bundled copy is refused (a cut or broken reply). */
    const val MIN_SHARE = 0.8
    const val MAX_BYTES = 4 * 1024 * 1024
    const val KEEP_LOG = 10
    const val TAG = "MbLibrary"
}

class MbHttpResponse(val status: Int, val body: String)

/** The network, behind an interface so tests use a fake. Throws IOException when no reply came. */
interface MbHttp {
    fun get(url: String, headers: Map<String, String>): MbHttpResponse
    fun post(url: String, headers: Map<String, String>, json: String): MbHttpResponse
}

/** HttpURLConnection. Accept-Encoding is left to it, so gzip replies are unpacked by the platform. */
object MbUrlHttp : MbHttp {
    override fun get(url: String, headers: Map<String, String>) = call(url, "GET", headers, null)
    override fun post(url: String, headers: Map<String, String>, json: String) = call(url, "POST", headers, json.toByteArray(Charsets.UTF_8))

    private fun call(url: String, method: String, headers: Map<String, String>, body: ByteArray?): MbHttpResponse {
        val c = URL(url).openConnection() as HttpURLConnection
        try {
            c.requestMethod = method
            c.connectTimeout = 10_000
            c.readTimeout = 20_000
            c.useCaches = false
            headers.forEach { (k, v) -> c.setRequestProperty(k, v) }
            if (body != null) {
                c.doOutput = true
                c.setFixedLengthStreamingMode(body.size)
                c.outputStream.use { it.write(body) }
            }
            val status = c.responseCode
            val stream = if (status >= 400) c.errorStream else if (status == 304 || status == 204) null else c.inputStream
            val text = stream?.use { s ->
                val out = java.io.ByteArrayOutputStream()
                val buf = ByteArray(16 * 1024)
                while (true) {
                    val n = s.read(buf)
                    if (n < 0) break
                    out.write(buf, 0, n)
                    if (out.size() > MbSyncConfig.MAX_BYTES) throw IOException("reply over ${MbSyncConfig.MAX_BYTES shr 20} MB")
                }
                out.toString("UTF-8")
            }.orEmpty()
            return MbHttpResponse(status, text)
        } finally {
            c.disconnect()
        }
    }
}

enum class SnapFrom { DOWNLOADED, BUNDLED }

/** The copy in use and every problem met on the way, so none is silent. */
class MbLoaded(val snapshot: Snapshot?, val from: SnapFrom?, val problems: List<String>)

object MbSnapshotSource {
    const val FILE = "snapshot.json"
    /** Next to the downloaded copy: the bundled version it was downloaded over (a new APK changes the bundled one). */
    const val FOR_FILE = "snapshot.for"

    /**
     * The newest valid copy: the one with the later "d"; on the same "d" the downloaded one, unless a new APK came since it was
     * downloaded ([downloadedOver] = the bundled version then): the site's "d" did not move on every data change (11-12: v
     * 78f7f493 still says 2026-11-06), so a new APK's copy must not lose to an older download of the same day.
     */
    fun pick(bundledText: String?, downloadedText: String?, downloadedOver: String? = null): MbLoaded {
        val problems = ArrayList<String>()
        fun read(text: String?, what: String): Snapshot? {
            if (text == null) return null
            val snap = try { Snapshot.parse(text) } catch (e: Exception) {
                problems += "$what: ${e.javaClass.simpleName}: ${e.message?.take(120)}"
                return null
            }
            return when {
                snap.schema > MbSyncConfig.SCHEMA -> { problems += "$what: schema ${snap.schema}, this app reads ${MbSyncConfig.SCHEMA}"; null }
                snap.games.isEmpty() -> { problems += "$what: no games"; null }
                else -> snap
            }
        }
        val bundled = read(bundledText, "bundled copy")
        if (bundledText == null) problems += "bundled copy: missing"
        val downloaded = read(downloadedText, "downloaded copy")
        return when {
            downloaded != null && (bundled == null || downloaded.generated > bundled.generated ||
                (downloaded.generated == bundled.generated && (downloadedOver == null || downloadedOver == bundled.version))) ->
                MbLoaded(downloaded, SnapFrom.DOWNLOADED, problems)
            bundled != null -> MbLoaded(bundled, SnapFrom.BUNDLED, problems)
            else -> MbLoaded(null, null, problems)
        }
    }
}

/** What the tab shows: "Loading…" only while nothing has been read yet; a copy that could not be read is an error with Retry. */
enum class MbPageState {
    LOADING, ERROR, READY;

    companion object {
        fun of(s: Snapshot?, device: MyDevice?, error: String?): MbPageState = when {
            error != null -> ERROR
            s != null && s.games.isEmpty() -> ERROR
            s == null || device == null -> LOADING
            else -> READY
        }
    }
}

enum class SyncKind { UPDATED, NOT_MODIFIED, OFFLINE, FAILED, NEWER_SCHEMA, PAUSED, SKIPPED }

class SyncResult(val kind: SyncKind, val detail: String, val line: String, val snapshot: Snapshot? = null)

enum class MbStatusKind { UPDATED, OFFLINE, FAILED, BUNDLED, NEWER_APP }

/** The line under the device line. [okAt]: the last good check (UPDATED); [dataDate]: the day the results in use were made. */
class MbSyncStatus(val kind: MbStatusKind, val okAt: Long, val dataDate: String, val detail: String?)

/**
 * One check: GET with If-None-Match, the reply parsed and validated in full before it replaces the copy (written to a .part file,
 * then renamed). Never while a game runs; at most every 6 h on a tab open. Every check writes one log line (logcat and
 * logs/tools/library-sync.json, the last 10, so one Send logs shows sync health).
 */
class MbLibrarySync(private val dir: File, private val logFile: File?, private val http: MbHttp, private val clock: () -> Long = System::currentTimeMillis) {
    private val stateFile = File(dir, "sync-state.json")

    /** [lastOkV]: the copy the last good check confirmed (304: the one in use then; 200: the one it downloaded). */
    private class State(val nextCheckAt: Long, val lastOkAt: Long, val lastKind: String?, val lastDetail: String?, val pausedUntil: Long, val newerSchema: Boolean, val lastOkV: String? = null) {
        fun json(): JSONObject = JSONObject().put("nextCheckAt", nextCheckAt).put("lastOkAt", lastOkAt).put("lastKind", lastKind ?: JSONObject.NULL)
            .put("lastDetail", lastDetail ?: JSONObject.NULL).put("pausedUntil", pausedUntil).put("newerSchema", newerSchema).put("lastOkV", lastOkV ?: JSONObject.NULL)
    }

    private fun state(): State {
        if (!stateFile.isFile) return State(0, 0, null, null, 0, false)
        return try {
            val o = JSONObject(stateFile.readText())
            State(o.optLong("nextCheckAt"), o.optLong("lastOkAt"), o.optString("lastKind").ifEmpty { null }.takeUnless { o.isNull("lastKind") },
                o.optString("lastDetail").takeUnless { o.isNull("lastDetail") }, o.optLong("pausedUntil"), o.optBoolean("newerSchema"),
                o.optString("lastOkV").ifEmpty { null }.takeUnless { o.isNull("lastOkV") })
        } catch (e: Exception) {
            Log.w(MbSyncConfig.TAG, "library sync: state file unreadable (${e.javaClass.simpleName}); starting over")
            State(0, 0, null, null, 0, false)
        }
    }

    private fun save(s: State) {
        try {
            dir.mkdirs()
            val tmp = File(dir, "sync-state.json.part")
            tmp.writeText(s.json().toString())
            if (!tmp.renameTo(stateFile)) throw IOException("rename failed")
        } catch (e: Exception) {
            Log.w(MbSyncConfig.TAG, "library sync: could not save its state: ${e.javaClass.simpleName}: ${e.message}")
        }
    }

    fun check(
        current: Snapshot, bundledGames: Int, online: Boolean, sessionRunning: Boolean, force: Boolean, headers: Map<String, String>,
        bundledVersion: String? = null,
    ): SyncResult {
        val now = clock()
        val st = state()
        if (sessionRunning) return SyncResult(SyncKind.SKIPPED, "a game is running", "library sync: skipped, a game is running")
        if (!force && st.pausedUntil > now) return SyncResult(SyncKind.SKIPPED, "paused", "library sync: skipped, paused by the server")
        if (!force && st.nextCheckAt > now) return SyncResult(SyncKind.SKIPPED, "not due", "library sync: skipped, next check in ${(st.nextCheckAt - now) / 60_000} min")
        if (!online) {
            return finish(SyncResult(SyncKind.OFFLINE, "offline", "library sync: offline (no network), using v=${current.version} from ${current.generated.take(10)}"),
                State(st.nextCheckAt, st.lastOkAt, MbStatusKind.OFFLINE.name, null, st.pausedUntil, st.newerSchema, st.lastOkV), now)
        }
        val started = System.nanoTime()
        fun ms() = (System.nanoTime() - started) / 1_000_000
        val failed = { detail: String ->
            SyncResult(SyncKind.FAILED, detail, "library sync: failed: $detail ms=${ms()}") to
                State(now + MbSyncConfig.RETRY_AFTER_FAIL_MS, st.lastOkAt, MbStatusKind.FAILED.name, detail, st.pausedUntil, st.newerSchema, st.lastOkV)
        }
        val reply = try {
            http.get(MbSyncConfig.LIBRARY_URL, headers + ("If-None-Match" to "\"${current.version}\""))
        } catch (e: IOException) {
            val (r, s) = failed(errorWord(e))
            return finish(r, s, now)
        }
        val next = now + MbSyncConfig.CHECK_EVERY_MS
        when (reply.status) {
            304 -> return finish(SyncResult(SyncKind.NOT_MODIFIED, "", "library sync: 304 v=${current.version} ms=${ms()}"),
                State(next, now, MbStatusKind.UPDATED.name, null, 0, false, current.version), now)
            200 -> {}
            else -> { val (r, s) = failed("HTTP ${reply.status}"); return finish(r, s, now) }
        }
        val root = try { JSONObject(reply.body) } catch (e: Exception) { val (r, s) = failed("bad data: ${e.javaClass.simpleName}"); return finish(r, s, now) }
        if (root.has("sync") && !root.optBoolean("sync", true)) {
            return finish(SyncResult(SyncKind.PAUSED, "paused", "library sync: paused by the server for ${MbSyncConfig.PAUSE_MS / 3600_000} h ms=${ms()}"),
                State(next, st.lastOkAt, st.lastKind, st.lastDetail, now + MbSyncConfig.PAUSE_MS, st.newerSchema, st.lastOkV), now)
        }
        val schema = root.optInt("schema", 1)
        if (schema > MbSyncConfig.SCHEMA) {
            return finish(SyncResult(SyncKind.NEWER_SCHEMA, "schema $schema", "library sync: newer schema $schema (app reads ${MbSyncConfig.SCHEMA}): kept v=${current.version} ms=${ms()}"),
                State(next, st.lastOkAt, MbStatusKind.NEWER_APP.name, null, st.pausedUntil, true, st.lastOkV), now)
        }
        val snap = try { Snapshot.parse(reply.body) } catch (e: Exception) { val (r, s) = failed("bad data: ${e.javaClass.simpleName}"); return finish(r, s, now) }
        val floor = (bundledGames * MbSyncConfig.MIN_SHARE).toInt()
        if (snap.games.isEmpty() || snap.games.size < floor) {
            val (r, s) = failed("only ${snap.games.size} games (this version has $bundledGames)")
            return finish(r, s, now)
        }
        try {
            dir.mkdirs()
            val part = File(dir, MbSnapshotSource.FILE + ".part")
            part.writeText(reply.body)
            if (!part.renameTo(File(dir, MbSnapshotSource.FILE))) { part.delete(); throw IOException("rename failed") }
            File(dir, MbSnapshotSource.FOR_FILE).writeText(bundledVersion.orEmpty())
        } catch (e: Exception) {
            val (r, s) = failed("could not save: ${e.javaClass.simpleName}")
            return finish(r, s, now)
        }
        val bytes = reply.body.toByteArray(Charsets.UTF_8).size
        return finish(SyncResult(SyncKind.UPDATED, "", "library sync: 200 v=${snap.version} games=${snap.games.size} bytes=$bytes ms=${ms()}", snap),
            State(next, now, MbStatusKind.UPDATED.name, null, 0, false, snap.version), now)
    }

    private fun errorWord(e: IOException): String = when (e) {
        is SocketTimeoutException -> "timeout"
        is UnknownHostException -> "no connection to the server"
        is ConnectException -> "no connection to the server"
        is SSLException -> "secure connection failed"
        else -> "${e.javaClass.simpleName}: ${e.message?.take(80)}"
    }

    private fun finish(r: SyncResult, s: State, now: Long): SyncResult {
        save(s)
        if (r.kind == SyncKind.FAILED || r.kind == SyncKind.NEWER_SCHEMA) Log.w(MbSyncConfig.TAG, r.line) else Log.i(MbSyncConfig.TAG, r.line)
        val f = logFile ?: return r
        try {
            f.parentFile?.mkdirs()
            val old = if (f.isFile) runCatching { JSONObject(f.readText()) }.getOrNull() else null
            val checks = old?.optJSONArray("checks") ?: JSONArray()
            checks.put(JSONObject().put("t", now).put("kind", r.kind.name).put("line", r.line))
            val kept = JSONArray()
            for (i in maxOf(0, checks.length() - MbSyncConfig.KEEP_LOG) until checks.length()) kept.put(checks.get(i))
            val out = (old ?: JSONObject()).put("checks", kept)
            val tmp = File(f.parentFile, f.name + ".part")
            tmp.writeText(out.toString(1))
            if (!tmp.renameTo(f)) tmp.delete()
        } catch (e: Exception) {
            Log.w(MbSyncConfig.TAG, "library sync: could not write ${f.name}: ${e.javaClass.simpleName}")
        }
        return r
    }

    /** The outbox's state next to the checks in the same file, so one Send logs shows both. */
    fun writeReports(reports: JSONArray) {
        val f = logFile ?: return
        try {
            f.parentFile?.mkdirs()
            val old = if (f.isFile) runCatching { JSONObject(f.readText()) }.getOrNull() else null
            val out = (old ?: JSONObject()).put("reports", reports).put("reportsAt", clock())
            val tmp = File(f.parentFile, f.name + ".part")
            tmp.writeText(out.toString(1))
            if (!tmp.renameTo(f)) tmp.delete()
        } catch (e: Exception) {
            Log.w(MbSyncConfig.TAG, "library sync: could not write the report states: ${e.javaClass.simpleName}")
        }
    }

    fun status(from: SnapFrom, snapshot: Snapshot): MbSyncStatus {
        val st = state()
        val day = snapshot.generated.take(10)
        return when {
            st.newerSchema -> MbSyncStatus(MbStatusKind.NEWER_APP, st.lastOkAt, day, null)
            st.lastKind == MbStatusKind.OFFLINE.name -> MbSyncStatus(MbStatusKind.OFFLINE, st.lastOkAt, day, null)
            st.lastKind == MbStatusKind.FAILED.name -> MbSyncStatus(MbStatusKind.FAILED, st.lastOkAt, day, st.lastDetail)
            // "Updated" only for the copy the last good check confirmed: a built-in copy in use after a bad download, or a newer APK's
            // built-in copy, is not what was checked (DEV56 E11). State files from before lastOkV: the built-in copy beside a download is not.
            st.lastOkAt > 0 && (if (st.lastOkV != null) st.lastOkV == snapshot.version else from == SnapFrom.DOWNLOADED || !File(dir, MbSnapshotSource.FILE).isFile) ->
                MbSyncStatus(MbStatusKind.UPDATED, st.lastOkAt, day, null)
            from == SnapFrom.BUNDLED -> MbSyncStatus(MbStatusKind.BUNDLED, 0, day, null)
            from == SnapFrom.DOWNLOADED -> MbSyncStatus(MbStatusKind.UPDATED, File(dir, MbSnapshotSource.FILE).lastModified(), day, null)
            else -> MbSyncStatus(MbStatusKind.BUNDLED, 0, day, null)
        }
    }
}
