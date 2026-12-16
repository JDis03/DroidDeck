package com.droiddeck.launcher.session

import java.io.File
import java.io.IOException

/**
 * Lets a player try the bridge server's switches (VKBRIDGE_BC_TRANSCODE, VKBRIDGE_BC_TX_BUDGET, ...) without a
 * custom APK. The server reads such a switch from the game's preset file, from `<bridge cache dir>/env` or from
 * its own environment, and none of those is reachable by a player; droiddeck-env only reaches the guest. At the
 * start of a session the `VKBRIDGE_NAME=value` lines of droiddeck-env are copied into `<bridge cache dir>/env`,
 * which the server reads again at each vkCreateDevice and logs line by line ("override from .../env: KEY=VAL").
 *
 * The copy lives in one marked block at the top of that file; the lines around it are never changed. The
 * server takes the FIRST line of a key (server_pcache.c vkb_srv_env_override), so a key that the file already
 * names is overridden by the block, and the old line is back in force when the player's line goes (the block
 * is dropped at the next session start). With no VKBRIDGE_ line in droiddeck-env and no block in the file, the
 * file is not touched at all (not created, not rewritten).
 *
 * Per-game preset files (`presets/<appid>.env`, KnownGamesApply) still beat the global file for their own game
 * in the server; a key named by both is reported in the log so a test arm is not silently the same as another.
 *
 * Lines outside the block: in a build that is not debuggable nobody but the app can write the file (no `run-as`),
 * and the app writes only the block, so such a line was left by a test or by an earlier debuggable install (all
 * public releases up to v0.5.5.3 were debuggable, and `adb install -r` keeps the data). a player's POCO X8 Pro ran
 * every session from a player log (11-02) to a player log (11-09, the non-debuggable test43) with
 * `VKBRIDGE_BC_TRANSCODE_QUALITY=fast` that way, which he could no longer take out. So a player build rewrites the
 * file from droiddeck-env alone at each session start and names what it removed (a warning); a debuggable build
 * keeps the lines (whoever can write the file can also take them out) and names them. Presets are never touched here.
 */
object BridgeEnvPassthrough {
    const val BEGIN = "# >>> droiddeck-env passthrough (written by the app at session start; lines here come from droiddeck-env)"
    const val END = "# <<< droiddeck-env passthrough"
    const val LOG_PREFIX = "bridge settings from droiddeck-env: "
    const val PERF_LOG_PREFIX = "bridge settings from the Performance setting: "

    private const val MAX_SETTINGS = 64
    private const val MAX_FILE_BYTES = 64 * 1024
    private val LINE = Regex("^(VKBRIDGE_[A-Z0-9_]{1,56})=([A-Za-z0-9_.:,+/@%-]{1,200})$")

    data class Parsed(
        val settings: Map<String, String>,
        /** Lines that start with VKBRIDGE_ but are not an accepted `NAME=value` (1-based line number, text made printable). */
        val rejected: List<Pair<Int, String>>,
        /** Keys given twice in droiddeck-env: the later line wins, as it does for the guest. */
        val repeated: List<String>,
        val tooMany: Boolean,
    )

    /** The VKBRIDGE_ lines of droiddeck-env that the server may be given. Anything else in the file is none of our business. */
    fun parse(text: String?): Parsed {
        val settings = LinkedHashMap<String, String>()
        val rejected = ArrayList<Pair<Int, String>>()
        val repeated = ArrayList<String>()
        var tooMany = false
        text.orEmpty().lines().forEachIndexed { i, raw ->
            val line = raw.trim()
            if (!line.startsWith("VKBRIDGE_")) return@forEachIndexed
            val m = LINE.matchEntire(line)
            if (m == null) {
                rejected.add(i + 1 to printable(line))
                return@forEachIndexed
            }
            val (key, value) = m.destructured
            if (!settings.containsKey(key) && settings.size >= MAX_SETTINGS) {
                tooMany = true
                return@forEachIndexed
            }
            if (settings.put(key, value) != null && key !in repeated) repeated.add(key)
        }
        return Parsed(settings, rejected, repeated, tooMany)
    }

    private fun printable(s: String): String =
        s.take(60).map { if (it.code in 0x20..0x7e) it else '?' }.joinToString("") + if (s.length > 60) "..." else ""

    /** The key of a line of the override file the way the server reads it (server_pcache.c vkb_srv_env_reload), or null. */
    private fun serverKey(line: String): String? {
        val s = line.trimStart(' ', '\t')
        if (s.isEmpty() || s.startsWith("#")) return null
        val eq = s.indexOf('=')
        return if (eq <= 0) null else s.substring(0, eq)
    }

    /** [text] without the managed block; null for "no block there". An opening line without its end is dropped alone. */
    internal fun withoutBlock(text: String): String? {
        val start = text.indexOf(BEGIN)
        if (start < 0 || (start > 0 && text[start - 1] != '\n')) return null
        val endAt = text.indexOf(END, start)
        if (endAt < 0) {
            val eol = text.indexOf('\n', start)
            return text.substring(0, start) + if (eol < 0) "" else text.substring(eol + 1)
        }
        val eol = text.indexOf('\n', endAt)
        return text.substring(0, start) + if (eol < 0) "" else text.substring(eol + 1)
    }

    /** The new content of the override file; null = leave the file exactly as it is (or absent). */
    internal fun merged(current: String?, settings: Map<String, String>): String? {
        val stripped = current?.let(::withoutBlock)
        val rest = stripped ?: current.orEmpty()
        if (settings.isEmpty()) return stripped
        val block = buildString {
            append(BEGIN).append('\n')
            settings.forEach { (k, v) -> append(k).append('=').append(v).append('\n') }
            append(END).append('\n')
        }
        return block + rest
    }

    /** [warn]: something the player did not choose was in the file (removed) or could not be removed. */
    data class Result(val changed: Boolean, val logLines: List<String>, val warn: Boolean = false)

    /** `KEY=VALUE` of every line outside the block that the server would read, in file order. */
    private fun foreignLines(text: String?): List<String> =
        stripBlockOrSelf(text).lines().mapNotNull { l -> serverKey(l)?.let { k -> "$k=" + l.substringAfter('=').trimEnd('\r') } }

    /**
     * [playerEnv] is droiddeck-env (null before Android 11), [overrideFile] `<bridge cache dir>/env`, [presetsDir] the
     * bridge's `presets/` folder. [handEditable]: the build is debuggable, so the file can be written by hand (`run-as`)
     * and lines outside the block are kept; false (a player build): the file is made from droiddeck-env alone.
     * [perf]: the Performance setting's lines for this session (PerfSwitches.settings); they go into the same block, and a
     * key droiddeck-env also names takes droiddeck-env's value (a tester's line wins). Empty (the setting Off) = today's file.
     * Returns the lines for session.log.
     */
    fun apply(playerEnv: File?, overrideFile: File, presetsDir: File?, handEditable: Boolean = true,
              perf: Map<String, String> = emptyMap()): Result {
        val parsed = parse(playerEnv?.takeIf { it.isFile && it.length() <= MAX_FILE_BYTES }?.let { runCatching { it.readText() }.getOrNull() })
        val fromPerf = perf.filterKeys { LINE.matches("$it=${perf[it]}") && it !in parsed.settings }
        val shadowed = perf.filterKeys { it in parsed.settings }
        val settings = LinkedHashMap<String, String>().apply { putAll(fromPerf); putAll(parsed.settings) }
        // A file too big to read is still a file the server reads: in a player build it goes like any leftover.
        val present = overrideFile.isFile
        val before: String? = overrideFile.takeIf { it.isFile && it.length() <= MAX_FILE_BYTES }?.let { runCatching { it.readText() }.getOrNull() }
        val foreign = foreignLines(before)
        val after = if (handEditable) merged(before, settings)
            else merged("", settings) ?: ""
        var changed = false
        var warn = false
        val log = ArrayList<String>()
        if (after != null && after != before) {
            if (after.isEmpty()) {
                if (present) {
                    changed = overrideFile.delete()
                    if (!changed) {
                        warn = true
                        log.add("bridge override file ${overrideFile.path}: could not be removed; its lines stay in force: ${foreign.joinToString(", ")}")
                    } else if (before == null) {
                        warn = true
                        log.add("bridge override file ${overrideFile.path}: removed (over ${MAX_FILE_BYTES / 1024} KB or unreadable; player build: only the app writes this file)")
                    }
                }
            } else {
                writeAtomic(overrideFile, after)
                changed = true
            }
        }
        if (parsed.settings.isNotEmpty()) log.add(0, LOG_PREFIX + parsed.settings.entries.joinToString(", ") { "${it.key}=${it.value}" })
        if (fromPerf.isNotEmpty()) log.add(if (parsed.settings.isNotEmpty()) 1 else 0, PERF_LOG_PREFIX + fromPerf.entries.joinToString(", ") { "${it.key}=${it.value}" })
        shadowed.forEach { (k, v) -> log.add("$PERF_LOG_PREFIX$k=$v is not used: droiddeck-env sets $k=${parsed.settings[k]}") }
        if (settings.isNotEmpty()) {
            if (handEditable) {
                val old = LinkedHashMap<String, String>()
                foreign.forEach { l -> old.putIfAbsent(l.substringBefore('='), l.substringAfter('=')) }
                // first line of a key wins in the server, so these are the old lines that the player's now shadow
                settings.forEach { (k, v) ->
                    val prefix = if (k in parsed.settings) LOG_PREFIX else PERF_LOG_PREFIX
                    val source = if (k in parsed.settings) "droiddeck-env" else "the Performance setting"
                    old[k]?.let { log.add("$prefix$k=$v replaces $k=$it in the override file (${overrideFile.path}); the old line is back when the line leaves $source") }
                }
            }
            presetKeys(presetsDir, settings.keys).forEach { (file, key) ->
                val prefix = if (key in parsed.settings) LOG_PREFIX else PERF_LOG_PREFIX
                log.add("$prefix$key is also set by presets/$file; for that game the game's preset file wins")
            }
        }
        if (foreign.isNotEmpty()) {
            if (handEditable) {
                log.add("bridge override file ${overrideFile.path}: kept lines not from droiddeck-env (debuggable build: written by hand or by a test tool): ${foreign.joinToString(", ")}")
            } else if (changed) {
                warn = true
                log.add("bridge override file ${overrideFile.path}: removed lines not from droiddeck-env (player build: only the app writes this file, so they were left by a test or an earlier debuggable install): ${foreign.joinToString(", ")}")
            }
        }
        parsed.repeated.forEach { log.add("${LOG_PREFIX}$it is given twice; the later line is used") }
        parsed.rejected.forEach { (n, text) -> log.add("${LOG_PREFIX}ignored line $n (not VKBRIDGE_NAME=value with letters, digits and _.:,+/@%- only): $text") }
        if (parsed.tooMany) log.add("${LOG_PREFIX}more than $MAX_SETTINGS settings; the rest are ignored")
        return Result(changed, log, warn)
    }

    private fun stripBlockOrSelf(text: String?): String = text?.let { withoutBlock(it) ?: it }.orEmpty()

    private fun presetKeys(dir: File?, keys: Set<String>): List<Pair<String, String>> {
        val files = dir?.listFiles { f -> f.isFile && f.name.endsWith(".env") }?.sortedBy { it.name } ?: return emptyList()
        val out = ArrayList<Pair<String, String>>()
        for (f in files) {
            if (f.length() > MAX_FILE_BYTES) continue
            val text = runCatching { f.readText() }.getOrNull() ?: continue
            val named = text.lines().mapNotNull(::serverKey).filter { it in keys }.toSet()
            named.sorted().forEach { out.add(f.name to it) }
        }
        return out
    }

    private fun writeAtomic(file: File, text: String) {
        file.parentFile?.let { if (!it.isDirectory) it.mkdirs() }
        val staged = File(file.parentFile, file.name + ".staged")
        staged.writeText(text)
        if (!staged.renameTo(file)) {
            staged.delete()
            throw IOException("could not write ${file.name}")
        }
    }
}
