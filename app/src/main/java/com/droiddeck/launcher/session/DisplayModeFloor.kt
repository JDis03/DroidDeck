package com.droiddeck.launcher.session

import java.io.File

/**
 * A per-game display-mode floor, learned from the game's own logs (a player log, Mali-G610 2400x1080 on Resolution (Steam) follow/3 = an
 * 800x360 X screen: TF2's D3D9 fullscreen asked for 640x480; Wine lists no mode wider or taller than the X screen, so
 * NtUserChangeDisplaySettings answered -2 (DISP_CHANGE_BADMODE) and DXVK said 'Failed to create D3D device').
 *
 * When a launch's logs show `err:system:NtUserChangeDisplaySettings ... returned -2` for a process of the game (explorer.exe's own -2
 * at desktop start is not the game's), the refused mode (DXVK's 'Setting display mode: WxH' right before 'Failed to change display
 * mode'; 640x480 when no log names it) is kept for that app id, and the next start of that game only gets just enough lines for it,
 * the screen's shape kept ([lift]). Nothing changes for other games or for players whose screen already had room. A -2 with a screen
 * that already listed the mode, or for a mode the panel cannot give, is not ours and is not learned. A mode not in the logs that is
 * refused again on the floor steps up through the next standard modes.
 */
object DisplayModeFloor {
    const val FILE = "display-mode-floor.txt"
    private const val STORE_HEAD = "# display-mode-floor 1: <app id> <refused mode> <seen|assumed> <screen it was refused on> <epoch ms>"
    const val SESSION_NOTE = "display-mode-floor.txt"
    const val GUEST_FILE = "etc/droiddeck/display-mode-floor"

    data class Learned(val app: String, val mode: Pair<Int, Int>, val seen: Boolean, val screen: Pair<Int, Int>, val next: Pair<Int, Int>, val where: String)

    private data class Refusal(val mode: Pair<Int, Int>?, val where: String)

    private val BAD_MODE = Regex("""(?:^|[^0-9a-f])([0-9a-f]{4}):[0-9a-f]{4}:err:system:NtUserChangeDisplaySettings\b.*returned -2\b""")
    private val EXPLORER = Regex("""(?:^|[^0-9a-f])([0-9a-f]{4}):[0-9a-f]{4}:err:explorer:""")
    private val LAUNCH_HEADER = Regex("""launch header: app (\d+)\b""")
    private val DXVK_MODE = Regex("""Setting display mode: (\d+)x(\d+)""")
    private val DXVK_LOG = Regex(""".+_(d3d8|d3d9|d3d10|d3d10_1|d3d11|dxgi)\.log""")
    private val GAME_LOG = Regex("""steam-\d+\.log""")
    private val STANDARD = listOf(640 to 480, 800 to 600, 1024 to 768)
    private const val SCAN_MAX = 64L shl 20

    /** The refusal of [app]'s launches in [sessionDir] (games/<stamp>-<app>/steam-*.log written since [sinceMs], then session.log
     *  under that app's launch header), or null. */
    private fun refusal(sessionDir: File, app: String, sinceMs: Long): Refusal? {
        val folders = File(sessionDir, "games").listFiles { f -> f.isDirectory && f.name.endsWith("-$app") }.orEmpty().sortedBy { it.name }
        for (folder in folders.reversed()) {
            val logs = folder.listFiles { f -> f.isFile && GAME_LOG.matches(f.name) && f.lastModified() >= sinceMs - 5_000 }.orEmpty()
            for (log in logs) {
                val at = badModeLine(log, null) ?: continue
                return Refusal(dxvkMode(folder), "games/${folder.name}/${log.name}:$at")
            }
        }
        val session = File(sessionDir, "session.log")
        val at = badModeLine(session, app) ?: return null
        return Refusal(null, "session.log:$at")
    }

    /** The 1-based line of the first -2 of a process that is not explorer.exe in [log] (only under [app]'s launch headers when given). */
    private fun badModeLine(log: File, app: String?): Int? {
        if (!log.isFile || log.length() > SCAN_MAX) return null
        val explorer = HashSet<String>()
        val candidates = ArrayList<Pair<String, Int>>()
        var current: String? = null
        var n = 0
        runCatching {
            log.bufferedReader().useLines { lines ->
                for (line in lines) {
                    n++
                    if (app != null && line.contains("launch header: app ")) current = LAUNCH_HEADER.find(line)?.groupValues?.get(1)
                    if (!line.contains(":err:")) continue
                    EXPLORER.find(line)?.let { explorer.add(it.groupValues[1]) }
                    if (app != null && current != app) continue
                    BAD_MODE.find(line)?.let { candidates.add(it.groupValues[1] to n) }
                }
            }
        }
        return candidates.firstOrNull { it.first !in explorer }?.second
    }

    /** The last mode DXVK failed to set in [folder]'s DXVK logs ('Setting display mode: WxH' followed by a failure), or null. */
    private fun dxvkMode(folder: File): Pair<Int, Int>? {
        var found: Pair<Int, Int>? = null
        for (f in folder.listFiles { f -> f.isFile && DXVK_LOG.matches(f.name) && f.length() < SCAN_MAX }.orEmpty().sortedBy { it.name }) {
            val lines = runCatching { f.readLines() }.getOrNull() ?: continue
            for (i in lines.indices) {
                val m = DXVK_MODE.find(lines[i]) ?: continue
                if (lines.getOrNull(i + 1)?.contains("Fail", ignoreCase = true) != true) continue
                val w = m.groupValues[1].toIntOrNull() ?: continue
                val h = m.groupValues[2].toIntOrNull() ?: continue
                if (w > 0 && h > 0) found = w to h
            }
        }
        return found
    }

    private fun fits(size: Pair<Int, Int>, mode: Pair<Int, Int>) = size.first >= mode.first && size.second >= mode.second

    /** Reads [sessionDir]'s logs of [app]'s launch (since [sinceMs]) that ran on an [output] screen, and keeps the refused mode in
     *  [store] when the refusal was the screen's size; appends the plain-words line to the session's note. Null: nothing learned. */
    fun learn(store: File, sessionDir: File, app: String, output: Pair<Int, Int>, panel: Pair<Int, Int>, sinceMs: Long = 0, guest: File? = null): Learned? {
        if (!app.all(Char::isDigit) || app.isEmpty()) return null
        val r = refusal(sessionDir, app, sinceMs) ?: return null
        if (notInPlace(sessionDir, app)) return null
        val long = maxOf(panel.first, panel.second)
        val short = minOf(panel.first, panel.second)
        val mode = r.mode?.takeIf { !fits(output, it) && it.first <= long && it.second <= short }
            ?: if (r.mode != null) return null
            else STANDARD.firstOrNull { !fits(output, it) && it.first <= long && it.second <= short } ?: return null
        val learned = Learned(app, mode, r.mode != null, output, lift(output, mode), r.where)
        val games = read(store)
        games[app] = "$app ${mode.first}x${mode.second} ${if (learned.seen) "seen" else "assumed"} ${output.first}x${output.second} ${System.currentTimeMillis()}"
        runCatching {
            store.parentFile?.mkdirs()
            val tmp = File(store.path + ".tmp")
            tmp.writeText((listOf(STORE_HEAD) + games.values).joinToString("\n") + "\n")
            if (!tmp.renameTo(store)) return null
        }.getOrElse { return null }
        mirror(store, guest)
        runCatching { File(sessionDir, SESSION_NOTE).appendText(note(learned) + "\n") }
        return learned
    }

    /** The guest's copy of [store] ([GUEST_FILE] under the guest root): steam-compatibility's launch path (dd_display_floor) reads it
     *  and holds Proton until the X screen holds the game's floor, because Wine's explorer.exe takes its mode list once, when the
     *  prefix starts (S10+ 11-17: the lift came ~0.6 s after it and the game was refused again). No floor kept: no copy, so no
     *  launch waits. Written at every learn and at session start (the store may have been removed meanwhile). */
    fun mirror(store: File, guest: File?) {
        if (guest == null) return
        runCatching {
            if (read(store).isEmpty()) {
                if (guest.exists()) guest.delete()
                return
            }
            guest.parentFile?.mkdirs()
            val tmp = File(guest.path + ".tmp")
            tmp.writeText(store.readText())
            if (!tmp.renameTo(guest)) tmp.delete()
        }
    }

    /** The launch path said the floor was not in place when Proton started for [app] (screen not lifted in time, or not readable):
     *  that start's refusal says nothing about the floor, so nothing is learned from it (no step up). */
    private fun notInPlace(sessionDir: File, app: String): Boolean {
        val log = File(sessionDir, "session.log")
        if (!log.isFile || log.length() > SCAN_MAX) return false
        val mark = "display floor: app $app needs "
        return runCatching { log.bufferedReader().useLines { lines -> lines.any { it.contains(mark) && it.contains("not in place") } } }
            .getOrDefault(false)
    }

    /** app id -> its line, from [store] (a missing or foreign file: none). */
    private fun read(store: File): LinkedHashMap<String, String> {
        val out = LinkedHashMap<String, String>()
        val lines = runCatching { store.readLines() }.getOrNull() ?: return out
        if (lines.firstOrNull() != STORE_HEAD) return out
        for (line in lines.drop(1)) {
            val app = line.substringBefore(' ')
            if (app.isNotEmpty() && app.all(Char::isDigit) && line.split(' ').size == 5) out[app] = line
        }
        return out
    }

    /** The refused mode kept for [app], or null (no refusal learned: the start is as chosen). */
    fun floorFor(store: File, app: String?): Pair<Int, Int>? {
        if (app.isNullOrEmpty() || !store.isFile) return null
        val text = read(store)[app]?.split(' ')?.getOrNull(1) ?: return null
        val parts = text.split('x').map { it.toIntOrNull() }
        return if (parts.size == 2 && parts.all { it != null && it > 0 }) parts[0]!! to parts[1]!! else null
    }

    /** [size] grown, shape kept, to the fewest even lines that hold [mode]; [size] itself when it already does (or no mode). */
    fun lift(size: Pair<Int, Int>, mode: Pair<Int, Int>?): Pair<Int, Int> {
        if (mode == null || size.first <= 0 || size.second <= 0 || fits(size, mode)) return size
        val (w, h) = size
        val (mw, mh) = mode
        val lifted = if (mh.toLong() * w >= mw.toLong() * h) ceilDiv(w.toLong() * mh, h) to mh
            else mw to ceilDiv(h.toLong() * mw, w)
        return even(lifted.first) to even(lifted.second)
    }

    private fun ceilDiv(a: Long, b: Int): Int = ((a + b - 1) / b).toInt()
    private fun even(x: Int) = (x + 1) and 1.inv()

    /** The Summary line (Send logs) and the app log line, in plain words. */
    fun note(l: Learned): String =
        "app ${l.app} asked for a ${l.mode.first}x${l.mode.second} fullscreen mode" +
            (if (l.seen) "" else " (the mode is not in its logs: ${l.mode.first}x${l.mode.second} assumed)") +
            " and Wine refused it (NtUserChangeDisplaySettings returned -2): the game screen was ${l.screen.first}x${l.screen.second}" +
            " (the Resolution setting), smaller than that mode; its next start uses ${l.next.first}x${l.next.second} (this game only)" +
            " (${l.where})"
}
