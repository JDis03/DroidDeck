package com.droiddeck.launcher.session

import com.droiddeck.launcher.files.guestFiles
import com.droiddeck.launcher.files.guestNames
import com.droiddeck.launcher.files.guestWalk
import android.content.ClipData
import android.content.Context
import android.content.Intent
import android.os.Handler
import android.os.Looper
import android.util.Log
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.core.content.FileProvider
import com.droiddeck.launcher.R
import com.droiddeck.launcher.core.LogRedactor
import com.droiddeck.launcher.runtime.BattleNet
import com.droiddeck.launcher.runtime.LinuxRuntime
import java.io.File
import java.util.ArrayList
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

object SessionLogShare {
    data class Details(val sizeBytes: Long, val modifiedAt: Long)

    private val main = Handler(Looper.getMainLooper())

    var progress by mutableStateOf<Float?>(null)
        private set

    fun prepare(context: Context, folder: () -> File?, done: (File?) -> Unit) {
        if (progress != null) return
        progress = 0f
        Thread({
            // packing must never compete with a running game for CPU (Send logs while Elden Ring ran at ~550 MB free)
            runCatching { android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_BACKGROUND) }
            val zip = runCatching {
                folder()?.let { dir ->
                    // prune (a session ending meanwhile) leaves every folder this zip may read until it is written
                    val held = SessionPaths.sessionFolders(context)
                    SessionArtifacts.holdForSend(held)
                    try {
                        zipFolder(context, dir, onProgress = { p -> main.post { if (progress != null) progress = p } })
                    } finally {
                        SessionArtifacts.releaseForSend(held)
                    }
                }
            }
                .onFailure { Log.w("SessionLogShare", "could not package session logs", it) }
                .getOrNull()
            main.post { progress = null; done(zip) }
        }, "share-logs").start()
    }

    fun latest(context: Context): File? = sessions(context).lastOrNull()

    fun sessions(context: Context): List<File> {
        val current = SessionPaths.current()?.takeIf { it.isDirectory && SessionPaths.isSessionFolder(it) }
        return (SessionPaths.sessionFolders(context) + listOfNotNull(current))
            .distinctBy { it.absoluteFile.toPath().normalize().toString() }
            .sortedWith(SessionPaths.chronological)
    }

    fun details(folder: File): Details {
        var size = 0L
        var modified = folder.lastModified()
        folder.guestWalk().filter { it.isFile }.forEach { file ->
            size += file.length()
            modified = maxOf(modified, file.lastModified())
        }
        return Details(size, modified)
    }

    fun deleteSession(context: Context, folder: File): Boolean {
        if (runCatching { SessionPaths.current()?.canonicalFile == folder.canonicalFile }.getOrDefault(false)) return false
        val knownSession = runCatching { folder.canonicalFile }.getOrNull() in sessions(context).mapNotNull { runCatching { it.canonicalFile }.getOrNull() }
        return knownSession && folder.isDirectory && folder.deleteRecursively()
    }

    fun prepareEnhanced(context: Context, folder: () -> File?, done: (List<File>) -> Unit) {
        if (progress != null) return
        progress = 0f
        Thread({
            val zips = runCatching {
                folder()?.let { dir ->
                    EnhancedSessionLogShare.create(context, dir, onProgress = { p ->
                        main.post { if (progress != null) progress = p }
                    })
                }.orEmpty()
            }.onFailure { Log.w("SessionLogShare", "could not package enhanced diagnostics", it) }
                .getOrDefault(emptyList())
            main.post { progress = null; done(zips) }
        }, "share-diagnostics").start()
    }


    /** One planned entry of the zip: [keep] < the file's length means it goes in cut to its start and its end. */
    internal class Planned(path: String, val file: File, val group: String) {
        /** The entry's name as it leaves the phone: scrubbed like the contents (SEC-063, entryName). */
        val name = entryName(path)
        val length = file.length()
        var keep = length
        /** an earlier session's diagnostic-launch file outside exit-diag/ (diagGameRuns): kept like exit-diag/ */
        var diag = false
    }

    /** What a Send logs will hold, before anything is written (LOG-REVIEW P3: the cuts are decided on raw sizes first). */
    internal class Plan(val entries: List<Planned>, val sessions: List<Pair<File, String>>, val left: List<Planned>) {
        val raw get() = entries.sumOf { it.keep }
        val earlier get() = sessions.count { it.second != FULL }
    }

    fun zipFolder(
        context: Context,
        folder: File,
        out: File = shareDir(context),
        onProgress: ((Float) -> Unit)? = null,
        snap: () -> Unit = { if (folder == SessionPaths.current()) DiagShots.snapForSend() },
    ): File? {
        if (!folder.isDirectory) return null
        // Send/Share from a running session: one picture of the game as it is now (DiagShots, test builds; at most 2 s, this thread),
        // taken BEFORE the folder is listed (T29 S10+: listed first, so send-*.jpg never reached the zip)
        runCatching { snap() }
        val files = sessionFiles(folder)
        if (files.isEmpty()) return null
        out.mkdirs()
        pruneShared(out)
        val zip = File(out, "DroidDeck-${folder.name}.zip")
        val part = File(out, zip.name + ".part")
        LogRedactor.learnFromRuntime(LinuxRuntime.rootDir(context))
        val plan = plan(context, folder, files, out)
        val index = File(out, "INDEX-${folder.name}.txt").apply { writeText(indexText(context, folder, plan)) }
        val total = plan.raw.coerceAtLeast(1L)
        var done = 0L
        var shown = -1
        // a player log: the FEX preset and every game's own FEX values when not the default, at the top of each report sent
        val fex = runCatching { fexNote(SessionPrefs.fexPreset(context), GameEnvironmentStore.read(context)) }.getOrNull()
        val used = HashSet<String>()
        // the session card's app part (SessionCard): built once per session folder, into its report.json and report.md copies
        val cards = HashMap<String, org.json.JSONObject?>()
        fun card(dir: File?): org.json.JSONObject? = dir?.let { d ->
            cards.getOrPut(d.path) {
                // only a session the bridge reported on (its malibridge-report.json exists): the card completes that report
                if (!File(d, REPORT_JSON).isFile) return@getOrPut null
                runCatching {
                    val report = runCatching { org.json.JSONObject(File(d, REPORT_JSON).readText()) }.getOrNull()
                    SessionCard.build(d, report, LinuxRuntime.rootDir(context), File(context.filesDir, "components/state.json"))
                }.onFailure { Log.w("SessionLogShare", "no session card for ${d.name}", it) }.getOrNull()
            }
        }
        ZipOutputStream(part.outputStream().buffered()).use { z ->
            addEntry(z, INDEX, index, used)
            val dirs = plan.sessions.associate { (dir, _) -> dir.name to dir }
            val raw = (shaders(plan.entries).sent + shots(plan.entries).sent).toSet()
            // One file that cannot be read or changed under the share (vanished, rotated, unreadable) is left out and
            // said in SEND-NOTES.txt; it never fails the whole Send
            val notes = ArrayList<String>()
            for (e in plan.entries) {
                try {
                    if (e in raw) { addRaw(z, e.name, e.file, used); continue }
                    val now = e.file.length()
                    val src = if (e.keep < e.length) cut(e.file, File(out, "cut-" + e.name.replace('/', '_')), e.keep) else e.file
                    if (now != e.length) notes.add("${e.name}: ${e.length} bytes when planned, ${now} bytes when read (still being written or rotated); sent as it was then")
                    val copy = when {
                        e.file.name == REPORT -> reportCopy(dirs[e.group], src, out, fex, liveSteamDir(context, dirs[e.group]), card(dirs[e.group]))
                        e.file.name == REPORT_JSON && src == e.file -> reportJsonCopy(dirs[e.group], src, out, card(dirs[e.group]))
                        else -> src
                    }
                    addEntry(z, e.name, copy, used)
                } catch (t: Throwable) {
                    if (t is VirtualMachineError) throw t
                    Log.w("SessionLogShare", "left out ${e.name}", t)
                    notes.add("${e.name}: left out, could not be read (${t.javaClass.simpleName}: ${t.message?.take(120)})")
                    runCatching { z.closeEntry() }
                }
                done += e.keep
                val percent = (done * 100 / total).toInt()
                if (percent != shown) { shown = percent; onProgress?.invoke(percent / 100f) }
            }
            if (notes.isNotEmpty()) {
                val text = "MaliBridge Send logs: files that changed or could not be read while this zip was made\n\n" + notes.joinToString("\n") + "\n"
                val note = File(out, "SEND-NOTES-${folder.name}.txt").apply { writeText(text) }
                runCatching { addEntry(z, "SEND-NOTES.txt", note, used) }
            }
        }
        /* Renamed into place: an app still reading the zip shared before keeps the copy it opened. */
        if (!part.renameTo(zip)) { part.delete(); return null }
        return zip
    }

    /** For the Send dialog: how many earlier sessions come along and about how much (raw, before compression). */
    fun scope(context: Context, folder: File): Pair<Int, Long>? = runCatching {
        val files = sessionFiles(folder)
        if (files.isEmpty()) return null
        val plan = plan(context, folder, files, null)
        plan.earlier to plan.raw
    }.getOrNull()

    /*
     * The plan (LOG-DESIGN G8 with LOG-REVIEW P3), in this order of priority, on raw sizes:
     *  1. the session sent, complete (with the last one that ran, if this one never did), its Proton and game logs; the Steam
     *     client's logs (live or its steam/ copy) only 256 KB each and 4 MB in all (steamBudget);
     *  2. stores/, tools/, battlenet/;
     *  3. the sessions before it written since the last Send logs (48 h, at most 8; the newest 5 before the first Send ever),
     *     newest first: compact (their top-level logs and exit-diag/, not their Steam copies) while they stay under SOFT_RAW of
     *     their own (ledger 341, a player log: counted with the session sent, a large one pushed every earlier session to its core);
     *     one that does not fit gets its largest files cut (start and end kept) to a fair share of what is left (T53: one 12 MB
     *     exit-diag Proton log pushed it and every session before it to core only), else only its core (exit-diag/, the end note,
     *     report, device.txt; session.log and server log cut to their end).
     * Nothing ever pushes it past HARD_RAW: what does not fit is cut (start and end kept, largest first: Steam copies, then
     * session.log) or left out, and INDEX.txt (first in the zip) says which. Raw bytes bound the zip: deflate never grows text.
     * [out] null: plan only (the Send dialog), no file is cut or copied.
     */
    internal fun plan(context: Context, folder: File, files: List<File>, out: File?, soft: Long = SOFT_RAW, hard: Long = HARD_RAW): Plan {
        val earlier = if (ran(folder)) null else lastRunBefore(context, folder)
        val earlierFiles = earlier?.let(::sessionFiles).orEmpty()
        // A12: neither shows a game drawing (Steam only, or a start that closed): the newest session where one did comes too
        val framed = if (hadGameFrames(folder) || earlier?.let(::hadGameFrames) == true) null else lastFramedBefore(context, folder, earlier)
        val diag = if (out != null) exitDiagCut(folder, files, out) else emptyMap()
        val chosen = ArrayList<Planned>()
        val diagDir = File(folder, EXIT_DIAG_DIR)
        files.forEach { f ->
            chosen += Planned(folder.name + "/" + f.relativeTo(folder).invariantSeparatorsPath, diag[f] ?: f, folder.name).also {
                // the dialog's plan (out == null) counts what the zip will hold: exit-diag files at their last EXIT_DIAG_MAX_BYTES
                if (out == null && f.parentFile == diagDir) it.keep = minOf(it.keep, EXIT_DIAG_MAX_BYTES)
            }
        }
        if (earlier != null) earlierFiles.forEach { f -> chosen += Planned(earlier.name + "/" + f.relativeTo(earlier).invariantSeparatorsPath, f, earlier.name) }
        framed?.let(::sessionFiles)?.forEach { f -> chosen += Planned(framed.name + "/" + f.relativeTo(framed).invariantSeparatorsPath, f, framed.name) }
        // the same entries for the dialog (out == null, nothing copied) as for the zip (T29 S10+: 11.8 MB said, 32.8 MB sent)
        liveSteamLogs(context, folder).forEach { f -> chosen += Planned(folder.name + "/steam/" + f.name, f, folder.name) }
        protonLogs(context, files, out).forEach { f ->
            chosen += Planned(folder.name + "/proton/" + f.name, f, folder.name).also { it.keep = minOf(it.keep, PROTON_LOG_MAX_BYTES) }
        }
        val games = gameLogs(context, files, out)
        games.forEach { (f, name) ->
            chosen += Planned(folder.name + "/game/" + name, f, folder.name).also { it.keep = minOf(it.keep, PROTON_LOG_MAX_BYTES) }
        }
        val played = games.map { it.second.substringBefore('/') }.toSet() + listOfNotNull(SessionEndLog.lastAppId(folder))
        gameConfigs(context, files, out, played, live = runCatching { folder.canonicalFile == SessionPaths.current()?.canonicalFile }.getOrDefault(false)).forEach { (f, name) -> chosen += Planned(folder.name + "/config/" + name, f, folder.name) }
        enhancedTraces(folder, out).forEach { (f, name) -> chosen += Planned(folder.name + "/enhanced/" + name, f, folder.name) }
        val left = ArrayList<Planned>()
        steamBudget(chosen, left)
        val logs = LinuxRuntime.logDir(context)
        val extras = recent(File(logs, STORES_DIR)).map { Planned("$STORES_DIR/" + it.name, it, EXTRAS) } +
            recent(File(logs, SessionPaths.TOOLS_DIR)).map { Planned(SessionPaths.TOOLS_DIR + "/" + it.name, it, EXTRAS) } +
            (if (out != null) battleNetLogs(context) else emptyList()).map { (name, f) -> Planned("$BATTLENET_DIR/$name", f, EXTRAS) }
        val sessions = mutableListOf<Pair<File, String>>(folder to FULL)
        if (earlier != null) sessions += earlier to FULL
        if (framed != null) sessions += framed to FRAMED
        val before = sinceSent(context, folder, setOfNotNull(earlier?.canonicalPath, framed?.canonicalPath)).asReversed()
        val compacts = before.map { it to compactFiles(it, out) }
        // the earlier sessions' exit diagnostics are what this all is for (a player log): room is kept for them (a quarter at most)
        val diagRoom = minOf(hard / 4, compacts.sumOf { (_, c) -> c.filter { isDiag(it) }.sumOf { it.keep } })
        fit(chosen, hard - INDEX_RESERVE - diagRoom)
        val entries = ArrayList(chosen)
        var total = entries.sumOf { it.keep }
        for (e in extras) if (total + e.keep <= hard - INDEX_RESERVE - diagRoom) { entries += e; total += e.keep } else left += e
        // the earlier sessions' own room: SOFT_RAW, never past the hard limit with what is in already
        val earlierRoom = minOf(soft, hard - INDEX_RESERVE - total)
        var earlierUsed = 0L
        for ((i, pair) in compacts.withIndex()) {
            val (dir, compact) = pair
            val size = compact.sumOf { it.keep }
            if (earlierUsed + size <= earlierRoom) {
                entries += compact; total += size; earlierUsed += size; sessions += dir to COMPACT
                continue
            }
            val share = (earlierRoom - earlierUsed) / (compacts.size - i)
            if (share >= CUT_MIN) {
                fit(compact, share)
                val cutSize = compact.sumOf { it.keep }
                if (earlierUsed + cutSize <= earlierRoom) {
                    entries += compact; total += cutSize; earlierUsed += cutSize; sessions += dir to COMPACT_CUT
                    continue
                }
            }
            val core = compact.filter { it.file.name in CORE || isDiag(it) || it.name.endsWith("/$STEAM_CONTROLLER_LOG") }
            core.filter { it.file.name in CORE_TAILED }.forEach { it.keep = minOf(it.keep, CORE_TAIL) }
            val diags = compact.filter(::isDiag)
            val (taken, how) = when {
                total + core.sumOf { it.keep } <= hard - INDEX_RESERVE -> core to CORE_ONLY
                total + diags.sumOf { it.keep } <= hard - INDEX_RESERVE -> diags to DIAG_ONLY
                else -> emptyList<Planned>() to LEFT_OUT
            }
            entries += taken; total += taken.sumOf { it.keep }; earlierUsed += taken.sumOf { it.keep }; sessions += dir to how
            left += compact - taken.toSet()
        }
        return Plan(entries, sessions, left)
    }

    private fun isDiag(e: Planned) = e.diag || e.name.contains("/$EXIT_DIAG_DIR/")

    private val STEAM_ENTRY = Regex("[^/]+/steam/[^/]+")

    /* The Steam client's own logs (the live ones or a session's steam/ copy), after the sessions' own files and the earlier sessions
     * in priority (T29 S10+ a player log: 55 of them, *.previous.txt too, each cut to 1 MB, took 30 of the 32 MB and the session before
     * was left out): each cut to STEAM_LOG_KEEP (start and end), the Steam UI's own (STEAM_UI_LOGS) always, the others newest first, then
     * *.previous.*, STEAM_LOGS_MAX in all; the rest goes into [left] (INDEX "Left out for size"). */
    private fun steamBudget(chosen: MutableList<Planned>, left: MutableList<Planned>) {
        val steam = chosen.filter { STEAM_ENTRY.matches(it.name) }
        if (steam.isEmpty()) return
        chosen.removeAll(steam.toSet())
        val ordered = steam.sortedWith(compareBy<Planned>({ it.name.contains(".previous.") }, { -it.file.lastModified() }, { it.name }))
        var total = 0L
        for (e in ordered) {
            e.keep = minOf(e.keep, STEAM_LOG_KEEP)
            // the Steam UI's own logs always come, on top of the others' budget (a player log: cef_log, webhelper_js and steamui_html were
            // left out, newest-modified first lost them to the logs gamescope's polls touch every 5 s; an overlay page's blank screen
            // could not be read)
            if (e.name.substringAfterLast('/') in STEAM_UI_LOGS) { chosen += e; continue }
            if (total + e.keep <= STEAM_LOGS_MAX) { chosen += e; total += e.keep } else left += e
        }
    }

    private val STEAM_UI_LOGS = setOf("cef_log.txt", "webhelper_js.txt", "steamui_html.txt")

    /* Cuts the largest entries (start and end kept) until they fit [budget]; none below CUT_MIN. */
    private fun fit(entries: List<Planned>, budget: Long) {
        var total = entries.sumOf { it.keep }
        while (total > budget) {
            val big = entries.filter { it.keep > CUT_MIN }.maxByOrNull { it.keep } ?: return
            val keep = maxOf(CUT_MIN, big.keep - (total - budget))
            total -= big.keep - keep
            big.keep = keep
        }
    }

    private fun firstLine(f: File): String = runCatching { f.bufferedReader().use { it.readLine() } }.getOrNull().orEmpty()

    /** the names of the at-exit files in [diag] that are a player's Stop note */
    private fun stoppedNotes(diag: List<File>): Set<String> =
        diag.filter { AT_EXIT_FILE.matches(it.name) && STOPPED_NOTE.containsMatchIn(firstLine(it)) }.map { it.name }.toSet()

    /** STALL-LOGS: the Steam app ids whose process section in [report] has a frames line with ft_max >= STALL_FRAME_MS */
    internal fun stalledApps(report: File): Set<String> {
        val text = runCatching { report.readText() }.getOrNull() ?: return emptySet()
        val apps = mutableSetOf<String>()
        var app: String? = null
        for (line in text.lineSequence()) {
            if (line.startsWith("### ")) app = STALL_APP.find(line)?.groupValues?.get(1)
            else if (app != null && line.startsWith("- frames:")) {
                val max = STALL_FT_MAX.find(line)?.groupValues?.get(1)?.toLongOrNull() ?: continue
                if (max >= STALL_FRAME_MS) apps.add(app)
            }
        }
        return apps
    }

    /* An earlier session's compact form: its top-level files (not the .bin rings) and exit-diag/, each exit-diag file cut to its
     * EXIT_DIAG_MAX_BYTES (its start and its end) as for the session sent. */
    private fun compactFiles(dir: File, out: File?): List<Planned> {
        val top = dir.guestFiles { f -> f.isFile && !f.name.startsWith(".") && !f.name.endsWith(".bin") }.orEmpty().sortedBy { it.name }
        val diag = File(dir, EXIT_DIAG_DIR).guestFiles { f -> f.isFile && !f.name.startsWith(".") && !f.name.endsWith(".bin") }.orEmpty().sortedBy { it.name }
        // its game's last picture before it ended (DiagShots exit-*.jpg), small, as it is (shots())
        val exitShots = File(dir, SHOTS_DIR).guestFiles { f -> f.isFile && f.name.startsWith("exit-") && f.name.endsWith(".jpg") }.orEmpty().sortedBy { it.name }
        // Steam's controller log of that run (SessionArtifacts keeps it when the rest of the Steam copy goes): why Steam took a
        // game's virtual pad away (a player's KOTOR 1 pad dropped ~7 s after each launch in three compact sessions, reason in
        // no file); its end, at most STEAM_LOG_KEEP
        val steamCtl = listOfNotNull(File(dir, STEAM_CONTROLLER_LOG).takeIf { it.isFile }).map { f ->
            val kept = if (out == null || f.length() <= STEAM_LOG_KEEP) f else cut(f, File(out, "${dir.name}-steam-${f.name}"), STEAM_LOG_KEEP)
            Planned("${dir.name}/$STEAM_CONTROLLER_LOG", kept, dir.name).also { if (out == null) it.keep = minOf(it.keep, STEAM_LOG_KEEP) }
        }
        // a diagnostic launch's own files: with the per-game logs on, the launch keeps the player's PROTON_LOG_DIR (games/<run>),
        // so the Proton log it ran for lands there, not in exit-diag/ (a player's test74 upload: compact session, no Proton log);
        // each cut like an exit-diag file
        val diagRuns = diagGameRuns(dir).flatMap { run ->
            run.guestFiles { f -> f.isFile && !f.name.startsWith(".") && !f.name.endsWith(".bin") }.orEmpty().sortedBy { it.name }.map { f ->
                val entry = "${dir.name}/$GAMES_DIR/${run.name}/${f.name}"
                val kept = if (out == null || f.length() <= EXIT_DIAG_MAX_BYTES) f else cut(f, File(out, entry.replace('/', '_')), EXIT_DIAG_MAX_BYTES)
                Planned(entry, kept, dir.name).also { it.diag = true; if (out == null) it.keep = minOf(it.keep, EXIT_DIAG_MAX_BYTES) }
            }
        }
        // a failed start's per-game logs (a player log, Black Ops III: 5 starts closed after 1 s in a session that came compact; its
        // games/<run>/steam-<app>.log held the only Wine lines of a start that died before Vulkan): the runs of every title with an
        // exit-diag/<app>-<n>-at-exit file in this session, each file cut like an exit-diag file and kept in the core (diag)
        // EXITSTART 2a: an at-exit note of a player's Stop (its first line says so) is no failed start: its title's NEWEST run only,
        // each file cut to STALL_LOG_MAX_BYTES; a title with a failed start's file too stays a failed start (4 MB, every run)
        val stoppedNames = stoppedNotes(diag)
        val failedApps = diag.filter { it.name !in stoppedNames }.mapNotNull { AT_EXIT_FILE.matchEntire(it.name)?.groupValues?.get(1) }.toSet()
        val stoppedApps = diag.filter { it.name in stoppedNames }.mapNotNull { AT_EXIT_FILE.matchEntire(it.name)?.groupValues?.get(1) }.toSet() - failedApps
        val diagRunNames = diagGameRuns(dir).map { it.name }.toSet()
        val failedRuns = if (failedApps.isEmpty()) emptyList() else File(dir, GAMES_DIR).guestFiles { f ->
            f.isDirectory && f.name !in diagRunNames && failedApps.any { a -> f.name.endsWith("-$a") }
        }.orEmpty().sortedBy { it.name }.flatMap { run ->
            run.guestFiles { f -> f.isFile && !f.name.startsWith(".") && !f.name.endsWith(".bin") }.orEmpty().sortedBy { it.name }.map { f ->
                val entry = "${dir.name}/$GAMES_DIR/${run.name}/${f.name}"
                val kept = if (out == null || f.length() <= EXIT_DIAG_MAX_BYTES) f else cut(f, File(out, entry.replace('/', '_')), EXIT_DIAG_MAX_BYTES)
                Planned(entry, kept, dir.name).also { it.diag = true; if (out == null) it.keep = minOf(it.keep, EXIT_DIAG_MAX_BYTES) }
            }
        }
        // STALL-LOGS (L9): a title whose report shows a frame of STALL_FRAME_MS or more (Slay the Spire: 110-116 s on 5 installs, every
        // session compact, no game log in any upload): its newest STALL_RUNS_MAX runs, each file cut to STALL_LOG_MAX_BYTES, in the core
        val stalledApps = stalledApps(File(dir, "malibridge-report.md")) - failedApps - stoppedApps
        val stalledRuns = if (stalledApps.isEmpty()) emptyList() else File(dir, GAMES_DIR).guestFiles { f ->
            f.isDirectory && f.name !in diagRunNames && stalledApps.any { a -> f.name.endsWith("-$a") }
        }.orEmpty().sortedByDescending { it.name }.take(STALL_RUNS_MAX).sortedBy { it.name }.flatMap { run ->
            run.guestFiles { f -> f.isFile && !f.name.startsWith(".") && !f.name.endsWith(".bin") }.orEmpty().sortedBy { it.name }.map { f ->
                val entry = "${dir.name}/$GAMES_DIR/${run.name}/${f.name}"
                val kept = if (out == null || f.length() <= STALL_LOG_MAX_BYTES) f else cut(f, File(out, entry.replace('/', '_')), STALL_LOG_MAX_BYTES)
                Planned(entry, kept, dir.name).also { it.diag = true; if (out == null) it.keep = minOf(it.keep, STALL_LOG_MAX_BYTES) }
            }
        }
        val stoppedRuns = if (stoppedApps.isEmpty()) emptyList() else stoppedApps.flatMap { a ->
            File(dir, GAMES_DIR).guestFiles { f -> f.isDirectory && f.name !in diagRunNames && f.name.endsWith("-$a") }.orEmpty()
                .sortedByDescending { it.name }.take(1)
        }.sortedBy { it.name }.flatMap { run ->
            run.guestFiles { f -> f.isFile && !f.name.startsWith(".") && !f.name.endsWith(".bin") }.orEmpty().sortedBy { it.name }.map { f ->
                val entry = "${dir.name}/$GAMES_DIR/${run.name}/${f.name}"
                val kept = if (out == null || f.length() <= STALL_LOG_MAX_BYTES) f else cut(f, File(out, entry.replace('/', '_')), STALL_LOG_MAX_BYTES)
                Planned(entry, kept, dir.name).also { it.diag = true; if (out == null) it.keep = minOf(it.keep, STALL_LOG_MAX_BYTES) }
            }
        }
        // Proton's crash report text of that session (proton-crash/, copied at the game's end; never a dump): a player log, two Black
        // Ops III starts whose reports were copied came compact without them (43 sessions in the players' uploads lost theirs).
        // The newest CRASH_REPORTS_MAX, each cut to CRASH_REPORT_MAX_BYTES (start and end), kept in the core (diag)
        val crashes = File(dir, PROTON_CRASH_DIR).guestFiles { f -> f.isFile && !f.name.startsWith(".") && !isDump(f) }.orEmpty()
            .sortedByDescending { it.lastModified() }.take(CRASH_REPORTS_MAX).sortedBy { it.name }.map { f ->
                val entry = "${dir.name}/$PROTON_CRASH_DIR/${f.name}"
                val kept = if (out == null || f.length() <= CRASH_REPORT_MAX_BYTES) f else cut(f, File(out, entry.replace('/', '_')), CRASH_REPORT_MAX_BYTES)
                Planned(entry, kept, dir.name).also { it.diag = true; if (out == null) it.keep = minOf(it.keep, CRASH_REPORT_MAX_BYTES) }
            }
        return top.map { Planned("${dir.name}/${it.name}", it, dir.name) } + steamCtl + diagRuns + failedRuns + stalledRuns + stoppedRuns + crashes +
            exitShots.map { Planned("${dir.name}/$SHOTS_DIR/${it.name}", it, dir.name) } + diag.map { f ->
            val kept = if (out == null || f.length() <= EXIT_DIAG_MAX_BYTES) f else cut(f, File(out, "${dir.name}-$EXIT_DIAG_DIR-${f.name}"), EXIT_DIAG_MAX_BYTES)
            Planned("${dir.name}/$EXIT_DIAG_DIR/${f.name}", kept, dir.name).also { if (out == null) it.keep = minOf(it.keep, EXIT_DIAG_MAX_BYTES) }
        }
    }

    /* A session's game runs (games/<run>/) that were diagnostic launches: droiddeck-game-env's take_exit_diag points the run's
     * logs at the session's exit-diag folder (launch.txt 'DXVK_LOG_PATH=<session>/exit-diag', the only value set to that folder
     * for this launch alone; a normal run says 'none' or the player's own path). */
    private fun diagGameRuns(dir: File): List<File> =
        File(dir, GAMES_DIR).guestFiles { f -> f.isDirectory }.orEmpty().filter { run ->
            val launch = File(run, "launch.txt")
            launch.isFile && runCatching {
                launch.useLines { lines -> lines.take(400).any { it.substringAfter('=', "").trimEnd().endsWith("/$EXIT_DIAG_DIR") } }
            }.getOrDefault(false)
        }.sortedBy { it.name }

    /* The sessions before [folder] written since the last Send logs (LOG-REVIEW P2 and P6.8, a player log: launch 2 wrote Proton's
     * log into session 02's folder, the player sent 03, and 02 never came along): the last 48 h only, at most SINCE_SENT_MAX;
     * before the first Send ever, the newest SINCE_FIRST. Oldest first. */
    internal fun sinceSent(context: Context, folder: File, skip: Set<String>): List<File> {
        val all = SessionPaths.sessionFolders(context)
        val at = all.indexOfFirst { it.canonicalPath == folder.canonicalPath }
        val before = (if (at < 0) all else all.take(at)).filter { it.canonicalPath != folder.canonicalPath && it.canonicalPath !in skip }
        val sent = LogSent.at(context)
        val since = maxOf(sent ?: 0L, System.currentTimeMillis() - SINCE_WINDOW_MS)
        return before.filter { (newestWrite(it) ?: 0L) > since }.takeLast(if (sent == null) SINCE_FIRST else SINCE_SENT_MAX)
    }

    private fun newestWrite(dir: File): Long? = dir.guestWalk().filter { it.isFile }.maxOfOrNull { it.lastModified() }

    internal fun indexText(context: Context, folder: File, plan: Plan): String {
        val f = java.text.SimpleDateFormat("yyyy-MM-dd HH:mm", java.util.Locale.US)
        val b = StringBuilder("MaliBridge Send logs: what is in this zip\n")
        b.append("Made ${f.format(java.util.Date())}; last Send logs ").append(lastSendText(context, f)).append('\n')
        b.append("\nSessions (the one sent first, then the earlier ones since the last Send logs, newest first):\n")
        for ((dir, how) in plan.sessions) {
            val ended = when {
                File(dir, "ended-without-teardown.txt").isFile -> "ended without its teardown"
                File(dir, SessionArtifacts.COMPLETE_MARKER).isFile -> "ended normally"
                else -> "still running or not finished"
            }
            val diag = File(dir, EXIT_DIAG_DIR).guestNames()?.size ?: 0
            val inZip = plan.entries.filter { it.group == dir.name }
            b.append("  ${dir.name}: $how, $ended, ${inZip.size} file(s), ${mb(inZip.sumOf { it.keep })} MB" +
                (if (diag > 0) ", exit-diag $diag file(s)" else "") +
                (SessionEndLog.indexNote(dir)?.let { ", end screen: $it" } ?: "") + "\n")
        }
        val cut = plan.entries.filter { it.keep < it.length }
        if (cut.isNotEmpty()) {
            b.append("\nCut to their start and end for size (raw limit ${mb(HARD_RAW)} MB):\n")
            cut.forEach { b.append("  ${it.name}: ${mb(it.length)} -> ${mb(it.keep)} MB\n") }
        }
        if (plan.left.isNotEmpty()) {
            b.append("\nLeft out for size:\n")
            plan.left.forEach { b.append("  ${it.name} (${mb(it.length)} MB)\n") }
        }
        val shaders = shaders(plan.entries)
        if (shaders.sent.isNotEmpty() || shaders.withheld.isNotEmpty()) {
            b.append("\nShaders as saved (SPIR-V, unscrubbed: no personal data; ${SHADER_MAX shr 10} KB each, ${SHADERS_MAX shr 20} MB in all " +
                "at most): ${shaders.sent.size} file(s)\n")
            shaders.sent.forEach { b.append("  ${it.name} (${maxOf(1L, (it.length + 512) shr 10)} KB)\n") }
            shaders.withheld.forEach { (e, why) -> b.append("  ${e.name}: withheld ($why)\n") }
        }
        val shots = shots(plan.entries)
        if (shots.sent.isNotEmpty() || shots.withheld.isNotEmpty()) {
            b.append("\nGame screenshots (JPEG, the game picture only; ${SHOT_MAX shr 10} KB each, ${SHOTS_MAX shr 20} MB in all at most): " +
                "${shots.sent.size} file(s)\n")
            shots.sent.forEach { b.append("  ${it.name} (${maxOf(1L, (it.length + 512) shr 10)} KB)\n") }
            shots.withheld.forEach { (e, why) -> b.append("  ${e.name}: withheld ($why)\n") }
        }
        val dumps = plan.sessions.flatMap { (dir, _) -> dumps(dir).map { dir to it } }
        if (dumps.isNotEmpty()) {
            b.append("\nCrash dumps kept on the phone (binary, cannot be scrubbed): ${dumps.size}\n")
            dumps.forEach { (dir, f) -> b.append("  ${dir.name}/${f.relativeTo(dir).invariantSeparatorsPath} (${maxOf(1L, (f.length() + 512) shr 10)} KB)\n") }
        }
        // the sent session's "What this phone did not let us read" (device.txt, end section), so the gaps are seen first
        val lines = runCatching { File(folder, "device.txt").readLines() }.getOrNull().orEmpty()
        val at = lines.indexOfLast { it == GAPS_TITLE }
        if (at >= 0) {
            b.append('\n').append(GAPS_TITLE).append(":\n")
            lines.drop(at + 2).takeWhile { it.isNotBlank() }.forEach { b.append("  ").append(it).append('\n') }
        }
        return b.toString()
    }

    /* sent.json (LogSent) is new with this build: a phone that sent from an older one still has the last code and its time
     * (LogUpload.LastCode, TEST22 S10+: "never" on a phone that had sent a player log the day before). */
    private fun lastSendText(context: Context, f: java.text.SimpleDateFormat): String {
        LogSent.at(context)?.let { return f.format(java.util.Date(it)) }
        val code = LogUpload.LastCode.read(context) ?: return "never"
        val at = LogUpload.LastCode.at(context)
        return if (at > 0) "${f.format(java.util.Date(at))} ($code)" else "not recorded (last code $code)"
    }

    /* The Send logs copy of a session's malibridge-report.md with its starts that closed without a frame in its Summary (G1,
     * TEST22 S10+ / a player log: the report is the bridge's and knows nothing of them; exit-diag/<app>-<n>-at-exit*.txt does). The
     * report on disk is not touched (the bridge may still rewrite it); a session without such a file sends its report as it is. */
    private fun reportCopy(dir: File?, src: File, out: File, fex: String? = null, steam: File? = null, card: org.json.JSONObject? = null): File {
        if (dir == null) return src
        val steamDir = steam ?: File(dir, "steam")
        if (card == null && atExitFiles(dir).isEmpty() && fex == null && !File(dir, DisplayModeFloor.SESSION_NOTE).isFile && !steamDir.isDirectory) return src
        return runCatching {
            val text = src.readText()
            val withStarts = reportWithStorage(reportWithSteamLimit(reportWithFloor(reportWithStarts(text, dir), dir), dir, steamDir), dir)
            val withFex = if (fex == null) withStarts else reportWithFex(withStarts, fex)
            val patched = if (card == null) withFex else SessionCard.withMarkdown(withFex, SessionCard.markdown(card))
            if (patched == text) src else File(out, "report-${dir.name}.md").apply { writeText(patched) }
        }.getOrDefault(src)
    }

    /* The Send logs copy of a session's malibridge-report.json with the session card's app part as 'card_app' (SessionCard; the
     * server's own fields untouched). The file on disk is not touched; a report that does not parse goes as it is. */
    private fun reportJsonCopy(dir: File?, src: File, out: File, card: org.json.JSONObject?): File {
        if (dir == null || card == null) return src
        return runCatching {
            val json = org.json.JSONObject(src.readText())
            json.put("card_app", card)
            File(out, "report-${dir.name}.json").apply { writeText(json.toString(2)) }
        }.getOrDefault(src)
    }

    /* a player log (Tomb Raider: Legend 9-18 fps on the Compatibility preset, its 60 cap on a per-game
     * Performance): a FEX setting other than the default was found only in device.txt and the launch headers. One line for the top
     * of the report: the global preset when it is not the default, and every game's own TSO/x87 values, as set when sent. */
    private val FEX_SPEED = linkedMapOf(
        "FEX_TSOENABLED" to "main", "FEX_VECTORTSOENABLED" to "vector", "FEX_MEMCPYSETTSOENABLED" to "memcpy",
        "FEX_HALFBARRIERTSOENABLED" to "half-barrier",
    )
    private const val FEX_X87 = "FEX_X87REDUCEDPRECISION"

    private fun fexValues(values: Map<String, String?>): String {
        val tso = FEX_SPEED.mapNotNull { (key, name) -> values[key]?.let { "$name $it" } }
        val x87 = values[FEX_X87]?.let { if (it == "1") "x87 reduced" else "x87 full" }
        return listOfNotNull(tso.takeIf { it.isNotEmpty() }?.joinToString(" ", prefix = "TSO "), x87).joinToString(", ")
    }

    /** The report's FEX line for the global preset [global] and the games' own values in [config]; null when all is the default. */
    internal fun fexNote(global: String, config: com.droiddeck.launcher.core.GameEnvironment.Config): String? {
        val default = SessionPrefs.DEFAULT_FEX_PRESET
        val expected = com.droiddeck.launcher.core.FexPreset.environment(default)
        val keys = FEX_SPEED.keys + FEX_X87
        val games = config.games.entries
            .sortedWith(compareBy({ it.key.toLongOrNull() ?: Long.MAX_VALUE }, { it.key }))
            .mapNotNull { (id, entries) ->
                val own = entries.filterKeys { it in keys }.filterValues { it != null }
                if (own.isEmpty()) return@mapNotNull null
                val preset = runCatching { com.droiddeck.launcher.core.GameEnvironment.gameFexPreset(config, id) }.getOrNull()
                val name = if (preset == null || preset == com.droiddeck.launcher.core.GameEnvironment.CUSTOM_FEX_PRESET) "own FEX values"
                    else preset.ifEmpty { "FEX defaults" }
                Triple(id, "$id $name (${fexValues(own)})", own.any { (k, v) -> expected[k] != v })
            }
        if (global == default && games.none { it.third }) return null
        val all = when (global) {
            default -> "$default (the default)"
            "" -> "FEX defaults (no preset)"
            else -> "$global (${fexValues(com.droiddeck.launcher.core.FexPreset.environment(global))})"
        }
        return "FEX is not on the default ($default: ${fexValues(expected)}): all games: $all; per game: " +
            (games.joinToString(", ") { it.second }.ifEmpty { "none" }) +
            ". More TSO or full x87 precision costs fps in CPU-bound games; less TSO can break some games. " +
            "The app's settings when these logs were sent."
    }

    /** [report] with one Summary item per line of the session's display-mode floor note (DisplayModeFloor.SESSION_NOTE: a game asked
     *  for a fullscreen mode the game screen was too small for, and its next start gets enough lines). Unchanged without the note. */
    internal fun reportWithFloor(report: String, dir: File): String {
        val items = runCatching { File(dir, DisplayModeFloor.SESSION_NOTE).readLines() }.getOrNull().orEmpty()
            .map { it.trim() }.filter { it.isNotEmpty() }.distinct().take(16)
        return withSummaryItems(report, items)
    }

    private val STEAM_TARGET = Regex("""CGamescopeController: set app target framerate: (\d+)""")
    private val STEAM_LIMIT_OFF = Regex("""CGamescopeController: set framerate limit disabled: (\d)""")
    private val FRAMES_FILE = Regex("""vkbridge-frames-\d+\.txt""")
    private val FRAMES_P50 = Regex("""\bcomm=(\S+) .*\bfps_p50=([\d.]+)""")

    /* a player log (Tab S10+, two games flat at 30 with the GPU ~35 % busy): the report named no limiter while Steam's own client log
     * said 'CGamescopeController: set app target framerate: 30' with the limiter on, Steam's per-game frame limit. [report] with one
     * Summary item when that limit is on and a game's median frame rate sits at it (within 1.5 fps); the newest Steam log that sets a
     * target counts (steamui_system.txt, then .previous.txt). [steam] = the session's steam/ copy, or Steam's own logs for the live
     * session. Unchanged otherwise. */
    internal fun reportWithSteamLimit(report: String, dir: File, steam: File = File(dir, "steam")): String {
        var target = 0
        var off: Int? = null
        var where = ""
        for (name in listOf("steamui_system.txt", "steamui_system.previous.txt")) {
            val lines = runCatching { File(steam, name).readLines() }.getOrNull() ?: continue
            val t = lines.lastOrNull { STEAM_TARGET.containsMatchIn(it) } ?: continue
            target = STEAM_TARGET.find(t)!!.groupValues[1].toInt()
            off = lines.lastOrNull { STEAM_LIMIT_OFF.containsMatchIn(it) }?.let { STEAM_LIMIT_OFF.find(it)!!.groupValues[1].toInt() }
            where = "steam/$name"
            break
        }
        if (target <= 0 || off != 0) return report
        val games = dir.guestFiles { f -> f.isFile && FRAMES_FILE.matches(f.name) }.orEmpty().sortedBy { it.name }.mapNotNull { f ->
            val m = FRAMES_P50.find(runCatching { f.readText() }.getOrDefault("")) ?: return@mapNotNull null
            val comm = m.groupValues[1]
            val p50 = m.groupValues[2].toDoubleOrNull() ?: return@mapNotNull null
            if (comm.startsWith("mangoapp") || comm.startsWith("steamwebhelper") || kotlin.math.abs(p50 - target) > 1.5) null
            else "$comm ran at a median ${m.groupValues[2]} fps"
        }.distinct()
        if (games.isEmpty()) return report
        return withSummaryItems(report, listOf(
            "Steam's own frame limit was on at $target fps ($where: 'CGamescopeController: set app target framerate: $target', limiter on); " +
                games.joinToString(", ") + ", at that limit. It is Steam's per-game setting (Steam's Performance menu, Frame Limit), " +
                "not the bridge"))
    }

    /** STORAGE-LOW (11-21): [report] with one Summary item when device.txt's lowest 'App storage free' is under 2 GB, naming
     *  FEX's 'Unhandled non-JIT atomic' and Wine's 'Exception 0x80000002' lines when a game log of [dir] has them (on a full /data
     *  they mean a mapped page the disk cannot back: G925 tablet start failures, 400 MB free). Unchanged at 2 GB or more. */
    internal fun reportWithStorage(report: String, dir: File): String {
        val text = runCatching { File(dir, "device.txt").readText() }.getOrNull() ?: return report
        val low = STORAGE_FREE.findAll(text).mapNotNull { m ->
            val n = m.groupValues[1].toDoubleOrNull() ?: return@mapNotNull null
            val mul = when (m.groupValues[2]) { "TB" -> 1L shl 40; "GB" -> 1L shl 30; "MB" -> 1L shl 20; "KB" -> 1L shl 10; else -> 1L }
            Pair((n * mul).toLong(), "${m.groupValues[1]} ${m.groupValues[2]}")
        }.minByOrNull { it.first } ?: return report
        if (low.first >= STORAGE_LOW_BYTES) return report
        val seen = storageFullLines(dir)
        val tail = if (seen.isEmpty()) "" else "; a game log has ${seen.joinToString(" and ") { "'$it'" }}, which on a full storage means a " +
            "file-backed page the disk could not back (not a game or bridge fault)"
        return withSummaryItems(report, listOf("app storage was low: ${low.second} free (under 2 GB, device.txt): games and Steam can fail " +
            "to start or crash while loading$tail"))
    }

    private fun storageFullLines(dir: File): List<String> {
        val found = linkedSetOf<String>()
        dir.guestWalk(3).filter { it.isFile && it.name.endsWith(".log") && it.length() < STORAGE_SCAN_MAX }.forEach { f ->
            runCatching { f.useLines { lines -> lines.forEach { l -> STORAGE_FULL_LINES.forEach { if (l.contains(it)) found.add(it) } } } }
        }
        return STORAGE_FULL_LINES.filter { it in found }
    }

    /** [report] with [note] as a quoted line above its Summary (at its top without one). */
    internal fun reportWithFex(report: String, note: String): String {
        val lines = report.split('\n').toMutableList()
        val at = lines.indexOfFirst { SUMMARY.matches(it) }.takeIf { it >= 0 } ?: 0
        lines.addAll(at, listOf("> **$note**", ""))
        return lines.joinToString("\n")
    }

    private fun atExitFiles(dir: File): List<File> =
        File(dir, EXIT_DIAG_DIR).guestFiles { f -> f.isFile && AT_EXIT_NAME.matches(f.name) }.orEmpty().sortedBy { it.name }

    /** [report] with one Summary item per at-exit file of [dir]: the title, its start's clock, and why (the file's "Why:" lines,
     *  Wine's or Proton's reason in plain words with the line), else how it ended. Unchanged without such a file. */
    internal fun reportWithStarts(report: String, dir: File): String {
        val items = atExitFiles(dir).mapNotNull { f ->
            val lines = runCatching { f.bufferedReader().use { r -> generateSequence { r.readLine() }.take(12).toList() } }.getOrNull()
                ?: return@mapNotNull null
            val who = lines.firstOrNull()?.substringBefore(": a start that closed", "")?.takeIf { it.isNotEmpty() } ?: return@mapNotNull null
            val clock = lines.firstNotNullOfOrNull { Regex("""^Alive: \d+ s, started (\d\d:\d\d:\d\d)""").find(it)?.groupValues?.get(1) }
            val why = lines.filter { it.startsWith("Why: ") && !it.startsWith(NO_REASON) }.map { it.removePrefix("Why: ") }
            val how = why.ifEmpty { lines.filter { it.startsWith("How it ended: ") } }.joinToString("; ")
            "start of $who${clock?.let { " at $it" } ?: ""} closed without showing a frame${if (how.isEmpty()) "" else ": $how"} " +
                "($EXIT_DIAG_DIR/${f.name})"
        }
        return withSummaryItems(report, items)
    }

    /** [report] with [items] appended to its numbered Summary list (count in the heading too); unchanged without items or a Summary. */
    private fun withSummaryItems(report: String, items: List<String>): String {
        if (items.isEmpty()) return report
        val lines = report.split('\n').toMutableList()
        val head = lines.indexOfFirst { SUMMARY.matches(it) }
        if (head < 0) return report
        val n = SUMMARY.find(lines[head])!!.groupValues[1].toInt()
        var at = head + 1
        while (at < lines.size && lines[at].isBlank()) at++
        if (n == 0 && at < lines.size && lines[at].startsWith("Nothing to report")) lines.removeAt(at)
        while (at < lines.size && Regex("""^\d+\. """).containsMatchIn(lines[at])) at++
        val total = n + items.size
        lines[head] = "## Summary: $total issue${if (total == 1) "" else "s"}"
        lines.addAll(at, items.mapIndexed { i, item -> "${n + i + 1}. $item" })
        return lines.joinToString("\n")
    }

    private fun mb(bytes: Long) = String.format(java.util.Locale.US, "%.1f", bytes / 1048576.0)

    /* The first part of [f] up to its last whole line within a quarter of [keep], a line saying how much was left out, then its end
     * from the next whole line: a long log keeps how it started and how it ended. A bridge log (vkbridge-*.log, lines 'time process
     * L text') also keeps every warning and error line of the part left out, in order, between the marker and the end (a player log:
     * a 124.7 MB server log cut to 10.9 MB lost the 9 'vkQueueSubmit returned -2' lines of the run): at most a quarter of [keep]
     * and LEVEL_LINES_MAX, the newest when there are more, with how many older ones were left out. They come out of [keep] (the end
     * is that much shorter), so the cut never grows; a log with none of them is cut as before, byte for byte. */
    internal fun cut(f: File, to: File, keep: Long): File {
        java.io.RandomAccessFile(f, "r").use { r ->
            // the size NOW: the plan measured the file earlier and the game may have rotated or rewritten it since (a player's
            // Send logs died with an EOFException in readFully on a head sized from the plan)
            val len = r.length()
            if (len <= keep) {
                to.outputStream().buffered().use { o -> copyUpTo(r, o, len) }
                return to
            }
            val headMax = (keep / 4).coerceAtMost(HEAD_MAX)
            val head = ByteArray(headMax.toInt())
            var got = 0
            while (got < head.size) { val n = r.read(head, got, head.size - got); if (n < 0) break; got += n }
            val last = (got - 1 downTo 0).firstOrNull { head[it] == '\n'.code.toByte() } ?: -1
            val headLen = if (last >= 0) last + 1 else 0
            val room = if (LEVEL_LOG.matches(f.name)) minOf(keep / 4, LEVEL_LINES_MAX) else 0L
            val levels = if (room <= 0) null
                else levelLines(r, headLen.toLong(), len - (keep - headLen - room - LEVEL_MARKS), room).takeIf { it.lines.isNotEmpty() }
            val tailFrom = (len - (keep - headLen - (levels?.let { it.bytes + LEVEL_MARKS } ?: 0L))).coerceAtLeast(headLen.toLong())
            to.outputStream().buffered().use { o ->
                o.write(head, 0, headLen)
                r.seek(tailFrom)
                skipLine(r)
                val tailAt = r.filePointer
                o.write("[${tailAt - headLen} bytes left out]\n".toByteArray())
                if (levels != null) {
                    // the end may start a little before where they were looked for: a line it holds is not repeated
                    val kept = levels.lines.filter { it.first < tailAt }
                    o.write("[${kept.size} warning/error lines from them follow]\n".toByteArray())
                    if (levels.dropped > 0) o.write("[${levels.dropped} more warning/error lines left out]\n".toByteArray())
                    kept.forEach { o.write(it.second) }
                    o.write("[end of the warning/error lines left out]\n".toByteArray())
                }
                copyUpTo(r, o, len)
            }
        }
        return to
    }

    /* From [r]'s position to [end] (a file that grew meanwhile is not read past the size the cut went by), 64 KB at a time; a file
     * that ended sooner just ends the copy. */
    private fun copyUpTo(r: java.io.RandomAccessFile, o: java.io.OutputStream, end: Long) {
        val buf = ByteArray(64 * 1024)
        while (r.filePointer < end) {
            val n = r.read(buf, 0, minOf(buf.size.toLong(), end - r.filePointer).toInt())
            if (n < 0) break
            o.write(buf, 0, n)
        }
    }

    private class Levels {
        /** (where the line starts in the file, the line with its end) in file order. */
        val lines = ArrayDeque<Pair<Long, ByteArray>>()
        var bytes = 0L
        var dropped = 0
    }

    /* The warning and error lines that start in [from, until): one read of that part, 64 KB at a time, each line judged on its first
     * LEVEL_PREFIX bytes; a kept line longer than LEVEL_LINE_MAX is kept cut to it. Over [room] bytes the oldest go. */
    private fun levelLines(r: java.io.RandomAccessFile, from: Long, until: Long, room: Long): Levels {
        val out = Levels()
        val nl = '\n'.code.toByte()
        val buf = ByteArray(64 * 1024)
        val cur = java.io.ByteArrayOutputStream()
        val pre = ByteArray(LEVEL_PREFIX)
        var preLen = 0
        var state = 0  // 0: reading the line's first bytes, 1: a level line (kept), 2: another line (skipped to its end)
        var start = from
        var at = from
        r.seek(from)
        while (start < until) {
            val n = r.read(buf)
            if (n <= 0) break
            var i = 0
            while (i < n) {
                var j = i
                while (j < n && buf[j] != nl) j++
                when (state) {
                    0 -> {
                        val take = minOf(j - i, LEVEL_PREFIX - preLen)
                        System.arraycopy(buf, i, pre, preLen, take)
                        preLen += take
                        if (preLen >= LEVEL_PREFIX || j < n) {
                            if (levelLine(pre, preLen)) {
                                state = 1
                                cur.write(pre, 0, preLen)
                                cur.write(buf, i + take, maxOf(0, minOf(j - i - take, LEVEL_LINE_MAX - cur.size())))
                            } else state = 2
                        }
                    }
                    1 -> cur.write(buf, i, maxOf(0, minOf(j - i, LEVEL_LINE_MAX - cur.size())))
                }
                if (j < n) {
                    if (state == 1) {
                        cur.write(nl.toInt())
                        val line = cur.toByteArray()
                        out.lines.addLast(start to line)
                        out.bytes += line.size
                        while (out.bytes > room && out.lines.isNotEmpty()) { out.bytes -= out.lines.removeFirst().second.size; out.dropped++ }
                    }
                    cur.reset()
                    preLen = 0
                    state = 0
                    start = at + j + 1
                    if (start >= until) break
                }
                i = j + 1
            }
            at += n
        }
        return out
    }

    /* 'time process L ': a first word, a second, then W or E and a space (the bridge's warning and error lines). */
    private fun levelLine(b: ByteArray, len: Int): Boolean {
        val space = ' '.code.toByte()
        val first = (0 until len).firstOrNull { b[it] == space } ?: return false
        if (first == 0) return false
        val second = (first + 1 until len).firstOrNull { b[it] == space } ?: return false
        if (second == first + 1 || second + 2 >= len) return false
        val level = b[second + 1].toInt().toChar()
        return (level == 'W' || level == 'E') && b[second + 2] == space
    }

    const val INDEX = "INDEX.txt"
    private const val REPORT = "malibridge-report.md"
    private const val REPORT_JSON = "malibridge-report.json"
    private val SHADER_DIRS = setOf("failed-spv", "stuck-spirv")
    private const val SHADER_MAX = 256L * 1024
    private const val SHADERS_MAX = 2L shl 20
    private val SPIRV_MAGIC = byteArrayOf(0x03, 0x02, 0x23, 0x07)
    const val SHOTS_DIR = "shots"
    private const val SHOT_MAX = 200L * 1024
    private const val SHOTS_MAX = 2L shl 20
    private val JPEG_MAGIC = byteArrayOf(0xFF.toByte(), 0xD8.toByte(), 0xFF.toByte())
    private const val NO_REASON = "Why: Wine and Proton named no reason"
    private val AT_EXIT_NAME = Regex("""\d+-\d+-at-exit(?:-\d+)?\.txt""")
    private val SUMMARY = Regex("""^## Summary: (\d+) issues?$""")
    private val STORAGE_FREE = Regex("""(?m)^App storage free\s+([0-9.]+) (TB|GB|MB|KB|B)\s*$""")
    private const val STORAGE_LOW_BYTES = 2L shl 30
    private const val STORAGE_SCAN_MAX = 64L shl 20
    private val STORAGE_FULL_LINES = listOf("Unhandled non-JIT atomic", "0x80000002")
    private const val GAPS_TITLE = "What this phone did not let us read"
    private const val FULL = "full (the session sent)"
    private const val FRAMED = "full (the newest session with game frames: the one sent had none)"
    private val HANG_FILE = Regex("hang-[0-9]+\\.txt")
    private const val GAME_FRAMES_EVENT = "\"event\":\"game.frames\""
    private const val EVENTS_MAX = 4L shl 20
    private const val COMPACT = "compact (since the last Send logs)"
    private const val COMPACT_CUT = "compact, its largest files cut to their start and end (over the soft size)"
    private const val CORE_ONLY = "core only (over the soft size)"
    private const val DIAG_ONLY = "exit-diag only (over the size limit)"
    private const val LEFT_OUT = "left out (over the size limit)"
    private const val EXTRAS = "extras"
    // every build packs the full set (DIAG-EVERYTHING R10, SENDLOGS-ONCE A0): the upload worker takes 50 MiB; text deflates 5-10x,
    // JPEG/SPIR-V are capped at 2 MB each
    private const val SOFT_RAW = 12L shl 20
    internal const val HARD_RAW = 32L shl 20
    private const val INDEX_RESERVE = 64L * 1024
    private const val CUT_MIN = 1L shl 20
    private const val HEAD_MAX = 1L shl 20
    private const val CORE_TAIL = 512L * 1024
    /* cut(): a bridge log's warning/error lines from the part left out (T75 logcut) */
    private val LEVEL_LOG = Regex("vkbridge-.*\\.log")
    private const val LEVEL_LINES_MAX = 2L shl 20
    private const val LEVEL_PREFIX = 64
    private const val LEVEL_LINE_MAX = 4096
    private const val LEVEL_MARKS = 256L
    // seh-digest.txt (droiddeck-sehfilter, LOGFLOOD): the exceptions digest of session.log, <= 256 KB, with every exception no
    // handler continued in full; an earlier session over the soft size still brings it
    private val CORE = setOf("ended-without-teardown.txt", "malibridge-report.md", "device.txt", "exits.txt", "boot.txt",
        "session.log", "vkbridge-server.log", "crash.log", "seh-digest.txt")
    private val CORE_TAILED = setOf("session.log", "vkbridge-server.log")
    private const val SINCE_SENT_MAX = 8
    internal const val SINCE_FIRST = 5
    private const val SINCE_WINDOW_MS = 48L * 60 * 60 * 1000

    /** Every entry is scrubbed line by line, whatever its size: a raw copy can carry tokens out of the device.
     * Dot-files other than the folder's markers (.complete, .scrubbed-*: how far the session got, read by log triage) are the
     * app's own working files, never logs: the scrub's temp copy (.<name>.scrub, SessionArtifacts.scrubFile), the Steam-log staging
     * copy (.<name>.copy), the seh digest's temp. a player log: Send logs ran 1 s after the session stopped, while collect() was
     * scrubbing a 256 MB session.log into .session.log.scrub; the half-written temp went in (117.5 MB cut to 30 of the 32 MB) and
     * the real session.log got 1 MB (a player log: exit-diag/.steam-1491000.log.scrub, 4.2 MB, the same way). */
    private fun sessionFiles(folder: File): List<File> = folder.guestWalk { it == folder || !it.name.startsWith(".") }
        .filter { it.isFile && (!it.name.startsWith(".") || SessionArtifacts.isMarker(it.name)) }
        .filterNot { it.parentFile?.name == "steam" && it.length() > STEAM_LOG_MAX_BYTES }
        .filterNot { it.name.endsWith(".bin") } // the black-box rings: binary, rendered to text by the app, never sent
        .filterNot { isDump(it) } // Proton's crash dumps: binary, cannot be scrubbed; INDEX names them
        .toList()

    private fun isDump(f: File) = f.name.endsWith(".dmp") || f.name.endsWith(".mdmp")

    /** Proton's crash dumps (droiddeck-game-env proton_crash_dir) in [folder]: kept on the phone, listed in INDEX.txt. */
    internal fun dumps(folder: File): List<File> =
        folder.guestWalk().filter { it.isFile && isDump(it) }.sortedBy { it.path }.toList()

    /** The session got as far as starting its programs: session.log is written from then on. */
    internal fun ran(folder: File): Boolean = File(folder, "session.log").isFile

    /** The newest session before [folder] that ran, if any. */
    internal fun lastRunBefore(context: Context, folder: File): File? {
        val all = SessionPaths.sessionFolders(context)
        val at = all.indexOfFirst { it.canonicalPath == folder.canonicalPath }
        return (if (at < 0) all else all.take(at)).lastOrNull { it.canonicalPath != folder.canonicalPath && ran(it) }
    }

    /** A12 (SENDLOGS): a game drew in [dir]: DiagShots' "game.frames" event, a game picture, or a hang snapshot (only after frames). */
    internal fun hadGameFrames(dir: File): Boolean {
        val shots = File(dir, SHOTS_DIR).guestNames().orEmpty()
        if (shots.any { it.endsWith(".jpg") } || dir.guestNames().orEmpty().any { HANG_FILE.matches(it) }) return true
        val events = File(dir, "events.jsonl").takeIf { it.isFile && it.length() <= EVENTS_MAX } ?: return false
        return runCatching { events.readText().contains(GAME_FRAMES_EVENT) }.getOrDefault(false)
    }

    /** The newest session before [folder] (other than [skip]) where a game drew, if any. */
    internal fun lastFramedBefore(context: Context, folder: File, skip: File?): File? {
        val all = SessionPaths.sessionFolders(context)
        val at = all.indexOfFirst { it.canonicalPath == folder.canonicalPath }
        return (if (at < 0) all else all.take(at))
            .lastOrNull { it.canonicalPath != folder.canonicalPath && it.canonicalPath != skip?.canonicalPath && hadGameFrames(it) }
    }

    /* The bridge's saved shaders (a player log: failed-spv/ came out as "<unsupported encoding; file withheld>"): SPIR-V under
     * failed-spv/ or stuck-spirv/ is the game's shader bytecode, no personal data, and the evidence of a driver compiler fault.
     * It goes in as it is when it starts with SPIR-V's magic number and fits SHADER_MAX each and SHADERS_MAX in all; anything
     * else there goes through the scrubber as before. */
    internal class Shaders(val sent: List<Planned>, val withheld: List<Pair<Planned, String>>)

    internal fun shaders(entries: List<Planned>): Shaders {
        val sent = ArrayList<Planned>()
        val withheld = ArrayList<Pair<Planned, String>>()
        var total = 0L
        for (e in entries.sortedBy { it.name }) {
            val parent = e.name.substringBeforeLast('/', "").substringAfterLast('/')
            if (parent !in SHADER_DIRS || !e.name.endsWith(".spv") || e.keep < e.length || !isSpirv(e.file)) continue
            when {
                e.length > SHADER_MAX -> withheld += e to "over ${SHADER_MAX shr 10} KB"
                total + e.length > SHADERS_MAX -> withheld += e to "over the ${SHADERS_MAX shr 20} MB for shaders"
                else -> { sent += e; total += e.length }
            }
        }
        return Shaders(sent, withheld)
    }

    /* The game screenshots (DiagShots, DIAG-EVERYTHING R3): JPEG under shots/, the game picture only, taken on test builds with the
     * Diagnostics switch on; the Send dialog says they are included. In as they are (a picture cannot be scrubbed) when the file starts
     * with JPEG's marker and fits SHOT_MAX each and SHOTS_MAX in all, newest first; anything else there goes through the scrubber. */
    internal fun shots(entries: List<Planned>): Shaders {
        val sent = ArrayList<Planned>()
        val withheld = ArrayList<Pair<Planned, String>>()
        var total = 0L
        for (e in entries.sortedByDescending { it.name }) {
            val parent = e.name.substringBeforeLast('/', "").substringAfterLast('/')
            if (parent != SHOTS_DIR || !e.name.endsWith(".jpg") || e.keep < e.length || !isJpeg(e.file)) continue
            when {
                e.length > SHOT_MAX -> withheld += e to "over ${SHOT_MAX shr 10} KB"
                total + e.length > SHOTS_MAX -> withheld += e to "over the ${SHOTS_MAX shr 20} MB for screenshots"
                else -> { sent += e; total += e.length }
            }
        }
        return Shaders(sent.sortedBy { it.name }, withheld.sortedBy { it.first.name })
    }

    private fun isJpeg(f: File): Boolean = runCatching {
        f.inputStream().use { i -> val b = ByteArray(3); i.read(b) == 3 && b.contentEquals(JPEG_MAGIC) }
    }.getOrDefault(false)

    private fun isSpirv(f: File): Boolean = runCatching {
        f.inputStream().use { i -> val b = ByteArray(4); i.read(b) == 4 && b.contentEquals(SPIRV_MAGIC) }
    }.getOrDefault(false)

    /* SEC-063 #1: zip entry names leave the phone too, and the game folders give them the player's own names (My Games/<game>/
     * <SteamID64>/x.ini, a folder named after the account or an e-mail): every name goes through the scrubber the contents go
     * through (LogRedactor.redactForShare: Steam ids, e-mails, the learned account names, tokens), then the characters its markers
     * bring that file systems refuse (<redacted:email>, 76561********1234) become '_'. Two names the scrub made the same get -2, -3. */
    private val ENTRY_UNSAFE = Regex("[<>:\"|?*\\\\]")

    internal fun entryName(name: String): String = LogRedactor.redactForShare(name).replace(ENTRY_UNSAFE, "_")

    private fun uniqueEntry(name: String, used: MutableSet<String>): String {
        val clean = entryName(name)
        if (used.add(clean)) return clean
        val dot = clean.lastIndexOf('.').takeIf { it > clean.lastIndexOf('/') } ?: clean.length
        return generateSequence(2) { it + 1 }.map { clean.substring(0, dot) + "-$it" + clean.substring(dot) }.first { used.add(it) }
    }

    private fun addRaw(z: ZipOutputStream, name: String, f: File, used: MutableSet<String>) {
        z.putNextEntry(ZipEntry(uniqueEntry(name, used)))
        f.inputStream().use { it.copyTo(z) }
        z.closeEntry()
    }

    private fun addEntry(z: ZipOutputStream, name: String, f: File, used: MutableSet<String>) {
        z.putNextEntry(ZipEntry(uniqueEntry(name, used)))
        val w = z.bufferedWriter()
        LogRedactor.scrubForShare(f, w)
        w.flush()
        z.closeEntry()
    }

    /** Steam's own logs folder for the live session without a steam/ copy (as [liveSteamLogs]); null otherwise. */
    private fun liveSteamDir(context: Context, folder: File?): File? =
        if (folder == null || folder != SessionPaths.current() || File(folder, "steam").exists()) null
        else File(SessionPrefs.activeSteamRoot(context), "logs")

    private fun liveSteamLogs(context: Context, folder: File): List<File> {
        if (folder != SessionPaths.current() || File(folder, "steam").exists()) return emptyList()
        val logs = File(SessionPrefs.activeSteamRoot(context), "logs")
        return logs.guestFiles()?.filter { it.isFile && it.length() <= STEAM_LOG_MAX_BYTES }.orEmpty()
    }

    /* Proton's own log (PROTON_LOG=1, the game options' toggle) lands in the guest's home as
     * steam-<appid>.log and is rewritten at each launch: the ones written while this session ran come
     * along, a longer one cut to PROTON_LOG_MAX_BYTES (its start and its end), so a report doesn't need a second ask. */
    private fun protonLogs(context: Context, files: List<File>, out: File?): List<File> {
        val from = files.minOfOrNull { it.lastModified() } ?: return emptyList()
        val to = files.maxOf { it.lastModified() }
        val homes = listOf("root", "root/.droiddeck-x64").map { File(LinuxRuntime.rootDir(context), it) }
        val logs = homes.flatMap { home -> home.guestFiles { f -> f.isFile && PROTON_LOG.matches(f.name) && f.lastModified() in from..to }.orEmpty().toList() }
        return logs.sortedBy { it.name }.map { f -> if (out == null || f.length() <= PROTON_LOG_MAX_BYTES) f else cut(f, File(out, f.name), PROTON_LOG_MAX_BYTES) }
    }

    /* The games' own logs written while this session ran, from their Proton prefixes: Unity's
     * Player.log / Player-prev.log and its crash folders' error.log, Unreal's Saved/Logs and
     * Saved/Crashes, Documents/My Games (SOMA's hpl.log, Frictional's and Bethesda's games), SCS's
     * Documents/<game>/game.log.txt (American Truck Simulator, Euro Truck Simulator 2), and
     * Unreal games that keep Saved/ in their install folder (Black Myth: Wukong's b1/Saved) - the
     * files a report otherwise needs a second ask for. Never a crash dump, only text. A longer one
     * cut to PROTON_LOG_MAX_BYTES (its start and its end). Entry names: <appid>/<path under AppData or the user
     * folder> for a prefix, <appid or "added">/<path under the library> for an install folder. */
    private fun gameLogs(context: Context, files: List<File>, out: File?): List<Pair<File, String>> {
        val from = files.minOfOrNull { it.lastModified() } ?: return emptyList()
        val to = maxOf(files.maxOf { it.lastModified() }, System.currentTimeMillis())
        val steams = listOf("arm64", "x86_64").map { SessionPrefs.steamRoot(context, it) }.filter { it.isDirectory }
        val steam = steams.firstOrNull() ?: return emptyList()
        val found = mutableListOf<Pair<File, String>>()
        val seen = HashSet<String>()
        fun take(candidates: Sequence<File>, name: (File) -> String) {
            for (f in candidates) {
                if (found.size >= GAME_LOGS_MAX) return
                if (!f.isFile || f.lastModified() !in from..to) continue
                // Proton's "My Documents" is a link to "Documents": one copy.
                if (!seen.add(runCatching { f.canonicalPath }.getOrDefault(f.absolutePath))) continue
                val entry = name(f)
                val kept = if (out == null || f.length() <= PROTON_LOG_MAX_BYTES) f else cut(f, File(out, entry.replace('/', '_')), PROTON_LOG_MAX_BYTES)
                found += kept to entry
            }
        }
        for (prefix in steams.flatMap { File(it, "steamapps/compatdata").guestFiles().orEmpty().toList() }) {
            val user = File(prefix, "pfx/drive_c/users/steamuser")
            val appData = File(user, "AppData")
            if (!user.isDirectory) continue
            take(sequenceOf(
                File(appData, "LocalLow").guestFiles().orEmpty().asSequence().flatMap { it.guestFiles().orEmpty().asSequence() }
                    .flatMap { sequenceOf(File(it, "Player.log"), File(it, "Player-prev.log")) },
                File(appData, "Local").guestFiles().orEmpty().asSequence()
                    .flatMap { File(it, "Saved/Logs").guestFiles { f -> f.name.endsWith(".log") }.orEmpty().asSequence() },
                File(appData, "Local").guestFiles().orEmpty().asSequence()
                    .flatMap { File(it, "Saved/Crashes").guestFiles().orEmpty().asSequence() }.flatMap(::unrealCrash),
                File(appData, "Local/Temp").guestFiles().orEmpty().asSequence().flatMap { it.guestFiles().orEmpty().asSequence() }
                    .flatMap { File(it, "Crashes").guestFiles().orEmpty().asSequence() }.map { File(it, "error.log") },
                sequenceOf("Documents", "My Documents").flatMap { docs ->
                    File(user, "$docs/My Games").guestWalk(3)
                        .filter { it.isFile && (it.extension == "log" || it.extension == "txt") }
                },
                // SCS's trucks (American Truck Simulator, Euro Truck Simulator 2) write Documents/<game>/game.log.txt:
                // the renderer's start, its device and any texture or shader it could not make (a player log).
                sequenceOf("Documents", "My Documents").flatMap { docs ->
                    File(user, docs).guestFiles { f -> f.isDirectory }.orEmpty().asSequence().map { File(it, "game.log.txt") }
                },
            ).flatten()) { f -> prefix.name + "/" + f.relativeTo(if (f.startsWith(appData)) appData else user).invariantSeparatorsPath }
        }
        for ((library, appIds) in installLibraries(context, steam)) {
            // Two directory levels per library (<game>/ and <game>/<project>/): a few hundred
            // listings for a big library, and never into the games' own data.
            val saved = library.guestFiles { f -> f.isDirectory }.orEmpty().asSequence().flatMap { game ->
                sequenceOf(File(game, "Saved")) + game.guestFiles { f -> f.isDirectory && f.name !in NOT_PROJECTS }.orEmpty()
                    .asSequence().map { File(it, "Saved") }
            }.filter { it.isDirectory }
            take(saved.flatMap { s ->
                File(s, "Logs").guestFiles { f -> f.name.endsWith(".log") }.orEmpty().asSequence() +
                    File(s, "Crashes").guestFiles().orEmpty().asSequence().flatMap(::unrealCrash)
            }) { f ->
                val path = f.relativeTo(library).invariantSeparatorsPath
                (appIds[path.substringBefore('/')] ?: "added") + "/" + path
            }
        }
        return found
    }

    /* A9 (SENDLOGS, LOGS-056 item 4): the games' own settings, the first thing asked when a game runs badly: Unreal's GameUserSettings.ini
     * and Engine.ini (AppData/Local/<game>/Saved/Config/Windows or WindowsNoEditor), and Documents/My Games .ini and .cfg files (Bethesda's,
     * Frictional's), from the prefixes of
     * the games this session played (a game log of theirs came along, or the last launch header names them) or written while it ran.
     * Unity keeps its settings in the prefix's registry, not in a file of its own: not taken. GAME_CONFIG_MAX_BYTES each (larger ones
     * stay out), GAME_CONFIGS_MAX_BYTES and GAME_CONFIGS_MAX in all. Each copy has the values of name-like keys (user, player, nick,
     * account, e-mail, profile, owner, Steam id) replaced (scrubConfigLine) and then goes through the log scrubber like every entry.
     * Entry names: config/<appid>/<path under AppData or the user folder>. Send-time only: one listing per prefix. */
    private fun gameConfigs(context: Context, files: List<File>, out: File?, played: Set<String>, live: Boolean): List<Pair<File, String>> {
        val from = files.minOfOrNull { it.lastModified() } ?: return emptyList()
        // SEC-063 #4: up to the session's end (its newest file, a minute's grace for a game that saves as it closes), not up to the
        // send: an older session sent later must not pull in the settings of games played after it. A running session: up to now.
        val to = if (live) System.currentTimeMillis() else files.maxOf { it.lastModified() } + CONFIG_END_GRACE_MS
        val found = mutableListOf<Pair<File, String>>()
        val seen = HashSet<String>()
        var total = 0L
        val prefixes = listOf("arm64", "x86_64").map { SessionPrefs.steamRoot(context, it) }.filter { it.isDirectory }
            .flatMap { File(it, "steamapps/compatdata").guestFiles().orEmpty().toList() }
        for (prefix in prefixes) {
            val user = File(prefix, "pfx/drive_c/users/steamuser")
            val appData = File(user, "AppData")
            if (!user.isDirectory) continue
            val candidates = File(appData, "Local").guestFiles().orEmpty().asSequence().flatMap { game ->
                File(game, "Saved/Config").guestFiles { f -> f.isDirectory && f.name.startsWith("Windows") }.orEmpty().asSequence()
                    .flatMap { d -> UNREAL_CONFIGS.asSequence().map { File(d, it) } }
            } + sequenceOf("Documents", "My Documents").flatMap { docs ->
                File(user, "$docs/My Games").guestWalk(4)
                    .filter { it.isFile && (it.extension.equals("ini", true) || it.extension.equals("cfg", true)) }
            }
            for (f in candidates) {
                if (found.size >= GAME_CONFIGS_MAX) return found
                if (!f.isFile || f.length() > GAME_CONFIG_MAX_BYTES || total + f.length() > GAME_CONFIGS_MAX_BYTES) continue
                if (prefix.name !in played && f.lastModified() !in from..to) continue
                if (!seen.add(runCatching { f.canonicalPath }.getOrDefault(f.absolutePath))) continue
                val entry = prefix.name + "/" + f.relativeTo(if (f.startsWith(appData)) appData else user).invariantSeparatorsPath
                val kept = if (out == null) f else runCatching {
                    File(out, "config-" + entry.replace('/', '_')).apply { writeText(f.readLines().joinToString("\n", postfix = "\n", transform = ::scrubConfigLine)) }
                }.getOrNull() ?: continue
                found += kept to entry
                total += f.length()
            }
        }
        return found
    }

    private val CONFIG_PERSONAL = Regex("(?i)^(\\s*[^=;#\\[\\r\\n]*(?:user|player|nick|persona|account|login|e-?mail|profile|owner|steamid)[^=\\r\\n]*=\\s*)(\\S.*)$")
    private val CONFIG_SWITCH = Regex("(?i)\\s*(?:true|false|on|off|yes|no)\\s*")

    /* SEC-063 #3: a key that is a name (Name=, CharacterName=, DisplayName=, LastName=, player_name=), unless it names a thing
     * (FontName, MapName, AdapterName: NOT_A_PERSON, by the part before "name"); and Quake/idTech cfg lines (seta name "x",
     * name "x", seta cl_name "x"). */
    private val CONFIG_NAME_KEY = Regex("^(\\s*((?:[A-Za-z0-9_.]*(?:[a-z0-9]Name|[_.](?:name|Name|NAME)))|name|Name|NAME)\\s*=\\s*)(\\S.*)$")
    private val CONFIG_QUAKE_NAME = Regex("(?i)^(\\s*(?:set[asu]?\\s+)?(?:[a-z0-9]+_)?name\\s+)(\"?)([^\"]+)(\"?)\\s*$")
    private val NOT_A_PERSON = setOf("font", "map", "level", "file", "class", "device", "adapter", "monitor", "gpu",
        "renderer", "driver", "language", "locale", "preset", "quality", "texture", "shader", "mod", "section", "setting", "key", "action",
        "input", "axis", "button", "sound", "audio", "resolution", "mode", "scene", "world", "slot")

    /** A config line with a name-like key keeps its key and loses its value (switch values stay: bShowPlayerHud=True). */
    internal fun scrubConfigLine(line: String): String {
        CONFIG_PERSONAL.matchEntire(line)?.takeUnless { CONFIG_SWITCH.matches(it.groupValues[2]) }
            ?.let { return it.groupValues[1] + "<redacted:config>" }
        CONFIG_NAME_KEY.matchEntire(line)?.takeUnless { CONFIG_SWITCH.matches(it.groupValues[3]) }?.let { m ->
            val thing = m.groupValues[2].dropLast(4).trimEnd('_', '.').split('.', '_').last().lowercase()
            if (thing !in NOT_A_PERSON) return m.groupValues[1] + "<redacted:config>"
        }
        CONFIG_QUAKE_NAME.matchEntire(line)?.let { m -> return m.groupValues[1] + m.groupValues[2] + "<redacted:config>" + m.groupValues[4] }
        return line
    }

    /* LOGS-056 item 5: what the Enhanced switch records reaches Send logs, not only its Share export: Proton's, DXVK's and the
     * bridge's files are in the session folder anyway; the guest's frame/process/game traces are lines inside session.log, whose
     * middle the size plan may cut, so a session with the Enhanced marker also gets them pulled out into enhanced/<name>
     * (HeavyDiagnostics.TRACES; each over TRACE_MAX_BYTES cut to its start and end). Zip only ([out] null = the dialog's count: left
     * out, a whole read of session.log is too slow there); one read of session.log at Send time, only for such a session. */
    private fun enhancedTraces(folder: File, out: File?): List<Pair<File, String>> {
        if (out == null || !File(folder, EnhancedDiagnostics.MANIFEST_FILE).isFile) return emptyList()
        val log = File(folder, "session.log").takeIf { it.isFile } ?: return emptyList()
        val outs = HeavyDiagnostics.TRACES.keys.associateWith { File(out, "trace-${folder.name}-$it") }
        val ok = runCatching {
            val writers = outs.mapValues { it.value.bufferedWriter() }
            try {
                log.bufferedReader().useLines { lines ->
                    lines.forEach { line ->
                        for ((name, prefix) in HeavyDiagnostics.TRACES) {
                            val at = line.indexOf(prefix)
                            if (at >= 0) writers.getValue(name).apply { write(line, at, line.length - at); write("\n") }
                        }
                    }
                }
            } finally {
                writers.values.forEach { runCatching { it.close() } }
            }
        }.onFailure { Log.w("SessionLogShare", "enhanced traces not pulled out of session.log", it) }.isSuccess
        if (!ok) return emptyList()
        return outs.filterValues { it.length() > 0 }.map { (name, f) ->
            (if (f.length() > TRACE_MAX_BYTES) cut(f, File(out, f.name + ".cut"), TRACE_MAX_BYTES) else f) to name
        }
    }

    /* An Unreal crash report folder's text: its logs and CrashContext.runtime-xml, never the .dmp. */
    private fun unrealCrash(dir: File): Sequence<File> =
        dir.guestFiles { f -> f.name.endsWith(".log") || f.name == "CrashContext.runtime-xml" }.orEmpty().asSequence()

    /* Install folders to look in, each with its games' app ids by folder name: Steam's own library,
     * the SD card's and the games folders' Steam libraries, and the added games' folders. */
    private fun installLibraries(context: Context, steam: File): List<Pair<File, Map<String, String>>> {
        val steamRoots = mutableListOf(steam)
        val added = mutableListOf<File>()
        runCatching {
            GameStorage.effective(context)?.let { steamRoots += File(it.path) }
            GameStorage.gamesFolderLibraries(context).forEach { steamRoots += it.host }
            com.droiddeck.launcher.frontend.AddedGames.roots(context).forEach { added += it.host }
        }.onFailure { Log.w("SessionLogShare", "game libraries", it) }
        val out = steamRoots.distinctBy { it.absolutePath }.mapNotNull { root ->
            val apps = File(root, "steamapps")
            val common = File(apps, "common").takeIf { it.isDirectory } ?: return@mapNotNull null
            val ids = HashMap<String, String>()
            apps.guestFiles { f -> APP_MANIFEST.matches(f.name) }.orEmpty().forEach { m ->
                val dir = runCatching { INSTALL_DIR.find(m.readText())?.groupValues?.get(1) }.getOrNull() ?: return@forEach
                ids[dir] = APP_MANIFEST.matchEntire(m.name)!!.groupValues[1]
            }
            common to ids
        }
        return out + added.filter { it.isDirectory }.distinctBy { it.absolutePath }.map { it to emptyMap() }
    }

    /* Exit-at-start diagnostics (droiddeck-game-env take_exit_diag): the launch after a title closed without a frame writes
     * Proton's log (+loaddll, +seh: large) into <session>/exit-diag/. Each file comes along cut to EXIT_DIAG_MAX_BYTES: its start
     * (Proton's header, the exes, an early error box) and its end, where the exit is (a player log: a 1.08 GB log of one unwind loop
     * kept only that loop when the end alone was kept); the cut copies live in the share folder and go with it (pruneShared). */
    private fun exitDiagCut(folder: File, files: List<File>, out: File): Map<File, File> {
        val dir = File(folder, EXIT_DIAG_DIR)
        return files.filter { it.parentFile == dir && it.length() > EXIT_DIAG_MAX_BYTES }
            .associateWith { f -> cut(f, File(out, "$EXIT_DIAG_DIR-${f.name}"), EXIT_DIAG_MAX_BYTES) }
    }

    /* To just after the next line end (RandomAccessFile.readLine reads a byte per call: minutes for a 20 MB line). */
    private fun skipLine(r: java.io.RandomAccessFile) {
        val buf = ByteArray(64 * 1024)
        while (true) {
            val at = r.filePointer
            val n = r.read(buf)
            if (n < 0) return
            val nl = (0 until n).firstOrNull { buf[it] == '\n'.code.toByte() }
            if (nl != null) { r.seek(at + nl + 1); return }
        }
    }

    private val PROTON_LOG = Regex("steam-[0-9]+\\.log")
    private const val GAME_LOGS_MAX = 24
    private const val TRACE_MAX_BYTES = 2L shl 20
    private val UNREAL_CONFIGS = listOf("GameUserSettings.ini", "Engine.ini")
    private const val GAME_CONFIG_MAX_BYTES = 64L * 1024
    private const val GAME_CONFIGS_MAX_BYTES = 512L * 1024
    private const val GAME_CONFIGS_MAX = 16
    private const val CONFIG_END_GRACE_MS = 60_000L
    private val APP_MANIFEST = Regex("appmanifest_([0-9]+)\\.acf")
    private val INSTALL_DIR = Regex("\"installdir\"\\s+\"([^\"]+)\"")
    private val NOT_PROJECTS = setOf("Binaries", "Content", "Engine", "Saved")
    private const val PROTON_LOG_MAX_BYTES = 8L * 1024 * 1024
    private const val STEAM_LOG_MAX_BYTES = 8L * 1024 * 1024
    internal const val STEAM_LOG_KEEP = 256L * 1024
    /* the one Steam log an earlier session keeps (SessionArtifacts) and brings compact: Steam's controller log of that run */
    internal const val STEAM_CONTROLLER_LOG = "steam/controller.txt"
    internal const val STEAM_LOGS_MAX = 4L shl 20
    private const val EXIT_DIAG_DIR = "exit-diag"
    private const val GAMES_DIR = "games"
    /* exit-diag/<app>-<n>-at-exit[-<k>].txt: steam-compatibility write_at_exit's name for a start that failed */
    private val AT_EXIT_FILE = Regex("""(\d+)-\d+-at-exit(?:-\d+)?\.txt""")
    private const val EXIT_DIAG_MAX_BYTES = 4L * 1024 * 1024
    /* An earlier session's Proton crash reports (text: 1.6-6.3 KB in the players' uploads): the newest 8, each at most 64 KB. */
    private const val PROTON_CRASH_DIR = "proton-crash"
    private const val CRASH_REPORTS_MAX = 8
    private const val CRASH_REPORT_MAX_BYTES = 64L * 1024
    /** STALL-LOGS: each file of a stalled title's game run in an earlier compact session is cut to this (its start and its end) */
    internal const val STALL_LOG_MAX_BYTES = 1L * 1024 * 1024
    private val STOPPED_NOTE = Regex("""the player stopped the session \d+ s after the start""")
    private const val STALL_FRAME_MS = 10_000L
    private const val STALL_RUNS_MAX = 2
    private val STALL_APP = Regex("""^### .* \(steam(\d+)\) - pid""")
    private val STALL_FT_MAX = Regex(""" ft_max=(\d+)""")

    const val STORES_DIR = "stores"
    private const val RECENT_DAYS = 7

    internal fun shareDir(context: Context): File = File(context.cacheDir, "share")

    private const val BATTLENET_DIR = "battlenet"

    private fun battleNetLogs(context: Context): List<Pair<String, File>> {
        val drive = File(BattleNet.prefix(context), "pfx/drive_c")
        val data = File(drive, "ProgramData/Battle.net")
        fun logsUnder(dir: File, prefix: String) = dir.guestFiles { f -> f.isDirectory && f.name.startsWith(prefix) }.orEmpty().map { File(it, "Logs") }
        return newest("droiddeck", listOf(File(LinuxRuntime.rootDir(context), "root/.cache/droiddeck/battlenet")), 2, setOf("battlenet.log", "spawned.log")) +
            newest("client", listOf(File(drive, "users/steamuser/AppData/Local/Battle.net/Logs")), 6) +
            newest("agent", listOf(File(data, "Agent/Logs")) + logsUnder(File(data, "Agent"), "Agent."), 10, byDir = true) +
            newest("setup", logsUnder(File(data, "Setup"), ""), 3, byDir = true)
    }

    private fun newest(folder: String, dirs: List<File>, count: Int, names: Set<String>? = null, byDir: Boolean = false): List<Pair<String, File>> {
        val since = System.currentTimeMillis() - RECENT_DAYS * 86_400_000L
        return dirs.flatMap { dir ->
            dir.guestFiles { f -> f.isFile && f.name.endsWith(".log") && (names == null || f.name in names) && f.lastModified() >= since && f.length() <= STEAM_LOG_MAX_BYTES }.orEmpty().toList()
        }.sortedByDescending { it.lastModified() }.take(count).map { f ->
            (if (byDir) "$folder/${f.parentFile?.parentFile?.name}/${f.name}" else "$folder/${f.name}") to f
        }
    }

    private fun recent(dir: File): List<File> {
        val since = System.currentTimeMillis() - RECENT_DAYS * 86_400_000L
        return dir.guestFiles { f -> f.isFile && f.lastModified() >= since }?.sortedBy { it.name }.orEmpty()
    }

    /* Zips handed to another app stay until it has had time to read them ("Resource acquisition
     * failed" on HyperOS when the app's next start cleared the folder mid-share): only old ones go. */
    fun clear(context: Context) {
        pruneShared(shareDir(context))
        File(context.cacheDir, "shared-logs").deleteRecursively()
    }

    private fun pruneShared(dir: File) {
        val before = System.currentTimeMillis() - SHARED_KEEP_MS
        dir.guestFiles()?.filter { it.lastModified() < before }?.forEach { it.deleteRecursively() }
    }

    private const val SHARED_KEEP_MS = 60L * 60 * 1000

    fun shareIntent(context: Context, zip: File): Intent {
        val uri = FileProvider.getUriForFile(context, context.packageName + ".logs", zip)
        val send = Intent(Intent.ACTION_SEND)
            .setType("application/zip")
            .putExtra(Intent.EXTRA_STREAM, uri)
            .putExtra(Intent.EXTRA_SUBJECT, zip.nameWithoutExtension)
            .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        send.clipData = ClipData.newRawUri(zip.name, uri)
        return Intent.createChooser(send, context.getString(R.string.logshare_chooser)).addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
    }

    fun shareEnhancedIntent(context: Context, zips: List<File>): Intent {
        require(zips.isNotEmpty())
        val uris = ArrayList(zips.map { FileProvider.getUriForFile(context, context.packageName + ".logs", it) })
        val send = Intent(Intent.ACTION_SEND_MULTIPLE)
            .setType("application/zip")
            .putParcelableArrayListExtra(Intent.EXTRA_STREAM, uris)
            .putExtra(Intent.EXTRA_SUBJECT, zips.first().name.substringBeforeLast('-'))
            .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        send.clipData = ClipData.newUri(context.contentResolver, zips.first().name, uris.first()).also { clip ->
            for (i in 1 until uris.size) clip.addItem(ClipData.Item(uris[i]))
        }
        return Intent.createChooser(send, context.getString(R.string.logshare_chooser))
            .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
    }
}
