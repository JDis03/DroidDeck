package com.droiddeck.launcher.session

import com.droiddeck.launcher.files.guestDeleteRecursively
import com.droiddeck.launcher.files.guestFiles
import com.droiddeck.launcher.files.guestNames
import com.droiddeck.launcher.files.guestWalk
import com.droiddeck.launcher.core.Hashes
import com.droiddeck.launcher.R
import android.content.Context
import android.os.StatFs
import android.util.Log
import com.droiddeck.launcher.core.Downloader
import com.droiddeck.launcher.core.FileUtils
import com.droiddeck.launcher.runtime.LinuxRuntime
import com.droiddeck.launcher.runtime.NativeGuest
import java.io.File
import java.util.Locale
import org.json.JSONArray
import org.json.JSONObject

object ProtonExtras {
    private const val TAG = "ProtonExtras"
    private const val NEED_BYTES = 4L * 1024 * 1024 * 1024
    private const val RELEASE_PAGE_SIZE = 15
    private const val RELEASES = "https://api.github.com/repos/%s/releases?per_page=$RELEASE_PAGE_SIZE&page=%d"
    private const val RELEASE_PAGES = 5
    private const val REPOSITORY = "https://api.github.com/repos/%s"
    private const val RELEASE_TAG = "https://api.github.com/repos/%s/releases/tags/%s"
    /** The version picker's list: every release of a tool (proton-cachyos 10.0 ARM64 is ~30 releases back). */
    private const val RELEASES_ALL = "https://api.github.com/repos/%s/releases?per_page=100"
    private const val PICKED = "proton-picked"
    private const val IMPORTED = "proton-imported"
    const val CHECK_EVERY_MS = 60L * 60 * 1000
    @Volatile
    var installInProgress = false
    @Volatile var prefetching = false
        private set
    @Volatile private var checkedArchive: Triple<String, Long, Long>? = null
    @Volatile private var checkedDigest: String? = null

    private fun fingerprint(archive: File) = Triple(archive.path, archive.length(), archive.lastModified())
    @Volatile
    private var replacing = false

    class Tool(val id: String, val name: String, val prefix: String, val repo: String, val assetPattern: Regex,
               val prereleases: Boolean = false)

    internal data class Asset(val tag: String, val name: String, val url: String, val sha512: String?, val size: Long,
                             val sha256: String? = null, val releaseName: String = tag)
    internal data class ReleaseFetch(val releases: JSONArray, val complete: Boolean)

    const val OWN = "droiddeck"
    const val BIONIC = "bionic"

    /**
     * The DroidDeck-Proton builds MaliBridge validated on Mali, IN PREFERENCE ORDER: the first is the default, the build the app
     * installs on its own (a fresh install, a player with no validated build) and the guest starts new titles and moves
     * titles on; the others stay validated and selectable (offered as an update in the Proton list, installed when the player
     * asks, never moved to on their own). 11-04: 11-11.10 first, the build tested most (release prep
     * T11); 11-11.11 second (player logs only). The app downloads, installs and updates to these
     * only; a newer upstream build is never fetched on its own (11-04: 11-12.1 appeared upstream on 11-03, v0.5.5.2 put every
     * player's games on it and deleted 11-11.x, and the first player who got it lost most of his games). Written to the guest
     * (/etc/droiddeck/proton-validated, see SessionFiles) for steam-compatibility and droiddeck-proton-extra, which carry the
     * same list as a fallback (tools/tests/test_proton_pin.py checks all three). 11-11.10: G925 tablet 11-04; 11-11.11: 11-11.10
     * plus one 32-bit loader fix, same GE-Proton11-11 base and prefix version, player logs on Mali run games on it. Nexus puts
     * 11-19.12 first (the owner's choice, 2026-12-30): WoW Forever+ asks for it by name (ForeverPlusBundle.PROTON), WoW used about a
     * quarter less CPU on it than on 11-12.1 on the owner's phone, and it is the only one DroidDeck's GitLab has. 11-12.1, the
     * default before, writes the same prefix version (11.0-100).
     */
    val VALIDATED_OWN = listOf("DroidDeck-Proton-11-19.12", "DroidDeck-Proton-11-12.1", "DroidDeck-Proton-11-11.10", "DroidDeck-Proton-11-11.11")
    const val VALIDATED_GUEST_FILE = "etc/droiddeck/proton-validated"
    /** The folders of imported builds, for the guest's Steam menu names (SessionFiles.writeImportedProtons). */
    const val IMPORTED_GUEST_FILE = "etc/droiddeck/proton-imported"

    /** The list in force; null = no pin (the newest upstream build, as before). Tests replace it. */
    @Volatile
    internal var validatedOwn: List<String>? = VALIDATED_OWN

    internal fun isValidated(name: String, validated: List<String>? = validatedOwn): Boolean =
        validated == null || validated.any { versionKey(it) == versionKey(name) }

    /** The newest validated tag, or null when there is no pin. */
    internal fun pinnedLatest(validated: List<String>? = validatedOwn): String? =
        validated?.maxWithOrNull { a, b -> compareVersions(a, b) }

    /** The default validated tag (the first of the list), or null when there is no pin: what the app installs on its own. */
    internal fun pinnedDefault(validated: List<String>? = validatedOwn): String? = validated?.firstOrNull()

    /** The install confirm's name for a release: the tag alone when it names the tool ('DroidDeck-Proton-11-12.8'), else '<tool> <tag>'. */
    internal fun releaseTitle(toolName: String, tag: String): String =
        if (tag.contains(toolName, ignoreCase = true)) tag else "$toolName $tag"

    /** A build MaliBridge has not tested: a DroidDeck-Proton folder outside the validated list (none while the pin is off), or an import. */
    internal fun untestedBuild(dir: String, imported: Boolean, validated: List<String>? = validatedOwn): Boolean =
        imported || validated != null && dir.startsWith("DroidDeck-Proton", ignoreCase = true) && !isValidated(dir, validated)

    /** The Proton list name: an untested build drops the ' (<label>)' mark the guest adds to every tool it adopts, and the
     *  ' (<not tested>)' mark it now gives an untested build in Steam's menu (steam-compatibility display_name); the row
     *  says 'Not tested with MaliBridge' in its own detail line. */
    internal fun listName(name: String, untested: Boolean, compatLabel: String, untestedLabel: String = ""): String {
        if (!untested) return name
        var out = name
        for (label in listOf(compatLabel, untestedLabel)) if (label.isNotEmpty()) out = out.removeSuffix(" ($label)")
        return out
    }

    val tools = listOf(
        Tool("ge", "GE-Proton", "GE-Proton", "GloriousEggroll/proton-ge-custom", Regex("aarch64\\.tar\\.(gz|xz)$")),
        Tool("cachyos", "proton-cachyos", "proton-cachyos", "CachyOS/proton-cachyos", Regex("arm64\\.tar\\.(gz|xz)$")),
        Tool("droiddeck", "DroidDeck-Proton", "DroidDeck-Proton", "Droid-Deck/DroidDeck-Proton", Regex("^DroidDeck-Proton-.*aarch64\\.tar\\.(gz|xz)$")),
        // Bionic (Android libc) Proton started outside the Linux userland; test builds are prereleases. No-proot only.
        Tool(BIONIC, "DroidDeck-Bionic", "DroidDeck-Bionic", "Droid-Deck/DroidDeck-Proton", Regex("^DroidDeck-Bionic-.*aarch64\\.tar\\.(gz|xz)$"), prereleases = true),
    )

    /** The sources offered on this device: DroidDeck-Bionic only with Run without proot on. */
    fun offered(context: Context): List<Tool> =
        tools.filter { it.id != BIONIC || bionicListed(NativeGuest.enabled(context), com.droiddeck.launcher.core.DeviceSupport.vkBridge(context)) }

    /** MaliBridge: DroidDeck-Bionic runs the game on Android's libc, where the bridge's Linux (glibc) Vulkan driver cannot
     *  load, so it is listed only without proot AND without the bridge (never on a Mali, PowerVR or Maleoon phone). */
    internal fun bionicListed(native: Boolean, bridge: Boolean): Boolean = native && !bridge

    private fun home(context: Context) = File(LinuxRuntime.rootDir(context), "root")
    private fun requests(context: Context) = File(home(context), ".dd-proton-extra")
    private fun toolsDir(context: Context) = File(home(context), ".local/share/Steam/compatibilitytools.d")
    private fun releasesFile(context: Context) = File(context.filesDir, "proton-extras.json")
    private fun latestFile(context: Context) = File(context.filesDir, "proton-latest.json")

    fun installed(context: Context, tool: Tool): String? = installedIn(toolsDir(context), tool).lastOrNull()

    fun installedAll(context: Context, tool: Tool): List<String> = installedIn(toolsDir(context), tool)

    internal fun installedIn(dir: File, tool: Tool): List<String> =
        dir.guestFiles()
            ?.filter { it.isDirectory && it.name.startsWith(tool.prefix) && usable(it) }
            ?.map { it.name }
            ?.sortedWith { a, b -> compareVersions(a, b) }
            ?: emptyList()

    private fun usable(dir: File): Boolean {
        val manifest = runCatching { File(dir, "toolmanifest.vdf").readText() }.getOrNull() ?: return false
        val command = Regex("\\\"commandline\\\"\\s+\\\"/?([^\\\" ]+)").find(manifest)?.groupValues?.getOrNull(1) ?: return false
        val compat = runCatching { File(dir, "compatibilitytool.vdf").readText() }.getOrNull() ?: return false
        return Regex("\\\"from_oslist\\\"\\s+\\\"[^\\\"]*windows", RegexOption.IGNORE_CASE).containsMatchIn(compat) &&
            File(dir, command).isFile && File(dir, command).canExecute()
    }

    private val ARCH = Regex("(?i)aarch64|arm64|x86_64|x86-64|amd64")
    private val NUMBER = Regex("\\d+")

    internal fun versionKey(name: String): List<Long> =
        NUMBER.findAll(ARCH.replace(name, " ")).mapNotNull { it.value.toLongOrNull() }.toList()

    internal fun compareVersions(a: String, b: String): Int {
        val x = versionKey(a)
        val y = versionKey(b)
        for (i in 0 until minOf(x.size, y.size)) if (x[i] != y[i]) return x[i].compareTo(y[i])
        return if (x.size != y.size) x.size.compareTo(y.size) else a.compareTo(b)
    }

    internal fun updateFor(installed: List<String>, latest: String?): String? {
        if (latest == null || installed.isEmpty()) return null
        val newest = installed.maxWithOrNull { a, b -> compareVersions(a, b) } ?: return null
        val x = versionKey(latest)
        val y = versionKey(newest)
        for (i in 0 until minOf(x.size, y.size)) if (x[i] != y[i]) return if (x[i] > y[i]) latest else null
        return if (x.size > y.size) latest else null
    }

    fun installedTags(context: Context, tool: Tool): List<String> {
        val recorded = readJson(releasesFile(context))
        return installedAll(context, tool).map { recorded.optString(it).ifEmpty { it } }
    }

    fun update(context: Context, tool: Tool): String? {
        val installed = installedTags(context, tool)
        if (tool.id == OWN && validatedOwn != null) return pinnedUpdate(installed)
        return updateFor(installed, cachedLatest(context, tool))
    }

    /** What the app installs on its own. Under the pin, for DroidDeck-Proton only a validated build for a player who has
     *  DroidDeck-Proton builds but none validated (players v0.5.5.2 moved to 11-12.1); a newer validated build is offered in
     *  the Proton list ([update]) and installed when the player asks, next to the one his games are on. */
    fun autoUpdate(context: Context, tool: Tool): String? {
        if (tool.id != OWN || validatedOwn == null) {
            // A build the player picked in the version picker (or imported) is his choice: it does not pull the newest in on
            // its own. Without picked builds this is exactly update().
            val dirs = installedAll(context, tool)
            if (dirs.none { picked(context, it) }) return update(context, tool)
            val recorded = readJson(releasesFile(context))
            val own = dirs.filterNot { picked(context, it) }.map { recorded.optString(it).ifEmpty { it } }
            return updateFor(own, cachedLatest(context, tool))
        }
        val installed = installedTags(context, tool)
        if (installed.isNotEmpty() && installed.none { isValidated(it) }) return pinnedDefault()
        if (installed.isEmpty() || declined(context)) return null
        val removed = removedByHand(context)
        // Nexus: WoW Forever+ runs on its own build (ForeverPlusBundle.PROTON), installed next to the player's
        com.droiddeck.launcher.runtime.ForeverPlusBundle.protonToInstall(
            com.droiddeck.launcher.runtime.ForeverPlusBundle.installsProton(context), installed, ::versionKey,
        )?.takeIf { versionKey(it) !in removed }?.let { return it }
        return needed(context, tool).firstOrNull { (_, tag) -> versionKey(tag) !in removed }?.second
    }

    /** What the Proton list offers for [tool]: [tag] to install, and the game it is [neededFor] when it is not an update. */
    data class Offer(val tag: String, val neededFor: String? = null)

    /** The update ([update]), or else (DroidDeck-Proton under the pin, some build installed) the validated build an installed game
     *  needs ([needed]), with that game's name. A build the player removed by hand is still offered here (he may want it back). */
    fun offer(context: Context, tool: Tool): Offer? {
        update(context, tool)?.let { return Offer(it) }
        if (tool.id != OWN || validatedOwn == null || installedAll(context, tool).isEmpty()) return null
        val (app, tag) = needed(context, tool).firstOrNull() ?: return null
        return Offer(tag, gameName(context, app))
    }

    private fun gameName(context: Context, app: String): String =
        runCatching { KnownGamesApply.table(context)?.games?.get(app)?.firstOrNull()?.name }.getOrNull()?.takeIf { it.isNotBlank() } ?: "app $app"

    /**
     * Validated DroidDeck-Proton builds that an installed game is started on by the known-games table but that are not installed:
     * (app id, tag). 11-15: Resident Evil 5 runs only on 11-11.10 (its FEX and movie fixes act there); a player with only 11-11.11
     * was told to install 11-11.10 from the Proton list, which offered nothing (it offers only NEWER builds), and the game closed at
     * start in every session. The app installs such a build next to the others ([autoUpdate]); nothing is moved or removed.
     */
    fun needed(context: Context, tool: Tool): List<Pair<String, String>> {
        if (tool.id != OWN) return emptyList()
        val suggested = knownGameTools(File(home(context), KNOWN_GAMES_GUEST))
        if (suggested.isEmpty()) return emptyList()
        val titles = runCatching { KnownGamesApply.installedIds(context) }.getOrDefault(emptySet())
        return neededOwn(suggested, titles, installedAll(context, tool))
    }

    internal fun neededOwn(suggested: Map<String, String>, titles: Set<String>, installed: List<String>,
                           validated: List<String>? = validatedOwn): List<Pair<String, String>> {
        validated ?: return emptyList()
        val have = installed.map { versionKey(it) }.toSet()
        return suggested.filterKeys { it in titles }.entries.sortedBy { it.key.toLongOrNull() ?: Long.MAX_VALUE }.mapNotNull { (app, dir) ->
            if (!dir.startsWith(tools.first { it.id == OWN }.prefix) || versionKey(dir) in have) return@mapNotNull null
            validated.firstOrNull { versionKey(it) == versionKey(dir) }?.let { app to it }
        }.distinctBy { it.second }
    }

    /** The guest's known-games.json (KnownGamesApply): app id -> tool folder, only DroidDeck builds ("valve": false). */
    private fun knownGameTools(file: File): Map<String, String> {
        val games = runCatching { JSONObject(file.readText()) }.getOrNull()?.takeIf { it.optInt("version") == 1 }?.optJSONObject("games")
            ?: return emptyMap()
        return games.keys().asSequence().mapNotNull { app ->
            val request = games.optJSONObject(app) ?: return@mapNotNull null
            if (request.optBoolean("valve", true)) null else request.optString("dir").takeIf { it.isNotEmpty() }?.let { app to it }
        }.toMap()
    }

    private const val KNOWN_GAMES_GUEST = ".local/share/droiddeck-compat/known-games.json"
    private const val REMOVED = "$OWN.removed"

    /** Version keys of DroidDeck-Proton builds the player removed in the Proton list: never installed again on their own. */
    private fun removedByHand(context: Context): Set<List<Long>> =
        (choices(context).getStringSet(REMOVED, emptySet()) ?: emptySet()).map { versionKey(it) }.toSet()

    private fun markRemoved(context: Context, tool: Tool, name: String) {
        if (tool.id != OWN) return
        val now = (choices(context).getStringSet(REMOVED, emptySet()) ?: emptySet()) + name
        choices(context).edit().putStringSet(REMOVED, now).apply()
    }

    /** [tag] was installed again: the removal mark goes. */
    fun forgetRemoved(context: Context, tag: String) {
        val now = choices(context).getStringSet(REMOVED, emptySet()) ?: return
        val left = now.filterNot { versionKey(it) == versionKey(tag) }.toSet()
        if (left.size != now.size) choices(context).edit().putStringSet(REMOVED, left).apply()
    }

    /** Under the pin: the newest validated build when it is newer than every validated build installed, or the default validated
     *  build when the player has DroidDeck-Proton builds but none of them is validated (it is installed NEXT to them; nothing is
     *  moved or removed). */
    internal fun pinnedUpdate(installed: List<String>, validated: List<String>? = validatedOwn): String? {
        val latest = pinnedLatest(validated) ?: return null
        if (installed.isEmpty()) return null
        val good = installed.filter { isValidated(it, validated) }
        if (good.isEmpty()) return pinnedDefault(validated)
        return updateFor(good, latest)
    }

    fun missing(context: Context, tool: Tool): String? =
        if (tool.id == OWN && !declined(context) && installedAll(context, tool).isEmpty()) cachedLatest(context, tool) else null

    private fun choices(context: Context) = context.getSharedPreferences("proton-auto-updates", Context.MODE_PRIVATE)

    fun declined(context: Context): Boolean = choices(context).getBoolean("$OWN.declined", false)

    fun setDeclined(context: Context, declined: Boolean) {
        choices(context).edit().putBoolean("$OWN.declined", declined).apply()
    }

    fun cachedLatest(context: Context, tool: Tool): String? =
        if (tool.id == OWN && validatedOwn != null) pinnedDefault()
        else readJson(latestFile(context)).optJSONObject(tool.id)?.optString("tag")?.ifEmpty { null }

    private val checkLock = Any()
    private const val RETRY_MS = 15L * 60 * 1000
    private const val USER_SETTINGS = "user_settings.py"
    private var lastAttempt = 0L

    fun checkLatest(context: Context, force: Boolean = false, now: Long = System.currentTimeMillis()): Boolean {
        keepBionicCurrent(context)
        synchronized(checkLock) {
            val file = latestFile(context)
            val cache = readJson(file)
            val due = offered(context).filter { tool ->
                if (tool.id == OWN && validatedOwn != null) return@filter false
                val at = cache.optJSONObject(tool.id)?.optLong("at", 0L) ?: 0L
                force || (now - at) !in 0 until CHECK_EVERY_MS
            }
            if (due.isEmpty() || !force && (now - lastAttempt) in 0 until RETRY_MS) return false
            lastAttempt = now
            for (tool in due) {
                updateLatest(cache, tool, releases(tool), now)
            }
            runCatching { file.writeText(cache.toString()) }
            return true
        }
    }

    internal fun recordLatest(latest: JSONObject, tool: Tool, tag: String, now: Long): Boolean {
        val entry = latest.optJSONObject(tool.id)
        val known = entry?.optString("tag")
        if (!known.isNullOrEmpty() && compareVersions(tag, known) < 0) return false
        latest.put(tool.id, JSONObject().put("tag", tag).put("at", now))
        return true
    }

    private fun record(context: Context, tool: Tool, dir: String?, tag: String) {
        runCatching {
            val latest = readJson(latestFile(context))
            if (recordLatest(latest, tool, tag, System.currentTimeMillis())) latestFile(context).writeText(latest.toString())
            if (dir != null) {
                val releases = readJson(releasesFile(context))
                val present = toolsDir(context).guestNames()?.toSet() ?: emptySet()
                releases.keys().asSequence().toList().filter { it !in present }.forEach { releases.remove(it) }
                releasesFile(context).writeText(releases.put(dir, tag).toString())
            }
        }.onFailure { Log.w(TAG, "record ${tool.id} $tag", it) }
    }

    private fun readJson(file: File): JSONObject =
        runCatching { JSONObject(FileUtils.readString(file) ?: "{}") }.getOrDefault(JSONObject())

    fun queued(context: Context, tool: Tool): Boolean =
        requestLines(context).any { it.trim() == tool.id || it.trim().startsWith(tool.id + " ") }

    /** Asks for [tool] through the request file the session script reads at the next session start (droiddeck-proton-extra). */
    fun enqueue(context: Context, tool: Tool) {
        if (queued(context, tool)) return
        val file = requests(context)
        file.parentFile?.mkdirs()
        val line = if (tool.id == OWN) pinnedDefault()?.let { "${tool.id} --tag $it" } ?: tool.id else tool.id
        file.writeText((requestLines(context) + line).joinToString("\n") + "\n")
    }

    fun unqueue(context: Context, tool: Tool) {
        val lines = requestLines(context).filterNot { it.trim() == tool.id || it.trim().startsWith(tool.id + " ") }
        val file = requests(context)
        if (lines.isEmpty()) file.delete()
        else file.writeText(lines.joinToString("\n") + "\n")
    }

    /** The player removes a build in the Proton list (a removed DroidDeck-Proton build is not installed again on its own). */
    fun remove(context: Context, tool: Tool, dir: String? = null) {
        val name = if (dir != null) dir.takeIf { it in installedAll(context, tool) } ?: return else installed(context, tool) ?: return
        markRemoved(context, tool, name)
        if (File(toolsDir(context), name).guestDeleteRecursively()) { ComponentsManager.forgetProton(context, name); unmarkPicked(context, name) }
    }

    // A tool folder can hold links that point out of it (a prefix template's dosdevices/z: -> /), and
    // File.deleteRecursively() follows links into directories: remove each link itself, never what it points to.
    private fun deleteTool(context: Context, name: String): Boolean {
        val dir = File(toolsDir(context), name)
        FileUtils.delete(dir)
        return !dir.exists() && !java.nio.file.Files.isSymbolicLink(dir.toPath())
    }

    fun removeOlder(context: Context, tool: Tool) {
        installedAll(context, tool).dropLast(1).forEach {
            markRemoved(context, tool, it)
            if (File(toolsDir(context), it).guestDeleteRecursively()) { ComponentsManager.forgetProton(context, it); unmarkPicked(context, it) }
        }
    }

    // DroidDeck-Bionic: the default and the game picks name the installed build, also when they were left on one an
    // older app deleted without moving them.
    private fun keepBionicCurrent(context: Context) {
        if (SessionState.running) return
        val tool = tools.firstOrNull { it.id == BIONIC } ?: return
        val newest = installedAll(context, tool).lastOrNull() ?: return
        runCatching { ProtonDefault.keepBionicCurrent(context, tool.prefix, newest) }.onFailure { Log.w(TAG, "bionic default and picks", it) }
    }

    // DroidDeck-Bionic keeps upstream's replace-older (MaliBridge's DroidDeck-Proton builds settle in settleAfterInstall).
    private fun replaceOlder(context: Context, tool: Tool) {
        val all = installedAll(context, tool)
        val newest = all.lastOrNull() ?: return
        val older = all.dropLast(1)
        if (older.isEmpty()) return
        replacing = true
        try {
            for (old in older.asReversed()) {
                if (SessionState.running) break
                if (runCatching { ComponentsManager.carryOver(context, old, newest) }.onFailure { Log.w(TAG, "components of $old", it) }.isFailure) continue
                if (runCatching { keepUserSettings(context, old, newest) }.onFailure { Log.w(TAG, "user settings of $old", it) }.isFailure) continue
                if (runCatching { ProtonDefault.moveGames(context, setOf(old), newest) }.onFailure { Log.w(TAG, "per-game picks of $old", it) }.isFailure) continue
                // DroidDeck-Bionic only: the guest finds no default for a deleted Bionic build and falls back to DroidDeck-Proton
                if (tool.id == BIONIC && runCatching { ProtonDefault.moveDefault(context, setOf(old), newest) }.onFailure { Log.w(TAG, "default pick of $old", it) }.isFailure) continue
                if (deleteTool(context, old)) ComponentsManager.forgetProton(context, old)
                else Log.w(TAG, "could not remove $old")
            }
        } finally {
            replacing = false
        }
    }

    // ---- Version picker: any release of a tool the app already trusts (same repo, asset and checksum rule) ----

    private fun pickedPrefs(context: Context) = context.getSharedPreferences(PICKED, Context.MODE_PRIVATE)

    /** A build the player picked in the version picker or imported: never tidied away, never a reason to install the newest. */
    fun picked(context: Context, dir: String): Boolean = pickedPrefs(context).getBoolean(dir, false)

    /**
     * After the picker installed [tag] into [dir]: the player's pick when it is older than the newest known release of its tool
     * or an installed build of it, and always for a DroidDeck-Proton build MaliBridge did not validate (offered,
     * marked "not tested", and never treated as the build the app runs games on). The newest GE/cachyos is an ordinary install
     * and keeps updating as before.
     */
    internal fun markPicked(context: Context, dir: String, tag: String) {
        val tool = tools.firstOrNull { dir.startsWith(it.prefix) } ?: return
        val untested = tool.id == OWN && validatedOwn != null && !isValidated(tag)
        val newest = (listOfNotNull(readJson(latestFile(context)).optJSONObject(tool.id)?.optString("tag")?.ifEmpty { null },
            pinnedLatest().takeIf { tool.id == OWN }) + installedTags(context, tool)).maxWithOrNull { a, b -> compareVersions(a, b) }
        if (untested || newest != null && compareVersions(tag, newest) < 0) pickedPrefs(context).edit().putBoolean(dir, true).apply()
        else unmarkPicked(context, dir)
    }

    private fun unmarkPicked(context: Context, dir: String) {
        if (pickedPrefs(context).contains(dir)) pickedPrefs(context).edit().remove(dir).apply()
        if (importedPrefs(context).contains(dir)) importedPrefs(context).edit().remove(dir).apply()
    }

    /** One release the picker offers; [newest] = the first of the list; [tested] = validated by MaliBridge (DroidDeck-Proton:
     *  true/false; GE-Proton and proton-cachyos: null, no claim either way). */
    internal data class Choice(val asset: Asset, val newest: Boolean, val tested: Boolean? = null) {
        val tag get() = asset.tag
        val size get() = asset.size
        /** GitHub's sha256 of the archive, or null when the release's sha512 file is what install() checks. */
        val sha256 get() = asset.sha256
    }

    /** Every full release of [tool] in [array] (newest first, as GitHub lists them) with an ARM64 tarball and a checksum
     *  install() can check, DroidDeck-Proton builds MaliBridge did not validate included (they are marked, see [choicesFrom]). */
    internal fun pickAll(tool: Tool, array: JSONArray): List<Asset> =
        (0 until array.length()).mapNotNull { i ->
            val release = array.optJSONObject(i) ?: return@mapNotNull null
            runCatching { pickAsset(tool, JSONArray().put(release), null) }.getOrNull()
                ?.takeIf { it.sha256 != null || it.sha512 != null }
        }

    internal fun choicesFrom(tool: Tool, listed: List<Asset>, installed: List<String>, validated: List<String>? = validatedOwn): List<Choice> =
        listed.mapIndexedNotNull { i, asset ->
            if (installed.any { versionKey(it) == versionKey(asset.tag) }) null
            else Choice(asset, i == 0, if (tool.id == OWN && validated != null) isValidated(asset.tag, validated) else null)
        }

    /** The releases the version picker offers for [tool] (network; call off the main thread). Null: the list could not be read. */
    internal fun releaseChoices(context: Context, tool: Tool): List<Choice>? {
        val body = Downloader.downloadString(RELEASES_ALL.format(tool.repo)) ?: return null
        val listed = runCatching { pickAll(tool, JSONArray(body)) }
            .onFailure { Log.w(TAG, "release list for ${tool.id}", it) }.getOrNull() ?: return null
        return choicesFrom(tool, listed, installedTags(context, tool))
    }

    /** Bytes on disk of an installed build (links not followed). */
    fun diskUse(dir: File): Long =
        dir.guestWalk { !java.nio.file.Files.isSymbolicLink(it.toPath()) || it == dir }
            .filter { it.isFile && !java.nio.file.Files.isSymbolicLink(it.toPath()) }.sumOf { it.length() }

    fun buildDir(context: Context, dir: String): File = File(toolsDir(context), dir)

    /** The picker's exact install: [release] gives exactly [want] with an ARM64 tarball and a checksum, else null. Any
     *  DroidDeck-Proton build is accepted here (the player tapped it); every automatic path keeps the pin ([findLatestAsset]). */
    internal fun exactPick(tool: Tool, release: JSONObject, want: String): Asset? =
        runCatching { pickAsset(tool, JSONArray().put(release), null) }.getOrNull()
            ?.takeIf { versionKey(it.tag) == versionKey(want) && (it.sha256 != null || it.sha512 != null) }

    private fun exactAsset(tool: Tool, want: String): Asset? {
        val body = Downloader.downloadString(RELEASE_TAG.format(tool.repo, want)) ?: return null
        return runCatching { exactPick(tool, JSONObject(body), want) }.onFailure { Log.w(TAG, "release metadata for $want", it) }.getOrNull()
    }

    // ---- Imported builds (ProtonImport) ----

    private fun importedPrefs(context: Context) = context.getSharedPreferences(IMPORTED, Context.MODE_PRIVATE)

    /** Folders of builds the player imported that are still there. */
    fun importedDirs(context: Context): Set<String> =
        importedPrefs(context).all.keys.filter { File(toolsDir(context), it).isDirectory }.toSet()

    /** Imports the Proton build in [input] (a tar.gz/.xz/.zst the player picked); returns the folder. Throws ProtonImport.Refused. */
    fun importBuild(context: Context, input: java.io.InputStream, onProgress: (String, Int) -> Unit): String {
        check(!installInProgress) { context.getString(R.string.pextra_busy) }
        check(!SessionState.running) { context.getString(R.string.pextra_stop_session) }
        check(LinuxRuntime.isInstalled(context)) { context.getString(R.string.user_apps_runtime_required) }
        installInProgress = true
        try {
            onProgress(context.getString(R.string.proton_import_unpacking), -1)
            val tools = toolsDir(context).apply { mkdirs() }
            val done = ProtonImport.import(input, tools, StatFs(tools.path).availableBytes)
            importedPrefs(context).edit().putString(done.dir, done.sha256).apply()
            pickedPrefs(context).edit().putBoolean(done.dir, true).apply()
            Log.i(TAG, "imported ${done.dir} (Steam name ${done.internalName}, ${done.bytes} bytes, sha256 ${done.sha256})")
            return done.dir
        } finally {
            installInProgress = false
        }
    }

    /** Removes an imported build the player chose to remove. */
    fun removeImported(context: Context, dir: String) {
        if (dir !in importedDirs(context) || dir.contains('/') || dir.startsWith(".")) return
        if (File(toolsDir(context), dir).guestDeleteRecursively()) { ComponentsManager.forgetProton(context, dir); unmarkPicked(context, dir) }
    }

    /**
     * After DroidDeck-Proton build [placed] was installed: it takes the DXVK/VKD3D picks and user_settings.py of the build the
     * player used last (when it has none of its own), and older builds that nothing uses any more are removed. Nothing is moved:
     * a game, the default and the app's per-game picks stay on the build they are on (11-04: moving them to a new build broke
     * most of a player's games, and Proton cannot take a prefix back once a newer build upgraded it).
     */
    internal fun settleAfterInstall(context: Context, tool: Tool, placed: String?) {
        val all = installedAll(context, tool)
        val target = placed?.takeIf { it in all } ?: return
        val previous = all.filter { it != target }.maxWithOrNull { a, b -> compareVersions(a, b) }
        if (previous != null) {
            runCatching { ComponentsManager.carryOver(context, previous, target) }.onFailure { Log.w(TAG, "components of $previous", it) }
            runCatching { keepUserSettings(context, previous, target) }.onFailure { Log.w(TAG, "user settings of $previous", it) }
        }
        tidy(context)
    }

    /** Builds of [tool] that may go: not the newest installed, not the newest validated one, not the default one, not one the player
     *  picked in the version picker, and used by nothing. */
    internal fun removable(context: Context, tool: Tool): List<String> {
        val all = installedAll(context, tool)
        if (all.size < 2) return emptyList()
        val default = pinnedDefault()
        // a build the player picked in the version picker stays until he removes it (it is often older and unused yet)
        val keep = setOfNotNull(all.lastOrNull(), all.filter { isValidated(it) }.lastOrNull(),
            default?.let { d -> all.lastOrNull { versionKey(it) == versionKey(d) } }) + all.filter { picked(context, it) } +
            // Nexus: WoW Forever+'s own build does not push out the one Battle.net and the other games run on
            foreverPlusKeeps(all, com.droiddeck.launcher.runtime.ForeverPlusBundle.installsProton(context))
        val used = BuildUse.read(LinuxRuntime.rootDir(context))
        return all.filter { it !in keep && !used.uses(it, internalName(File(toolsDir(context), it))) }
    }

    /** Nexus: with WoW Forever+'s build ([com.droiddeck.launcher.runtime.ForeverPlusBundle.PROTON]) installed by the app, the
     *  newest other validated build stays: Battle.net and the other games keep the build they were on. */
    internal fun foreverPlusKeeps(all: List<String>, installsProton: Boolean): List<String> {
        if (!installsProton) return emptyList()
        val own = versionKey(com.droiddeck.launcher.runtime.ForeverPlusBundle.PROTON)
        return listOfNotNull(all.lastOrNull { versionKey(it) != own && isValidated(it) })
    }

    private val INTERNAL_NAME = Regex("\"compat_tools\"\\s*\\{\\s*\"([^\"]+)\"")

    /** The name Steam knows the tool by (compatibilitytool.vdf's key), or null when it cannot be read. */
    internal fun internalName(dir: File): String? =
        runCatching { INTERNAL_NAME.find(File(dir, "compatibilitytool.vdf").readText())?.groupValues?.get(1) }.getOrNull()

    /** What uses a Proton build: Steam's mapping (config.vdf, every game and the default), steam-compatibility's default and
     *  moves, and the app's own picks (request.json, games.json). Anything that cannot be read counts as "in use". */
    internal class BuildUse(private val texts: List<String>, private val unreadable: Boolean) {
        fun uses(dir: String, internal: String?): Boolean {
            if (unreadable || internal == null) return true
            return texts.any { text -> text.contains("\"$internal\"") || text.contains("\"$dir\"") }
        }

        companion object {
            fun read(root: File): BuildUse {
                val home = File(root, "root")
                val config = File(home, ".local/share/Steam/config/config.vdf")
                val compat = File(home, ".local/share/droiddeck-compat")
                val texts = mutableListOf<String>()
                var unreadable = false
                if (config.exists()) {
                    val text = runCatching { config.readText() }.getOrNull()
                    if (text == null) unreadable = true
                    else Regex("\"CompatToolMapping\"[\\s\\S]*").find(text)?.value?.let { texts.add(it) }
                }
                for (name in listOf("request.json", "games.json", "known-games.json")) {
                    val file = File(compat, name)
                    if (!file.exists()) continue
                    val text = runCatching { file.readText() }.getOrNull()
                    if (text == null) unreadable = true else texts.add(text)
                }
                File(compat, "state.json").takeIf { it.exists() }?.let { file ->
                    val state = runCatching { JSONObject(file.readText()) }.getOrNull()
                    if (state == null) unreadable = true
                    else {
                        // "tools" lists every installed tool and "own_builds" every build ever seen: those say nothing about use.
                        for (key in listOf("default", "auto", "fallbacks", "pending_fallbacks", "new_title_tools", "chosen")) {
                            state.opt(key)?.let { texts.add(JSONObject().put(key, it).toString()) }
                        }
                    }
                }
                return BuildUse(texts, unreadable)
            }
        }
    }

    private fun keepUserSettings(context: Context, old: String, newest: String) {
        val from = File(File(toolsDir(context), old), USER_SETTINGS)
        val to = File(File(toolsDir(context), newest), USER_SETTINGS)
        if (from.isFile && !to.exists()) from.copyTo(to)
    }

    /** Removes DroidDeck-Proton builds that nothing uses (see [removable]); a build a game, the default or a pick is on stays. */
    fun tidy(context: Context) {
        val tool = tools.firstOrNull { it.id == OWN } ?: return
        val gone = removable(context, tool).takeIf { it.isNotEmpty() } ?: return
        replacing = true
        try {
            for (old in gone) {
                if (SessionState.running) break
                if (File(toolsDir(context), old).guestDeleteRecursively()) ComponentsManager.forgetProton(context, old)
                else Log.w(TAG, "could not remove $old")
            }
        } finally {
            replacing = false
        }
    }

    fun tidyNeeded(context: Context): Boolean = tools.firstOrNull { it.id == OWN }?.let { removable(context, it).isNotEmpty() } ?: false

    fun awaitReplacement(timeoutMs: Long) {
        val until = System.currentTimeMillis() + timeoutMs
        while (replacing && System.currentTimeMillis() < until) {
            try { Thread.sleep(50) } catch (_: InterruptedException) { Thread.currentThread().interrupt(); return }
        }
    }

    @Synchronized
    /** [want]: the tag to install (an update the player tapped, or what [autoUpdate] / [missing] named); under the pin a tag
     *  that is not validated is ignored. Null: the default validated build first. */
    /** [exact]: the version picker asked for exactly [want] (any release of the tool with a checksum, see [exactPick]); the build
     *  is marked as the player's pick ([markPicked]) and nothing else changes (no carry-over, no tidy). */
    fun install(context: Context, tool: Tool, onProgress: (String, Int) -> Unit, want: String? = null, exact: Boolean = false,
                cancelled: java.util.function.BooleanSupplier? = null): String? {
        if (installInProgress || prefetching) return context.getString(R.string.pextra_busy)
        installInProgress = true
        return try { installNow(context, tool, onProgress, want, exact, cancelled) } finally { installInProgress = false }
    }

    private fun fetchArchive(context: Context, tool: Tool, asset: Asset, archive: File, onProgress: (String, Int) -> Unit,
                             cancelled: java.util.function.BooleanSupplier? = null): String? {
        val downloading = context.getString(R.string.pextra_downloading, tool.name, asset.tag)
        onProgress(downloading, 0)
        var downloaded = false
        for (attempt in 0 until 5) {
            downloaded = Downloader.downloadFile(asset.url, archive, true, asset.sha256, cancelled) { fraction ->
                onProgress(downloading, if (fraction < 0) -1 else (fraction * 100f).toInt().coerceIn(0, 100))
            }
            if (downloaded) break
            if (cancelled?.asBoolean == true) return context.getString(R.string.pextra_interrupted)
            if (attempt < 4) {
                onProgress(context.getString(R.string.pextra_retrying, attempt + 2, 5), -1)
                try { Thread.sleep(3_000) } catch (_: InterruptedException) {
                    Thread.currentThread().interrupt()
                    return context.getString(R.string.pextra_interrupted)
                }
            }
        }
        if (!downloaded) return context.getString(R.string.pextra_download_failed)
        return null
    }

    /** Downloads the newest build of [tool] ahead of the runtime it installs into; [install] verifies and unpacks it later. */
    @Synchronized
    fun prefetch(context: Context, tool: Tool, onProgress: (String, Int) -> Unit): String? {
        if (installInProgress) return context.getString(R.string.pextra_busy)
        prefetching = true
        try { return prefetchNow(context, tool, onProgress) } finally { prefetching = false }
    }

    private fun prefetchNow(context: Context, tool: Tool, onProgress: (String, Int) -> Unit): String? {
        // MaliBridge: the build fetched ahead is the one install() takes (the validated pin, findLatestAsset)
        val asset = findLatestAsset(tool) ?: return context.getString(R.string.pextra_no_release, tool.name)
        val downloads = File(context.filesDir, "proton-downloads").apply { mkdirs() }
        val archive = File(downloads, "${tool.id}-${asset.name}")
        if (asset.size > 0 && archive.length() > asset.size) archive.delete()
        val missing = (asset.size - archive.length()).coerceAtLeast(0L)
        if (StatFs(context.filesDir.path).availableBytes < NEED_BYTES + missing) return context.getString(R.string.pextra_no_space, tool.name)
        val problem = fetchArchive(context, tool, asset, archive, onProgress)
        checkedArchive = if (problem == null && asset.sha256 != null && asset.size > 0 && archive.length() == asset.size) fingerprint(archive) else null
        checkedDigest = if (checkedArchive != null) asset.sha256 else null
        return problem
    }

    private fun installNow(context: Context, tool: Tool, onProgress: (String, Int) -> Unit, want: String?, exact: Boolean,
                           cancelled: java.util.function.BooleanSupplier? = null): String? {
        if (SessionState.running) return context.getString(R.string.pextra_stop_session)
        if (!LinuxRuntime.isInstalled(context)) return context.getString(R.string.user_apps_runtime_required)

        val asset = (if (exact && want != null) exactAsset(tool, want) else findLatestAsset(tool, want))
            ?: return context.getString(R.string.pextra_no_release, tool.name)
        val downloads = File(context.filesDir, "proton-downloads").apply { mkdirs() }
        val archive = File(downloads, "${tool.id}-${asset.name}")
        if (asset.size > 0 && archive.length() > asset.size) archive.delete()
        val missing = (asset.size - archive.length()).coerceAtLeast(0L)
        if (StatFs(LinuxRuntime.rootDir(context).path).availableBytes < NEED_BYTES + missing) {
            return context.getString(R.string.pextra_no_space, tool.name)
        }

        val checked = asset.sha256 != null && asset.size > 0 && checkedArchive == fingerprint(archive) &&
            checkedDigest.equals(asset.sha256, ignoreCase = true)
        if (!checked) fetchArchive(context, tool, asset, archive, onProgress, cancelled)?.let { return it }
        if (asset.size > 0 && archive.length() != asset.size) {
            if (archive.length() > asset.size) {
                archive.delete()
                return context.getString(R.string.pextra_too_big)
            }
            return context.getString(R.string.pextra_incomplete)
        }

        onProgress(context.getString(R.string.pextra_verifying), -1)
        val verified = when {
            checked -> true
            asset.sha256 != null -> asset.sha256.equals(Hashes.sha256(archive), ignoreCase = true)
            asset.sha512 != null -> {
                val expected = Downloader.downloadDirect(asset.sha512)?.let { Regex("(?i)\\b[0-9a-f]{128}\\b").find(it)?.value }
                    ?: return context.getString(R.string.pextra_checksum_unreadable)
                expected.equals(Hashes.sha512(archive), ignoreCase = true)
            }
            else -> {
                archive.delete()
                return context.getString(R.string.pextra_no_checksum, tool.name, asset.tag)
            }
        }
        if (!verified) {
            archive.delete()
            return context.getString(R.string.pextra_checksum_mismatch)
        }

        if (SessionState.running) return context.getString(R.string.pextra_session_started)
        val installing = context.getString(R.string.pextra_installing, tool.name)
        onProgress(installing, -1)
        return try {
            val root = LinuxRuntime.rootDir(context)
            LinuxRuntime.writeAccounts(context)
            com.droiddeck.launcher.session.SessionFiles.stage(context, root)
            val guest = listOf(
                "/usr/bin/env", "-i", "HOME=/root", "USER=root", "PATH=/usr/local/bin:/usr/bin:/bin",
                "LANG=C.UTF-8", "XDG_DATA_HOME=/root/.local/share",
                "/usr/local/bin/droiddeck-proton-extra", "/root/.local/share/Steam", archive.absolutePath,
            )
            val process = guestProcess(context, guest)
            val child = process.start()
            var placed: String? = null
            child.inputStream.bufferedReader().useLines { lines ->
                lines.forEach { line ->
                    Log.i(TAG, line)
                    line.substringAfter("droiddeck-proton-extra: installed ", "").takeIf { it.isNotEmpty() }?.let { placed = it }
                    if (line.contains("unpacking", ignoreCase = true) || line.contains("adopted", ignoreCase = true)) {
                        onProgress(installing, -1)
                    }
                }
            }
            val status = child.waitFor()
            if (status != 0) context.getString(R.string.pextra_install_failed, tool.name, status)
            else {
                archive.delete()
                unqueue(context, tool)
                record(context, tool, placed, asset.tag)
                if (tool.id == OWN) forgetRemoved(context, asset.tag)
                placed?.let { if (exact) markPicked(context, it, asset.tag) else unmarkPicked(context, it) }
                if (tool.id == OWN && !(exact && placed?.let { picked(context, it) } == true)) settleAfterInstall(context, tool, placed)
                if (tool.id == BIONIC) replaceOlder(context, tool)
                if (EsyncPacks.enabled(context)) {
                    onProgress(context.getString(R.string.esync_fetching), -1)
                    try {
                        EsyncPacks.fetchWanted(context, root, onProgress)
                    } catch (t: Throwable) {
                        Log.w(TAG, "sync pack for ${tool.name}", t)
                    }
                }
                null
            }
        } catch (e: Exception) {
            Log.e(TAG, "install ${tool.id}", e)
            e.message ?: context.getString(R.string.pextra_could_not_install, tool.name)
        }
    }

    /** Under the pin, the tags tried in turn (a release can vanish): [want] when it is validated, then the list in its order. */
    internal fun pinnedTries(want: String?, pinned: List<String>): List<String> =
        (listOfNotNull(want?.let { w -> pinned.firstOrNull { versionKey(it) == versionKey(w) } }) + pinned).distinct()

    private fun findLatestAsset(tool: Tool, want: String? = null): Asset? {
        val pinned = validatedOwn
        if (tool.id == OWN && pinned != null) {
            for (tag in pinnedTries(want, pinned)) {
                val body = Downloader.downloadString(RELEASE_TAG.format(tool.repo, tag)) ?: continue
                val asset = runCatching { pickAsset(tool, JSONArray().put(JSONObject(body)), pinned) }
                    .onFailure { Log.w(TAG, "release metadata for $tag", it) }.getOrNull()
                if (asset != null) return asset
            }
            return null
        }
        // not pinned: upstream's paged release list (#2831/#2864), newest stable release first
        return releases(tool)?.let { pickAsset(tool, it) }
    }

    internal fun guestProcess(context: Context, guest: List<String>): ProcessBuilder {
        val root = LinuxRuntime.rootDir(context)
        val runtimeDir = File(context.filesDir, ".proton-install-rt").apply { mkdirs() }
        return if (com.droiddeck.launcher.runtime.NativeGuest.enabled(context)) {
            com.droiddeck.launcher.runtime.NativeGuest.processBuilder(context, root,
                LinuxRuntime.binds(context, null, runtimeDir, null, null), guest).redirectErrorStream(true)
        } else {
            ProcessBuilder(LinuxRuntime.command(context, null, runtimeDir, null, guest))
                .directory(root)
                .redirectErrorStream(true)
                .also { builder ->
                    val hostEnv = builder.environment()
                    hostEnv["PROOT_LOADER"] = LinuxRuntime.prootLoader(context).path
                    hostEnv["PROOT_TMP_DIR"] = LinuxRuntime.prootTempDir(context).path
                    LinuxRuntime.prootLibraryPath(context).takeIf { it.isNotEmpty() }?.let { hostEnv["LD_LIBRARY_PATH"] = it }
                }
        }
    }

    internal fun releases(tool: Tool): JSONArray? = releases(tool) { page ->
        Downloader.downloadString(RELEASES.format(Locale.ROOT, tool.repo, page))?.let { body ->
            try {
                JSONArray(body)
            } catch (e: Exception) {
                Log.w(TAG, "release metadata for ${tool.id}", e)
                null
            }
        }
    }

    internal fun releases(tool: Tool, fetch: (Int) -> JSONArray?): JSONArray? {
        return releasesResult(tool, fetch, stopAtStable = true)?.releases
    }

    internal fun releasesForRemoval(tool: Tool, fetch: (Int) -> JSONArray? = { page ->
        Downloader.downloadString(RELEASES.format(Locale.ROOT, tool.repo, page))?.let { body ->
            runCatching { JSONArray(body) }.getOrNull()
        }
    }): ReleaseFetch? = releasesResult(tool, fetch, stopAtStable = false)

    /** A release counts as withdrawn only while its repository itself answers: on 2026-12-28 all of Droid-Deck's became 404. */
    internal fun releaseGone(tool: Tool, tag: String, gone: (String) -> Boolean? = Downloader::gone): Boolean =
        gone(RELEASE_TAG.format(Locale.ROOT, tool.repo, java.net.URLEncoder.encode(tag, "UTF-8").replace("+", "%20"))) == true &&
            gone(REPOSITORY.format(Locale.ROOT, tool.repo)) == false

    private fun releasesResult(tool: Tool, fetch: (Int) -> JSONArray?, stopAtStable: Boolean): ReleaseFetch? {
        val all = fetch(1) ?: return null
        var page = 1
        var last = all.length()
        var complete = last < RELEASE_PAGE_SIZE
        while (!complete && page < RELEASE_PAGES && (!stopAtStable || pickAsset(tool, all) == null)) {
            val next = fetch(++page) ?: return null
            for (i in 0 until next.length()) all.put(next.opt(i))
            last = next.length()
            complete = last < RELEASE_PAGE_SIZE
        }
        return ReleaseFetch(all, complete)
    }

    internal fun assets(tool: Tool, array: JSONArray, prerelease: Boolean): List<Asset> {
        val releases = (0 until array.length()).mapNotNull { array.optJSONObject(it) }.filter { !it.optBoolean("draft", false) }
        val stableAt = releases.filter { !it.optBoolean("prerelease", false) }.maxOfOrNull { it.optString("published_at") }.orEmpty()
        return releases
            .filter { it.optBoolean("prerelease", false) == prerelease && (!prerelease || it.optString("published_at") > stableAt) }
            .mapNotNull { assetOf(tool, it, experimental = prerelease) }
    }

    /** The newest stable release's archive; for DroidDeck-Proton under the pin ([validated]) only a validated build's. */
    internal fun pickAsset(tool: Tool, array: JSONArray, validated: List<String>? = if (tool.id == OWN) validatedOwn else null): Asset? {
        val candidates = (0 until array.length()).asSequence()
            .mapNotNull { array.optJSONObject(it) }
            .filter { !it.optBoolean("draft", false) && (tool.prereleases || !it.optBoolean("prerelease", false)) }
            .filter { validated == null || isValidated(it.optString("tag_name"), validated) }
        return candidates.firstNotNullOfOrNull { assetOf(tool, it) }
    }

    internal fun updateLatest(cache: JSONObject, tool: Tool, array: JSONArray?, now: Long) {
        if (array == null) return
        val tag = pickAsset(tool, array)?.tag
        if (tag == null) {
            return
        }
        cache.put(tool.id, JSONObject().put("tag", tag).put("at", now))
    }

    internal fun assetOf(tool: Tool, release: JSONObject, requireChecksum: Boolean = false, experimental: Boolean = false): Asset? = try {
        val assets = release.optJSONArray("assets")
        val entries = assets?.let { list -> (0 until list.length()).mapNotNull { list.optJSONObject(it) } }.orEmpty()
        entries.sortedBy { it.optString("name") }.filter {
            val name = it.optString("name")
            if (experimental && tool.id == OWN) name.startsWith(release.optString("tag_name")) && ExperimentalProtons.TARBALL.containsMatchIn(name) && !ExperimentalProtons.FOREIGN_ARCH.containsMatchIn(name) else tool.assetPattern.containsMatchIn(name)
        }.mapNotNull { archive ->
            val name = archive.optString("name")
            val stem = name.substringBefore(".tar")
            val checksum = entries.firstOrNull {
                it.optString("name").startsWith(stem) && it.optString("name").contains("sha512", ignoreCase = true)
            }?.optString("browser_download_url")?.takeIf { it.startsWith("http") }
            archive.optString("browser_download_url").takeIf { it.startsWith("http") }?.let { url ->
                Asset(release.optString("tag_name"), name, url, checksum, archive.optLong("size", 0L), Hashes.githubSha256(archive.optString("digest")), release.optString("name").ifEmpty { release.optString("tag_name") })
            }
        }.let { found -> if (requireChecksum) found.firstOrNull { it.sha256 != null || it.sha512 != null } else found.firstOrNull() }
    } catch (e: Exception) {
        Log.w(TAG, "release metadata for ${tool.id}", e)
        null
    }

    private fun requestLines(context: Context): List<String> =
        FileUtils.readString(requests(context))?.lines()?.filter { it.isNotBlank() } ?: emptyList()
}
