package com.droiddeck.launcher.session

import java.io.File

/**
 * LOGS-056 item 1 (SENDLOGS audit sec 4): the end screen's hint was shown to the player but written nowhere a Send logs upload
 * carries (only logcat had the status). At the session's end, one line in session.log and one event: which hint (its name, not the
 * translated text alone), the guest's exit status and the game's Steam app id; INDEX.txt repeats it per session. Runs once per
 * session, on the end-hint thread: a read of session.log's last 256 KB (the hint code reads the same part) and one append.
 */
object SessionEndLog {
    const val EVENT = "session.end_hint"
    const val PREFIX = "== session end: "
    private val HEADER = Regex("""droiddeck-game-env: launch header: app ([0-9]{1,10})\b""")
    private val GAME_URL = Regex("""^steam://rungameid/([0-9]{1,20})""")
    private const val TAIL = 256L * 1024
    private const val TEXT_MAX = 240

    /** The game's app id: the session's own Steam game link first, else the last launch header in [logTail]; null when neither. */
    internal fun appId(steamUrl: String?, logTail: String?): String? =
        steamUrl?.let { GAME_URL.find(it.trim())?.groupValues?.get(1) }
            ?: logTail?.let { t -> HEADER.findAll(t).lastOrNull()?.groupValues?.get(1) }

    internal fun line(kind: String, status: Int, appId: String?, text: String?): String {
        val shown = text.orEmpty().lines().map { it.trim() }.filter { it.isNotEmpty() }.joinToString(" / ")
            .replace('"', '\'').let { if (it.length > TEXT_MAX) it.take(TEXT_MAX) + "..." else it }
        return "${PREFIX}hint=$kind status=$status appid=${appId ?: "?"} shown=\"$shown\""
    }

    /** Appends the line to [dir]/session.log and records [EVENT]; returns the line, null when [dir] is unknown. Never throws. */
    fun write(dir: File?, kind: String, status: Int, text: String?, steamUrl: String?): String? = runCatching {
        if (dir == null) return null
        val log = File(dir, "session.log")
        val id = appId(steamUrl, tail(log))
        val line = line(kind, status, id, text)
        log.appendText(line + "\n")
        runCatching { SessionEvents.record(EVENT, mapOf("hint" to kind, "status" to status, "appid" to id), dir) }
        line
    }.getOrNull()

    /** INDEX.txt's note for a session: "hint <kind>, status <n>, app <id>" from the last such line in session.log, else null. */
    fun indexNote(dir: File): String? {
        val last = tail(File(dir, "session.log"))?.lineSequence()?.lastOrNull { it.startsWith(PREFIX) } ?: return null
        fun field(name: String) = Regex("""\b$name=(\S+)""").find(last)?.groupValues?.get(1) ?: "?"
        return "hint ${field("hint")}, status ${field("status")}, app ${field("appid")}"
    }

    /** The game the last launch header in [dir]/session.log names (Send logs takes that game's settings files). */
    fun lastAppId(dir: File): String? = appId(null, tail(File(dir, "session.log")))

    private fun tail(log: File): String? {
        if (!log.isFile) return null
        return runCatching {
            java.io.RandomAccessFile(log, "r").use { f ->
                val start = maxOf(0L, f.length() - TAIL)
                f.seek(start)
                val bytes = ByteArray((f.length() - start).toInt())
                f.readFully(bytes)
                String(bytes, Charsets.ISO_8859_1)
            }
        }.getOrNull()
    }
}
