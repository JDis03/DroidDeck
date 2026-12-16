package com.droiddeck.launcher.session

import com.droiddeck.launcher.core.CappedLog
import java.io.File
import java.security.MessageDigest
import java.util.Calendar
import java.util.Locale
import java.util.TimeZone
import org.json.JSONArray
import org.json.JSONObject

/**
 * The session card's app part (the server writes its own 'card' per process into
 * malibridge-report.json). At Send logs the app adds 'card_app' with what only it has:
 *  - the app build (device.txt), each game launch's Proton, exe, launch options and how it ended (session.log's launch header and
 *    'closed N s after its start' lines),
 *  - the driver's own GPU fault lines from app.log and app-tail*.log (logcat) by counter = lines naming GROUP_ERROR_FATAL, [MTK_SUPPRESS_DEVICE_LOST],
 *    needs_reinitialization (the grep -c counters of STATE and the arm scripts) and DEVICE_LOST_not_MTK (DEVICE_LOST lines
 *    other than the MTK suppression lines; an arm's grep -c DEVICE_LOST counts those too), by FAMILY of the status value (WRITE ...3c1, READ ...2c0/2c1/2c3; the PATTERN reading
 *    of 11-20: the two families behave differently and mixing them hid a result) with the top sideband values, and by the game
 *    process's phase (start before its first frame, the server card's loading spans, gameplay),
 *  - state that changes between sessions without a build change: the game's own settings files (install folder and the prefix's
 *    Documents / AppData) and the Components state, hashed as they are when the logs are sent.
 * Nothing here changes how a game runs; it reads files the session folder and the runtime already hold.
 */
internal object SessionCard {
    const val VERSION = 1
    const val MD_TITLE = "## Session card (app)"

    private val COUNTERS = listOf("GROUP_ERROR_FATAL", "MTK_SUPPRESS_DEVICE_LOST", "needs_reinitialization", "DEVICE_LOST_not_MTK")
    private val FAMILIES = listOf("WRITE", "READ", "other")
    private val LOGCAT = Regex("""^(\d\d)-(\d\d) (\d\d):(\d\d):(\d\d)\.(\d{3})\s+\d+\s+\d+\s+[VDIWEF]\s+([^:]*?)\s*: (.*)$""")
    private val STATUS = Regex("""sideband\((0x[0-9a-fA-F]+)\), status\((0x[0-9a-fA-F]+)\)""")
    private val LAUNCH = Regex("""droiddeck-game-env: launch header: app (\S+) \| Proton (.*?) \| exe (.*?) \| launch options: (.*?)(?: \| |$)""")
    private val CLOSED = Regex("""droiddeck-steam-compat: app (\S+) \((.*?)\): closed (\d+) s after its start, (after showing frames|without showing a frame|[^,;]*)[^;]*?(?:; (exit code [^;]*?|killed[^;]*?|status [^;]*?))?(?:; Wine/Proton said why: (.*))?$""")
    private val INSTALLDIR = Regex(""""installdir"\s+"([^"]+)"""")
    private val SETTINGS_NAME = Regex("""(?i).*(settings|config|options|engine|graphics|video|display|user).*\.(ini|settings|cfg|xml)$|.*\.settings$""")
    private const val SETTINGS_MAX = 16
    private const val SETTINGS_FILE_MAX = 512L * 1024
    private const val WHY_MAX = 300
    // a file's MD5 cut to 16 hex digits: the Send-logs scrubber takes any 32-hex word for a web API key and redacts it
    // (LogRedactor WEBAPI_KEY); 64 bits still tell two versions of a settings file apart
    private const val DIGEST_HEX = 16
    // the game-side switches a launch ran with (games/<run>/launch.txt, written by droiddeck-game-env)
    private val GAME_ENV = Regex("""^((?:VKD3D|DXVK|PROTON|FEX|WINE|MALI|VKBRIDGE|DXIL|MESA|ZINK)[A-Z0-9_]*)=(.*)$""")
    private const val GAME_ENV_MAX = 64
    // the relay of the server's stderr into the app's own logcat: the same driver lines a second time
    private const val RELAY_TAG = "VkBridge"

    internal class Fault(val atMs: Long, val counter: String?, val family: String?, val sideband: String?, val relay: Boolean)

    /** app.log and its tail parts in the order they were written (CappedLog: the head, app-tail.1.log, app-tail.log; the parts do not
     *  overlap, so no line is counted twice). A player log: the card read only app.log and showed 0 faults for 926 lines in app-tail.log. */
    internal fun appLogParts(dir: File): List<File> =
        listOf(File(dir, "app.log"), CappedLog.sibling(File(dir, "app.log"), "-tail.1"), CappedLog.sibling(File(dir, "app.log"), "-tail"))
            .filter { it.isFile }

    /** The fault lines of [appLogs] in order; logcat lines carry no year: [year] (the report's start) and the phone's time zone [tz]. */
    internal fun faults(appLogs: List<File>, year: Int, tz: TimeZone): List<Fault> {
        val cal = Calendar.getInstance(tz, Locale.US)
        val out = ArrayList<Fault>()
        for (appLog in appLogs) if (appLog.isFile) appLog.bufferedReader().useLines { lines ->
            for (line in lines) {
                if (!line.contains("GROUP_ERROR_FATAL") && !line.contains("DEVICE_LOST") && !line.contains("needs_reinitialization") &&
                    !line.contains("sideband(")) continue
                val m = LOGCAT.find(line) ?: continue
                val g = m.groupValues
                cal.clear()
                cal.set(year, g[1].toInt() - 1, g[2].toInt(), g[3].toInt(), g[4].toInt(), g[5].toInt())
                val at = cal.timeInMillis + g[6].toInt()
                val relay = g[7] == RELAY_TAG
                val msg = g[8]
                STATUS.find(msg)?.let { s ->
                    out += Fault(at, null, family(s.groupValues[2]), s.groupValues[1].lowercase(Locale.US), relay)
                }
                for (c in COUNTERS) if (counts(msg, c)) out += Fault(at, c, null, null, relay)
            }
        }
        return out
    }

    // DEVICE_LOST counts the lines that say it outside the MTK driver's suppression lines (which name it in their tag)
    private fun counts(msg: String, counter: String): Boolean = when (counter) {
        "MTK_SUPPRESS_DEVICE_LOST" -> msg.contains("[MTK_SUPPRESS_DEVICE_LOST]")
        "DEVICE_LOST_not_MTK" -> msg.replace("MTK_SUPPRESS_DEVICE_LOST", "").contains("DEVICE_LOST")
        else -> msg.contains(counter)
    }

    internal fun family(status: String): String {
        val low = status.lowercase(Locale.US).removePrefix("0x").takeLast(3)
        return when (low) { "3c1" -> "WRITE"; "2c0", "2c1", "2c3" -> "READ"; else -> "other" }
    }

    /** The driver's own lines when the log has them; the relay copies only when it has none (never both: same faults). */
    private fun chosen(all: List<Fault>): Pair<List<Fault>, String> {
        val driver = all.filter { !it.relay }
        return if (driver.isNotEmpty() || all.isEmpty()) driver to "driver lines" else all to "relay lines ($RELAY_TAG)"
    }

    private fun counterBlock(fs: List<Fault>): JSONObject = JSONObject().apply {
        for (c in COUNTERS) put(c, fs.count { it.counter == c })
        for (f in FAMILIES) put(f, fs.count { it.family == f })
    }

    internal class Launch(val app: String, val proton: String, val exe: String, val options: String) {
        var name: String? = null
        var closedAfter: Int? = null
        var frames: Boolean? = null
        var exit: String? = null
        var why: String? = null
    }

    internal fun launches(sessionLog: File): List<Launch> {
        if (!sessionLog.isFile) return emptyList()
        val out = ArrayList<Launch>()
        sessionLog.bufferedReader().useLines { lines ->
            for (line in lines) {
                LAUNCH.find(line)?.let { m ->
                    val g = m.groupValues
                    out += Launch(g[1], g[2].trim(), g[3].trim(), g[4].trim())
                    return@let
                }
                CLOSED.find(line)?.let { m ->
                    val g = m.groupValues
                    val l = out.lastOrNull { it.app == g[1] && it.closedAfter == null } ?: return@let
                    l.name = g[2]
                    l.closedAfter = g[3].toIntOrNull()
                    l.frames = when { g[4].startsWith("after showing frames") -> true; g[4].startsWith("without") -> false; else -> null }
                    l.exit = g[5].takeIf { it.isNotEmpty() }
                    l.why = g[6].takeIf { it.isNotEmpty() }?.take(WHY_MAX)
                }
            }
        }
        return out
    }

    internal fun gameEnv(launch: File): JSONObject = JSONObject().apply {
        runCatching { launch.readLines() }.getOrNull().orEmpty().mapNotNull { GAME_ENV.find(it.trim()) }.take(GAME_ENV_MAX)
            .forEach { m -> put(m.groupValues[1], m.groupValues[2]) }
    }

    /** The game's own settings files: its install folder (top level and one below) and the prefix's Documents / AppData, by name. */
    internal fun settingsFiles(guestRoot: File?, app: String): List<File> {
        if (guestRoot == null || app.isEmpty() || !app.all { it.isDigit() }) return emptyList()
        val apps = File(guestRoot, "root/.local/share/Steam/steamapps")
        val found = ArrayList<File>()
        val install = runCatching { File(apps, "appmanifest_$app.acf").readText() }.getOrNull()
            ?.let { INSTALLDIR.find(it)?.groupValues?.get(1) }?.let { File(apps, "common/$it") }
        if (install != null && install.isDirectory) found += walk(install, 2)
        val user = File(apps, "compatdata/$app/pfx/drive_c/users/steamuser")
        for (sub in listOf("Documents", "AppData/Local", "AppData/Roaming", "AppData/LocalLow"))
            File(user, sub).takeIf { it.isDirectory }?.let { found += walk(it, 6) }
        return found.distinct().sortedBy { it.path }.take(SETTINGS_MAX)
    }

    private fun walk(dir: File, depth: Int): List<File> = dir.walkTopDown().maxDepth(depth)
        .onEnter { it == dir || !it.name.startsWith(".") }
        .filter { it.isFile && it.length() in 1..SETTINGS_FILE_MAX && SETTINGS_NAME.matches(it.name) }
        .toList()

    internal fun md5(f: File): String? = runCatching {
        val d = MessageDigest.getInstance("MD5")
        f.inputStream().use { s -> val b = ByteArray(65536); while (true) { val n = s.read(b); if (n <= 0) break; d.update(b, 0, n) } }
        d.digest().joinToString("") { "%02x".format(it) }.take(DIGEST_HEX)
    }.getOrNull()

    private fun deviceField(device: File, field: String): String? = runCatching {
        device.useLines { ls -> ls.firstOrNull { it.startsWith(field + " ") }?.removePrefix(field)?.trim() }
    }.getOrNull()

    /** The card for session folder [dir]: [report] = its malibridge-report.json (null: none), [guestRoot] the runtime's root,
     *  [components] the Components state file. */
    fun build(dir: File, report: JSONObject?, guestRoot: File?, components: File?, tz: TimeZone = TimeZone.getDefault()): JSONObject {
        val started = report?.optLong("started", 0L) ?: 0L
        val year = Calendar.getInstance(tz, Locale.US).apply { if (started > 0) timeInMillis = started * 1000 }.get(Calendar.YEAR)
        val (fs, source) = chosen(faults(appLogParts(dir), year, tz))
        val card = JSONObject()
        card.put("card_app_version", VERSION)
        val device = File(dir, "device.txt")
        card.put("app", JSONObject().put("version", deviceField(device, "Version") ?: "").put("build", deviceField(device, "App build") ?: ""))

        card.put("faults_total", JSONObject().apply {
            for (c in COUNTERS) put(c, fs.count { it.counter == c })
            put("source", source)
        })
        card.put("fault_families", JSONObject().apply {
            for (f in FAMILIES) put(f, fs.count { it.family == f })
            val top = fs.filter { it.sideband != null }.groupBy { it.sideband!! to it.family!! }
                .map { (k, v) -> Triple(k.first, k.second, v.size) }.sortedByDescending { it.third }.take(5)
            put("top_sideband", JSONArray(top.map { JSONObject().put("value", it.first).put("family", it.second).put("n", it.third) }))
        })

        val ls = launches(File(dir, "session.log"))
        val runs = File(dir, "games").listFiles { f -> f.isDirectory }.orEmpty().sortedBy { it.name }
        card.put("launches", JSONArray(ls.map { l ->
            JSONObject().apply {
                put("app", l.app); put("exe", l.exe); put("proton", l.proton); put("launch_options", l.options)
                l.name?.let { put("name", it) }
                l.closedAfter?.let { put("closed_after_s", it) }
                l.frames?.let { put("frames", it) }
                l.exit?.let { put("exit", it) }
                l.why?.let { put("why", it) }
                val nth = ls.subList(0, ls.indexOf(l)).count { it.app == l.app }
                runs.filter { it.name.endsWith("-" + l.app) }.getOrNull(nth)?.let { run -> put("game_env", gameEnv(File(run, "launch.txt"))) }
                put("settings_files", JSONArray(settingsFiles(guestRoot, l.app).mapNotNull { f ->
                    val sum = md5(f) ?: return@mapNotNull null
                    JSONObject().put("path", guestRoot?.let { f.relativeTo(it).path } ?: f.path).put("md5", sum)
                        .put("mtime", f.lastModified() / 1000)
                }))
            }
        }))

        // game processes (those with frames or a server card) and their phases in wall time
        val used = HashSet<Fault>()
        val procs = JSONArray()
        val list = report?.optJSONArray("processes")
        if (started > 0 && list != null) for (i in 0 until list.length()) {
            val p = list.optJSONObject(i) ?: continue
            val c = p.optJSONObject("card")
            if (c == null && p.optInt("frames", 0) <= 0) continue
            val base = started * 1000
            val t0 = base + (p.optDouble("t_connect", 0.0) * 1000).toLong()
            val exit = p.optDouble("t_exit", 0.0)
            val t1 = base + ((if (exit > 0) exit else report?.optDouble("seconds", 0.0) ?: 0.0) * 1000).toLong()
            val first = p.optDouble("t_first_frame", 0.0).takeIf { it > 0 }?.let { base + (it * 1000).toLong() }
            val spans = ArrayList<LongRange>()
            c?.optJSONObject("phases")?.optJSONArray("loading")?.let { a ->
                for (k in 0 until a.length()) a.optJSONObject(k)?.let { s ->
                    spans += (base + (s.optDouble("from_s") * 1000).toLong()) until (base + (s.optDouble("to_s") * 1000).toLong())
                }
            }
            val game = c?.optDouble("first_gameplay_s", 0.0)?.takeIf { it > 0 }?.let { base + (it * 1000).toLong() }
            fun phase(at: Long): String = when {
                first == null || at < first -> "start"
                spans.any { at in it } -> "loading"
                game != null && at >= game -> "gameplay"
                c == null -> "after_first_frame"
                else -> "other"
            }
            val mine = fs.filter { it.atMs in t0..t1 }
            used += mine
            val by = JSONObject()
            for ((ph, v) in mine.groupBy { phase(it.atMs) }) by.put(ph, counterBlock(v))
            procs.put(JSONObject().put("pid", p.optInt("pid")).put("comm", p.optString("comm")).put("app", p.optString("app"))
                .put("faults", counterBlock(mine)).put("faults_by_phase", by))
        }
        card.put("processes", procs)
        card.put("faults_outside_games", counterBlock(fs.filter { it !in used }))
        card.put("state", JSONObject().apply { components?.takeIf { it.isFile }?.let { f -> md5(f)?.let { put("components_state_md5", it) } } })
        return card
    }

    private fun block(o: JSONObject?): String {
        if (o == null) return "none"
        val c = COUNTERS.filter { o.optInt(it) > 0 }.joinToString(", ") { "$it ${o.optInt(it)}" }
        val f = "WRITE ${o.optInt("WRITE")}, READ ${o.optInt("READ")}" + (o.optInt("other").takeIf { it > 0 }?.let { ", other $it" } ?: "")
        return if (c.isEmpty() && o.optInt("WRITE") + o.optInt("READ") + o.optInt("other") == 0) "none" else "$c; families $f"
    }

    /** The card as report.md lines (one section; the raw counts stay in report.json's card_app). */
    fun markdown(card: JSONObject): String = buildString {
        append(MD_TITLE).append("\n\n")
        val a = card.optJSONObject("app")
        append("App ").append(a?.optString("version").orEmpty()).append(", ").append(a?.optString("build").orEmpty()).append(". ")
        val t = card.optJSONObject("faults_total")
        val fam = card.optJSONObject("fault_families")
        append("Driver GPU fault lines (app.log, ").append(t?.optString("source").orEmpty()).append("): ")
        append(COUNTERS.joinToString(", ") { "$it ${t?.optInt(it) ?: 0}" })
        append("; status families WRITE ${fam?.optInt("WRITE") ?: 0}, READ ${fam?.optInt("READ") ?: 0}, other ${fam?.optInt("other") ?: 0}")
        fam?.optJSONArray("top_sideband")?.takeIf { it.length() > 0 }?.let { s ->
            append("; top sideband ").append((0 until s.length()).joinToString(", ") {
                s.getJSONObject(it).let { o -> "${o.optString("value")} ${o.optString("family")} x${o.optInt("n")}" } })
        }
        append(".\n\n| game | Proton | launch options | ended | faults by phase | settings files |\n|---|---|---|---|---|---|\n")
        val procs = card.optJSONArray("processes") ?: JSONArray()
        val launches = card.optJSONArray("launches") ?: JSONArray()
        for (i in 0 until launches.length()) {
            val l = launches.getJSONObject(i)
            val exe = l.optString("exe").take(15)
            val p = (0 until procs.length()).map { procs.getJSONObject(it) }.firstOrNull { it.optString("comm") == exe }
            val phases = p?.optJSONObject("faults_by_phase")?.let { by ->
                by.keys().asSequence().toList().sorted().joinToString("; ") { "$it: ${block(by.optJSONObject(it))}" }.ifEmpty { "none" }
            } ?: "no bridge process matched"
            val ended = listOfNotNull(l.optInt("closed_after_s", -1).takeIf { it >= 0 }?.let { "after $it s" },
                l.optString("exit").takeIf { it.isNotEmpty() }, l.optString("why").takeIf { it.isNotEmpty() }?.take(120)).joinToString(", ")
            val files = l.optJSONArray("settings_files")?.let { fl ->
                (0 until fl.length()).joinToString(", ") { fl.getJSONObject(it).let { o -> "${o.optString("path").substringAfterLast('/')} ${o.optString("md5").take(8)}" } }
            }.orEmpty().ifEmpty { "none found" }
            append("| ${l.optString("app")} ${l.optString("name", l.optString("exe"))} | ${l.optString("proton")} | ${l.optString("launch_options")} | ")
            append("${ended.ifEmpty { "not recorded" }} | $phases | $files |\n")
        }
        append("\nOutside any game process: ").append(block(card.optJSONObject("faults_outside_games"))).append(". Components state ")
        append(card.optJSONObject("state")?.optString("components_state_md5")?.takeIf { it.isNotEmpty() }?.take(8) ?: "not found")
        append(". Settings files and Components are hashed when the logs are sent (mtime in report.json).\n\n")
    }

    /** [report] (report.md text) with the card's section after the server's 'Session card' section, else above the Summary. */
    fun withMarkdown(report: String, section: String): String {
        val lines = report.split('\n')
        val server = lines.indexOfFirst { it.trim() == "## Session card" }
        val at = if (server >= 0) {
            var k = server + 1
            while (k < lines.size && !lines[k].startsWith("## ")) k++
            k
        } else lines.indexOfFirst { it.startsWith("## Summary") }.takeIf { it >= 0 } ?: 0
        return (lines.subList(0, at) + section.trimEnd('\n').split('\n') + listOf("") + lines.subList(at, lines.size)).joinToString("\n")
    }
}
