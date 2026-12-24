package com.droiddeck.launcher.session

import com.droiddeck.launcher.core.Hashes
import com.droiddeck.launcher.R
import android.content.Context
import android.util.Log
import com.droiddeck.launcher.core.Downloader
import com.droiddeck.launcher.core.FileUtils
import com.droiddeck.launcher.core.GameEnvironment
import com.droiddeck.launcher.gpu.AppVulkan
import com.droiddeck.launcher.gpu.GpuInfo
import com.droiddeck.launcher.gpu.SystemVulkanDriver
import com.droiddeck.launcher.runtime.LinuxRuntime
import com.github.luben.zstd.ZstdInputStream
import com.github.luben.zstd.ZstdOutputStream
import org.apache.commons.compress.archivers.tar.TarArchiveEntry
import org.apache.commons.compress.archivers.tar.TarArchiveInputStream
import org.apache.commons.compress.archivers.tar.TarArchiveOutputStream
import org.json.JSONArray
import org.json.JSONObject
import java.io.BufferedInputStream
import java.io.BufferedOutputStream
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream

object ComponentsManager {
    private const val TAG = "Components"
    private const val NIGHTLIES = "The412Banner/Nightlies"
    private const val DD_COMPONENTS = "Droid-Deck/DroidDeck-Components"
    internal const val DD_NIGHTLY = "linux-nightly"
    internal const val DD_BIONIC = "bionic-stable"
    private val RELEASES = linkedMapOf(
        "FexCore-Linux" to "fex",
        "Dxvk-Linux" to "dxvk",
        "Dxvk-arm64ec-Linux" to "dxvk",
        "Dxvk-gplasync-Linux" to "dxvk",
        "Vkd3d-proton-Linux" to "vkd3d",
    )
    private val NIGHTLY_PREFIXES = linkedMapOf("DD-dxvk-" to "dxvk", "DD-vkd3d-proton-" to "vkd3d", "DD-FEXCore-" to "fex")
    private val SOURCES = RELEASES.keys.map { NIGHTLIES to it } + (DD_COMPONENTS to DD_NIGHTLY) + (DD_COMPONENTS to DD_BIONIC)
    private val DOWNLOAD_REPOS = listOf(NIGHTLIES, DD_COMPONENTS)
    private val TYPES = mapOf("FEXCore-Linux" to "fex", "FEXCore-Bionic" to "fex", "DXVK-Linux" to "dxvk", "VKD3D-Linux" to "vkd3d")
    private val TYPE_OF = mapOf("fex" to "FEXCore-Linux", "dxvk" to "DXVK-Linux", "vkd3d" to "VKD3D-Linux")
    val COMPONENTS = listOf("fex", "dxvk", "vkd3d")
    val LABEL = mapOf("fex" to "FEX", "dxvk" to "DXVK", "vkd3d" to "VKD3D-Proton")

    private const val WINE = "files/lib/wine"
    private val FEX_FILES = listOf(
        "$WINE/aarch64-windows/libarm64ecfex.dll",
        "$WINE/aarch64-windows/libwow64fex.dll",
        "$WINE/aarch64-unix/libarm64ecfex.so",
        "$WINE/aarch64-unix/libwow64fex.so",
    )
    private val COMP_DIR = mapOf("dxvk" to "$WINE/dxvk", "vkd3d" to "$WINE/vkd3d-proton")
    private val PE_ARCHES = listOf("aarch64-windows", "i386-windows")
    private val COMP_DLLS = mapOf(
        "dxvk" to setOf("d3d8.dll", "d3d9.dll", "d3d10.dll", "d3d10_1.dll", "d3d10core.dll", "d3d11.dll", "dxgi.dll"),
        "vkd3d" to setOf("d3d12.dll", "d3d12core.dll"),
    )
    private const val PLUGIN_DATA = "root/homebrew/data/decky-components-manager"

    data class Proton(val id: String, val name: String, val dir: File, val guestPath: String, val version: String, val valve: Boolean)
    data class Component(
        val detected: String,
        val detail: String,
        val inUse: String,
        val selected: String,
        val activeFile: String?,
        val queued: String?,
    )
    data class Original(val comp: String, val protonVersion: String, val label: String, val size: Long)
    data class Package(val file: String, val comp: String, val version: String, val description: String, val size: Long,
        /** Set by importPackage only: [IMPORT_NEW], [IMPORT_REPLACED] (same name, other content) or [IMPORT_UNCHANGED] (same bytes). */
        val importOutcome: String = "")
    data class CatalogItem(val file: String, val comp: String, val release: String, val url: String, val size: Long, val digest: String)
    data class ProtonView(
        val proton: Proton, val components: Map<String, Component>, val originals: List<Original>, val inUseByGame: Boolean,
        val reappliedAt: Long = 0,
        val sync: EsyncPacks.ToolState? = null,
    )
    data class Snapshot(val protons: List<ProtonView>, val packages: List<Package>)
    data class Catalog(val items: List<CatalogItem>, val fetchedAt: Long)

    private val lock = Any()


    private fun root(context: Context) = LinuxRuntime.rootDir(context)
    private fun steam(context: Context) = File(root(context), "root/.local/share/Steam")
    fun steamLogs(context: Context) = File(steam(context), "logs")
    private fun host(context: Context, guest: String) = File(root(context), guest.removePrefix("/"))
    private fun dataDir(context: Context) = File(context.filesDir, "components").apply { mkdirs() }
    private fun packagesDir(context: Context) = File(dataDir(context), "packages").apply { mkdirs() }
    private fun originalsDir(context: Context) = File(dataDir(context), "originals").apply { mkdirs() }
    private fun stateFile(context: Context) = File(dataDir(context), "state.json")
    private fun catalogFile(context: Context) = File(dataDir(context), "catalog.json")
    private const val LAUNCH_DIR = "root/.local/share/droiddeck-components"
    private const val LEGACY_LAUNCH_DIR = "root/.local/share/bannerlator-components"
    private fun launchDir(context: Context): File {
        migrateLaunchDir(context)
        return File(root(context), LAUNCH_DIR)
    }

    fun migrateLaunchDir(context: Context) = synchronized(lock) {
        val legacy = File(root(context), LEGACY_LAUNCH_DIR)
        val dir = File(root(context), LAUNCH_DIR)
        if (!legacy.isDirectory || dir.exists() || !legacy.renameTo(dir)) return@synchronized
        val desired = File(dir, "desired.tsv")
        val text = FileUtils.readString(desired) ?: return@synchronized
        val staged = File(dir, "desired.tsv.staged")
        if (!FileUtils.writeString(staged, text.replace("/$LEGACY_LAUNCH_DIR/", "/$LAUNCH_DIR/")) || !staged.renameTo(desired)) staged.delete()
    }

    fun safeName(s: String): String = s.replace(Regex("[^A-Za-z0-9._+-]+"), "_").trim('_').ifEmpty { "unnamed" }


    private fun pendingStateFile(context: Context) = File(dataDir(context), "state.pending.json")

    private fun loadState(context: Context): JSONObject {
        recoverState(context)
        return runCatching { JSONObject(stateFile(context).readText()) }.getOrElse { JSONObject() }.apply {
            if (!has("active")) put("active", JSONObject())
            if (!has("queued")) put("queued", JSONObject())
            if (!has("profiles")) put("profiles", JSONObject())
        }
    }

    private fun writeStateFile(file: File, text: String) {
        val tmp = File(file.parentFile, file.name + ".tmp")
        try {
            writeSynced(tmp, text)
            check(tmp.renameTo(file)) { "Could not save component selections: ${file.name}" }
        } finally {
            tmp.delete()
        }
    }

    private fun writeSynced(file: File, text: String) {
        FileOutputStream(file).use {
            it.write(text.toByteArray(Charsets.UTF_8))
            it.fd.sync()
        }
    }

    private fun recoverState(context: Context) {
        val pending = pendingStateFile(context)
        if (!pending.exists()) return
        val transaction = JSONObject(pending.readText())
        val state = transaction.getJSONObject("state")
        val expected = transaction.getString("launchSha256")
        val published = File(launchDir(context), "desired.tsv")
        val staged = File(launchDir(context), "desired.tsv.tmp")
        if (!staged.exists() && published.isFile && Hashes.sha256(published) == expected) {
            writeStateFile(stateFile(context), state.toString(2))
            Log.i(TAG, "recovered published component selections")
        } else {
            Log.i(TAG, "discarded unpublished component selections")
        }
        check(pending.delete()) { "Could not finish component selection recovery" }
        if (staged.exists()) check(staged.delete()) { "Could not remove unpublished component selections" }
    }

    private fun saveState(context: Context, state: JSONObject, prepared: PreparedLaunchState = prepareLaunchState(context, state)) {
        val dir = launchDir(context)
        val tmp = File(dir, "desired.tsv.tmp")
        try {
            writeSynced(tmp, prepared.text)
            writeStateFile(pendingStateFile(context), JSONObject()
                .put("state", state)
                .put("launchSha256", Hashes.sha256(tmp))
                .toString())
            check(tmp.renameTo(File(dir, "desired.tsv"))) { "Could not publish component selections" }
            writeStateFile(stateFile(context), state.toString(2))
            check(pendingStateFile(context).delete()) { "Could not finish saving component selections" }
        } finally {
            if (!pendingStateFile(context).exists()) tmp.delete()
        }
        File(dir, "store").listFiles()?.filter { it.isDirectory && it.name !in prepared.keep }
            ?.forEach { it.deleteRecursively() }
    }

    fun republish(context: Context): Boolean = synchronized(lock) {
        recoverState(context)
        val saved = stateFile(context)
        if (saved.exists() && runCatching { JSONObject(saved.readText()) }.isFailure) return false
        val state = loadState(context)
        val prepared = prepareLaunchState(context, state)
        if ((FileUtils.readString(File(launchDir(context), "desired.tsv")) ?: "") == prepared.text) return false
        saveState(context, state, prepared)
        true
    }

    private fun JSONObject.sub(key: String): JSONObject = optJSONObject(key) ?: JSONObject().also { put(key, it) }

    private fun rememberProfiledComponent(state: JSONObject, comp: String) {
        val profiled = state.optJSONArray("profiledComponents")?.let { values ->
            (0 until values.length()).mapNotNull { values.optString(it).takeIf(COMPONENTS::contains) }
        }.orEmpty().toMutableSet()
        if (profiled.add(comp)) state.put("profiledComponents", JSONArray(profiled.sorted()))
    }

    fun gameComponents(context: Context, scope: String): Map<String, String> = synchronized(lock) {
        val profile = loadState(context).sub("profiles").optJSONObject(scope) ?: return emptyMap()
        COMPONENTS.mapNotNull { comp -> profile.optString(comp).takeIf(String::isNotEmpty)?.let { comp to it } }.toMap()
    }

    fun setGameComponent(context: Context, scope: String, comp: String, file: String?) {
        setGameComponent(context, scope, comp, file) { runtimeManaged(context, it) }
        if (comp == "fex" && file != null) fetchFexTwin(context, safeName(file))
    }

    // Twin downloads in flight: one worker per name, so two profile changes cannot share one partial download.
    private val twinDownloads = HashSet<String>()

    private fun fetchFexTwin(context: Context, file: String) {
        val twin = fexTwin(file) ?: return
        if (protons(context).all { fexFits(it.dir.name, file) }) return
        synchronized(lock) { if (isStored(context, twin) || !twinDownloads.add(twin)) return }
        val app = context.applicationContext
        Thread({
            try {
                runCatching {
                    val item = catalogItem(app, twin, if (bionicFex(twin)) DD_BIONIC else "FexCore-Linux")
                    if (item == null) Log.i(TAG, "$twin is not listed")
                    else {
                        download(app, item) {}
                        republish(app)
                    }
                }.onFailure { Log.w(TAG, "download $twin", it) }
            } finally {
                synchronized(lock) { twinDownloads.remove(twin) }
            }
        }, "fex-twin").start()
    }

    internal fun setGameComponent(context: Context, scope: String, comp: String, file: String?, managed: (String) -> Boolean) = synchronized(lock) {
        require(scope.matches(Regex("[1-9][0-9]{0,9}")) && scope.toLong() <= 4294967295L)
        require(comp in COMPONENTS)
        if (file != null) requireSelectable(context, comp, managed)
        val state = loadState(context)
        val profiles = state.sub("profiles")
        val profile = profiles.optJSONObject(scope) ?: JSONObject().also { profiles.put(scope, it) }
        if (file == null) {
            if (profile.optString(comp).isNotEmpty()) rememberProfiledComponent(state, comp)
            profile.remove(comp)
            if (profile.length() == 0) profiles.remove(scope)
        } else {
            val name = safeName(file)
            val wcp = File(packagesDir(context), name)
            require(packageInfo(context, wcp).comp == comp)
            for (proton in protons(context)) ensureOriginal(context, proton, comp, state)
            rememberProfiledComponent(state, comp)
            profile.put(comp, name)
        }
        saveState(context, state)
    }

    private const val STOCK_ROWS_MARKER = ".launch-rows-stock-1"

    /**
     * Once: writes the launch table again, so rows made before a
     * package's missing DLLs went back to the Proton's own copy (they removed d3d8.dll at every launch)
     * become restores. Later saves keep it current.
     */
    fun republishOnce(context: Context) = synchronized(lock) {
        val marker = File(dataDir(context), STOCK_ROWS_MARKER)
        if (marker.isFile) return@synchronized
        if (stateFile(context).isFile) saveState(context, loadState(context))
        marker.writeText("1\n")
    }

    fun hasPackage(context: Context, file: String): Boolean =
        File(packagesDir(context), safeName(file)).let { it.isFile && runCatching { packageInfo(context, it) }.isSuccess }

    /** Downloads a package from the Nightlies listing when it is not here yet; null when it is here now, else why not. */
    fun fetchPackage(context: Context, comp: String, file: String, release: String): String? =
        missingPackage(context, ForcedPackage(emptySet(), comp, file, release),
            { f, r -> catalogItem(context, f, r) }, { download(context, it) {} })

    /**
     * The automatic DXVK of a bridge session (bridgeDxvk) fetched ahead, before any Proton is there to
     * take it: on a first session the client downloads its Proton later, and ensureForcedPackages then
     * only has to swap it in. null when nothing is wanted or it is here.
     */
    fun prefetchAutoDxvk(context: Context): String? {
        if (!com.droiddeck.launcher.core.DeviceSupport.vkBridge(context) || SessionPrefs.bridgeProtonDxvk(context)) return null
        val rule = bridgeDxvk(AppVulkan.detect(context)) ?: return null
        return fetchPackage(context, rule.comp, rule.file, rule.release)
    }

    /** Whether this session's Vulkan wants an automatic DXVK (bridgeDxvk), with the player's setting allowing it. */
    fun autoDxvkWanted(context: Context): Boolean =
        com.droiddeck.launcher.core.DeviceSupport.vkBridge(context) && !SessionPrefs.bridgeProtonDxvk(context) &&
            !com.droiddeck.launcher.core.DeviceSupport.adreno() && bridgeDxvk(AppVulkan.detect(context)) != null

    /** Whether an automatic choice waits for its Proton to be free (swap(auto = true) while a game ran). */
    fun autoQueued(context: Context): Boolean = synchronized(lock) {
        if (!pendingStateFile(context).exists() && !stateFile(context).isFile) return false
        autoQueuedIn(loadState(context))
    }

    internal fun autoQueuedIn(state: JSONObject): Boolean {
        val queued = state.optJSONObject("queued") ?: return false
        return queued.keys().asSequence().any { pid ->
            val comps = queued.optJSONObject(pid) ?: return@any false
            comps.keys().asSequence().any { comps.optJSONObject(it)?.optBoolean("auto") == true }
        }
    }

    fun clearGameComponents(context: Context, scope: String) = synchronized(lock) {
        require(GameEnvironment.validScope(scope))
        val state = loadState(context)
        val profiles = state.sub("profiles")
        profiles.optJSONObject(scope)?.let { profile ->
            COMPONENTS.filter { profile.optString(it).isNotEmpty() }
                .forEach { rememberProfiledComponent(state, it) }
        }
        profiles.remove(scope)
        saveState(context, state)
    }

    private val UNPINNED_FEX = Regex("""(?i)FEXCore-\d+(?:\.\d+)*-d2rfix\d+-linux\.wcp""")

    fun migrateBattleNetFex(context: Context) = synchronized(lock) {
        val marker = File(dataDir(context), ".battlenet-fex-unpinned")
        if (marker.isFile) return@synchronized
        migratePlugin(context)
        val scope = com.droiddeck.launcher.runtime.BattleNet.APP_ID.toString()
        if (gameComponents(context, scope)["fex"]?.let(UNPINNED_FEX::matches) == true) {
            setGameComponent(context, scope, "fex", null)
            Log.i(TAG, "Battle.net follows the selected FEX again")
        }
        marker.writeText("1\n")
    }

    private fun migratePlugin(context: Context) {
        val marker = File(dataDir(context), ".plugin-imported")
        if (marker.isFile) return
        val plugin = File(root(context), PLUGIN_DATA)
        if (plugin.isDirectory) {
            runCatching {
                File(plugin, "packages").listFiles()?.forEach { f ->
                    if (f.isFile && f.name.endsWith(".wcp")) {
                        val dst = File(packagesDir(context), f.name)
                        if (!dst.exists()) f.copyTo(dst)
                    }
                }
                val originals = File(plugin, "originals")
                if (originals.isDirectory) originals.copyRecursively(originalsDir(context), overwrite = false)
                val ps = File(plugin, "state.json")
                if (ps.isFile && !stateFile(context).isFile) ps.copyTo(stateFile(context))
                Log.i(TAG, "took over the Decky plugin's data from $plugin")
            }.onFailure { Log.w(TAG, "plugin data import", it) }
        }
        marker.writeText("1\n")
    }


    private fun libraryRoots(context: Context): List<File> {
        val roots = mutableListOf(steam(context))
        val vdf = File(steam(context), "steamapps/libraryfolders.vdf")
        runCatching {
            Regex("\"path\"\\s+\"([^\"]+)\"").findAll(vdf.readText()).forEach {
                val h = host(context, it.groupValues[1])
                if (roots.none { r -> r.canonicalPath == h.canonicalPath }) roots.add(h)
            }
        }
        return roots
    }

    private fun displayName(dir: File): String = runCatching {
        Regex("\"display_name\"\\s+\"([^\"]+)\"").find(File(dir, "compatibilitytool.vdf").readText())?.groupValues?.get(1)
    }.getOrNull() ?: dir.name

    private fun protonVersion(dir: File): String = runCatching {
        val parts = File(dir, "version").useLines { it.firstOrNull() ?: "" }.trim().split(Regex("\\s+"))
        if (parts.size > 1) parts[1] else parts.firstOrNull()?.ifEmpty { null } ?: "unknown"
    }.getOrDefault("unknown")

    /** A folder the Proton list shows (and offers to remove): files/lib/wine and a proton script. ProtonImport accepts only these. */
    internal fun isProtonDir(dir: File): Boolean = File(dir, WINE).isDirectory && File(dir, "proton").isFile

    /** Upstream's name for [isProtonDir] (#2864, experimental Proton from a .zip): the same check. */
    internal fun isProtonTree(dir: File): Boolean = isProtonDir(dir)

    fun protons(context: Context): List<Proton> {
        val found = LinkedHashMap<String, Proton>()
        val bases = listOf(File(steam(context), "compatibilitytools.d") to false) +
            libraryRoots(context).map { File(it, "steamapps/common") to true }
        val rootPath = root(context).absolutePath.trimEnd('/')
        for ((base, valve) in bases) {
            val entries = base.listFiles()?.sortedBy { it.name } ?: continue
            for (dir in entries) {
                if (!isProtonDir(dir)) continue
                val real = runCatching { dir.canonicalPath }.getOrDefault(dir.path)
                if (found.containsKey(real)) continue
                val guest = if (dir.absolutePath.startsWith(rootPath)) dir.absolutePath.removePrefix(rootPath) else dir.absolutePath
                found[real] = Proton(safeName(dir.name), displayName(dir), dir, guest, protonVersion(dir), valve)
            }
        }
        return found.values.toList()
    }

    private fun proton(context: Context, id: String) = protons(context).firstOrNull { it.id == id }
        ?: throw IllegalStateException("No Proton with id $id")

    fun inUse(context: Context, proton: Proton): Boolean =
        anyProcess(context, proton) { paths, text -> processUsesProton(paths, text, gameOnly = false) }

    fun gameRunning(context: Context, proton: Proton): Boolean =
        anyProcess(context, proton) { paths, text -> processUsesProton(paths, text, gameOnly = true) }

    internal fun processUsesProton(paths: List<String>, text: String, gameOnly: Boolean): Boolean =
        paths.any { path ->
            val needle = path.trimEnd('/') + "/"
            if (gameOnly) text.contains(needle + "proton waitforexitandrun")
            else text.contains(needle + "proton ") || text.contains(needle + "files/bin")
        }

    private fun anyProcess(context: Context, proton: Proton, match: (List<String>, String) -> Boolean): Boolean {
        val guestPaths = listOf(proton.guestPath) + EsyncPacks.distPathsFor(root(context), proton.guestPath)
        val paths = (guestPaths + guestPaths.map { host(context, it).absolutePath } + proton.dir.absolutePath).distinct()
        val procs = File("/proc").listFiles() ?: return false
        for (p in procs) {
            if (!p.name.all(Char::isDigit)) continue
            val cmd = runCatching { File(p, "cmdline").readBytes() }.getOrNull() ?: continue
            if (cmd.isEmpty()) continue
            val text = String(cmd).replace('\u0000', ' ')
            if (match(paths, text)) return true
        }
        return false
    }


    private fun readVersionFile(f: File): String = runCatching {
        val text = f.readText().trim()
        Regex("\\(([^)]+)\\)").find(text)?.groupValues?.get(1) ?: text.split(Regex("\\s+")).last()
    }.getOrDefault("")

    private fun fexVersion(dir: File, unnamed: String = "FEX (build without a version name)"): String {
        val dll = File(dir, FEX_FILES[0])
        if (!dll.isFile) return ""
        val text = runCatching { String(dll.readBytes(), Charsets.ISO_8859_1) }.getOrDefault("")
        return Regex("FEX-\\d{4}(?:\\.\\d+)?(?:-\\d+-g[0-9a-f]{6,})?").findAll(text).map { it.value }.maxByOrNull { it.length }
            ?: unnamed
    }

    private fun compFiles(dir: File, comp: String): List<String> {
        if (comp == "fex") return FEX_FILES.filter { File(dir, it).isFile }
        val base = File(dir, COMP_DIR.getValue(comp))
        return base.walkTopDown().filter { it.isFile }.map { it.relativeTo(dir).invariantSeparatorsPath }.sorted().toList()
    }

    private fun owned(comp: String, rel: String) = comp == "fex" || PE_ARCHES.any { "/$it/" in rel }

    private fun fingerprint(dir: File, comp: String): Map<String, String> =
        compFiles(dir, comp).filter { owned(comp, it) }.associateWith { Hashes.sha256(File(dir, it)) }


    private fun normalize(name: String) = name.removePrefix("./").trimStart('/')

    // A .wcp is a tar, compressed with zstd (ours, DroidDeck's) or with xz or gzip (Winlator-style packages,
    // e.g. dxvk-sarek): the format is told by the first bytes, not assumed (zstd-jni reads anything else as
    // "Unknown frame descriptor").
    private inline fun <T> readWcp(f: File, block: (TarArchiveInputStream) -> T): T =
        TarArchiveInputStream(openWcp(f)).use(block)

    private fun openWcp(f: File): java.io.InputStream {
        val head = ByteArray(6)
        val n = FileInputStream(f).use { it.read(head) }
        fun starts(vararg b: Int) = n >= b.size && b.indices.all { head[it] == b[it].toByte() }
        val raw = BufferedInputStream(FileInputStream(f), 1 shl 16)
        return try {
            when {
                starts(0x28, 0xB5, 0x2F, 0xFD) -> ZstdInputStream(raw)
                starts(0xFD, 0x37, 0x7A, 0x58, 0x5A, 0x00) -> org.apache.commons.compress.compressors.xz.XZCompressorInputStream(raw)
                starts(0x1F, 0x8B) -> org.apache.commons.compress.compressors.gzip.GzipCompressorInputStream(raw)
                // an IOException like the zstd reader's own, which callers already treat as a broken package
                else -> throw java.io.IOException("${f.name} $NOT_WCP (a tar compressed with zstd, xz or gzip); it starts with " +
                    head.take(maxOf(n, 0)).joinToString(" ") { "%02x".format(it) })
            }
        } catch (t: Throwable) {
            raw.close()
            throw t
        }
    }

    private fun readProfile(context: Context, f: File): JSONObject = readWcp(f) { tar ->
        while (true) {
            val e = tar.nextTarEntry ?: break
            if (!e.isDirectory && normalize(e.name) == "profile.json") return@readWcp JSONObject(tar.readBytes().decodeToString())
        }
        throw PackageRefused(context.getString(R.string.cmgr_no_profile, f.name), null)
    }

    /** What the player reads when an import is refused: what the file has to be, and where to get one. */
    fun importMessage(context: Context, e: Throwable): String = when {
        e is PackageRefused && e.type != null -> context.getString(R.string.comp_import_wrong_type, e.type)
        e is PackageRefused -> context.getString(R.string.comp_import_no_profile)
        e is java.io.IOException && e.message?.contains(NOT_WCP) == true -> context.getString(R.string.comp_import_bad_format)
        else -> e.message ?: e.javaClass.simpleName
    }

    internal class PackageRefused(message: String, val type: String?) : IllegalArgumentException(message)

    private const val NOT_WCP = "is not a .wcp package"

    private fun packageInfo(context: Context, f: File): Package {
        val prof = readProfile(context, f)
        val comp = TYPES[prof.optString("type")]
            ?: throw PackageRefused(context.getString(R.string.cmgr_not_component_package, f.name, prof.optString("type")), prof.optString("type").ifEmpty { "unknown" })
        return Package(f.name, comp, prof.optString("versionName", f.nameWithoutExtension), prof.optString("description"), f.length())
    }

    fun packages(context: Context): List<Package> = packagesDir(context).also { dir ->
        runCatching { HeapClampPin.ensurePackage(context, dir) }.onFailure { Log.w(TAG, "MaliBridge vkd3d package not written", it) }
    }.listFiles()
        ?.filter { it.isFile && it.name.endsWith(".wcp") }
        ?.mapNotNull { f -> runCatching { packageInfo(context, f) }.onFailure { Log.w(TAG, "skipping ${f.name}", it) }.getOrNull() }
        ?.sortedWith(newestFirst { it.version.ifEmpty { it.file } })
        ?: emptyList()

    /** The files of [wcp] at the given paths (only those it has), for putting a Proton's own copies back. */
    private fun bundleFiles(wcp: File, rels: Set<String>): Map<String, ByteArray> {
        if (rels.isEmpty()) return emptyMap()
        val found = HashMap<String, ByteArray>()
        readWcp(wcp) { tar ->
            while (true) {
                val e = tar.nextTarEntry ?: break
                val rel = normalize(e.name)
                if (!e.isDirectory && rel in rels) found[rel] = tar.readBytes()
            }
        }
        return found
    }

    /**
     * Puts [wcp]'s files into the Proton at [dir]. A component DLL the package does not have goes back
     * to the Proton's own copy from [stock] (its saved original) instead of being left out: Proton's
     * steampipe fixups stop every launch when a file they list (d3d8.dll in the ARM64 Protons) is missing.
     * One the Proton never had is removed; with no saved original to tell, what is there stays.
     */
    internal fun installFiles(context: Context, dir: File, comp: String, wcp: File, stock: File? = null): Map<String, String> {
        val staged = File(dataDir(context), "staging-${System.nanoTime()}")
        try {
            readWcp(wcp) { tar ->
                while (true) {
                    val e = tar.nextTarEntry ?: break
                    val rel = normalize(e.name)
                    if (e.isDirectory || !rel.startsWith("files/")) continue
                    require(rel.split('/').none { it == ".." }) { "unsafe path $rel" }
                    val out = File(staged, rel)
                    out.parentFile?.mkdirs()
                    FileOutputStream(out).use { tar.copyTo(it) }
                }
            }
            require(File(staged, "files").isDirectory) { "${wcp.name} has no files/" }
            if (comp == "fex" && !bionicTool(dir.name)) FEX_FILES.filter { it.endsWith(".so") && !File(staged, it).isFile }.forEach { File(dir, it).delete() }
            COMP_DIR[comp]?.let { compDir ->
                val lacking = LinkedHashMap<String, File>()
                for (arch in PE_ARCHES) {
                    val target = File(dir, "$compDir/$arch")
                    val source = File(staged, "$compDir/$arch")
                    if (!source.isDirectory || !target.isDirectory) continue
                    val provided = source.list().orEmpty().map { it.lowercase() }.toSet()
                    for (dll in COMP_DLLS.getValue(comp)) if (dll !in provided) lacking["$compDir/$arch/$dll"] = File(target, dll)
                }
                val own = stock?.takeIf { it.isFile }?.let { bundleFiles(it, lacking.keys) }
                for ((rel, file) in lacking) {
                    val bytes = own?.get(rel)
                    when {
                        bytes != null -> {
                            val tmp = File(file.parentFile, file.name + ".dcm-new")
                            tmp.writeBytes(bytes)
                            tmp.setReadable(true, false)
                            if (!tmp.renameTo(file)) { file.delete(); check(tmp.renameTo(file)) { "could not place $rel" } }
                        }
                        own != null -> file.delete()
                    }
                }
            }
            val hashes = LinkedHashMap<String, String>()
            File(staged, "files").walkTopDown().filter { it.isFile }.forEach { src ->
                val rel = src.relativeTo(staged).path
                val dst = File(dir, rel)
                dst.parentFile?.mkdirs()
                val tmp = File(dst.parentFile, dst.name + ".dcm-new")
                src.copyTo(tmp, overwrite = true)
                if (rel.endsWith(".so")) tmp.setExecutable(true, false)
                tmp.setReadable(true, false)
                if (!tmp.renameTo(dst)) { dst.delete(); check(tmp.renameTo(dst)) { "could not place $rel" } }
                hashes[rel] = Hashes.sha256(dst)
            }
            return hashes
        } finally {
            staged.deleteRecursively()
        }
    }

    private fun writeWcp(dest: File, profile: JSONObject, dir: File, rels: List<String>, swap: Map<String, ByteArray> = emptyMap()) {
        val tmp = File(dest.parentFile, dest.name + ".part")
        TarArchiveOutputStream(ZstdOutputStream(BufferedOutputStream(FileOutputStream(tmp), 1 shl 16), 9)).use { tar ->
            tar.setLongFileMode(TarArchiveOutputStream.LONGFILE_POSIX)
            val bytes = profile.toString(2).toByteArray()
            tar.putArchiveEntry(TarArchiveEntry("./profile.json").apply { size = bytes.size.toLong() })
            tar.write(bytes); tar.closeArchiveEntry()
            for (rel in rels) {
                val f = File(dir, rel)
                val bytes = swap[rel]
                if (bytes != null) {
                    tar.putArchiveEntry(TarArchiveEntry("./$rel").apply { size = bytes.size.toLong(); mode = 0b110_100_100; modTime = java.util.Date(f.lastModified()) })
                    tar.write(bytes)
                } else {
                    tar.putArchiveEntry(TarArchiveEntry(f, "./$rel"))
                    FileInputStream(f).use { it.copyTo(tar) }
                }
                tar.closeArchiveEntry()
            }
        }
        check(tmp.renameTo(dest)) { "Could not save original bundle ${dest.name}" }
    }


    private fun originalFile(context: Context, p: Proton, comp: String) =
        File(originalsDir(context), "${p.id}/${safeName(p.version)}/$comp.wcp").apply { parentFile?.mkdirs() }

    fun originals(context: Context, protonId: String): List<Original> {
        val base = File(originalsDir(context), protonId)
        val versions = base.listFiles()?.filter { it.isDirectory }?.sortedByDescending { it.lastModified() } ?: return emptyList()
        return versions.flatMap { v ->
            COMPONENTS.mapNotNull { comp ->
                val f = File(v, "$comp.wcp")
                if (!f.isFile) null else Original(comp, v.name, runCatching { readProfile(context, f).optString("description") }.getOrDefault(""), f.length())
            }
        }
    }

    private fun ensureOriginal(context: Context, p: Proton, comp: String, state: JSONObject) {
        val dest = originalFile(context, p, comp)
        if (dest.isFile) return
        val active = state.sub("active").optJSONObject(p.id)?.optJSONObject(comp)
        if (active != null && active.optString("protonVersion") == p.version) return
        val published = File(launchDir(context), "desired.tsv")
        if (published.isFile) {
            val mayHaveOverride = published.useLines { rows ->
                rows.any { row ->
                    val fields = row.split('\t')
                    fields.size == 7 && fields[0] != "*" && fields[1] == p.dir.name &&
                        fields[2] == p.version && fields[3] == comp
                }
            }
            check(!mayHaveOverride) { context.getString(R.string.cmgr_original_missing) }
        }
        val rels = compFiles(p.dir, comp)
        // A Proton updated in place can keep MaliBridge's vkd3d DLLs (HeapClampPin) from the launch table: they must never be
        // saved as its 'original'. Their stock bytes come from this Proton's original of another build; with none, nothing is saved.
        val ours = if (comp == "vkd3d" || comp == "dxvk") rels.filter { ourBuild(context, comp, it, Hashes.sha256(File(p.dir, it))) } else emptyList()
        val swap = if (ours.isEmpty()) emptyMap() else stockCopies(context, p, comp, ours.toSet())
        if (ours.any { it !in swap }) {
            noteChange(context, "components: original ${LABEL.getValue(comp)} of ${p.name} (${p.version}) not saved: its DLLs are MaliBridge's build " +
                "and no stock copy of them is kept")
            return
        }
        val current = if (comp == "fex") fexVersion(p.dir) else readVersionFile(File(p.dir, "${COMP_DIR.getValue(comp)}/version"))
        val profile = JSONObject()
            .put("type", TYPE_OF.getValue(comp))
            .put("versionName", "original-${p.version}")
            .put("versionCode", 0)
            .put("description", "Original · ${p.name} · ${p.version} · ${LABEL.getValue(comp)} $current".trim())
            .put("files", JSONArray(rels.map { JSONObject().put("source", it).put("target", "\${proton}/$it") }))
        writeWcp(dest, profile, p.dir, rels, swap)
        Log.i(TAG, "saved original $comp of ${p.name} ${p.version}${if (swap.isEmpty()) "" else " (MaliBridge's DLLs replaced by the stock copies)"}")
    }

    /** A DLL of MaliBridge's own vkd3d (HeapClampPin) or DXVK (DxvkPin, BattleNetDxvk) build: never a Proton's original. */
    private fun ourBuild(context: Context, comp: String, rel: String, sha: String?): Boolean = when (comp) {
        "vkd3d" -> HeapClampPin.patched(rel, sha)
        "dxvk" -> DxvkPin.patched(rel, sha) || BattleNetDxvk.files(context, root(context))[rel]?.let { Hashes.sha256(it) == sha } == true
        else -> false
    }

    /** Stock bytes for [rels] from this Proton's saved originals of other builds (newest first), never MaliBridge's own DLLs. */
    private fun stockCopies(context: Context, p: Proton, comp: String, rels: Set<String>): Map<String, ByteArray> {
        val found = HashMap<String, ByteArray>()
        val versions = File(originalsDir(context), p.id).listFiles()?.filter { it.isDirectory && it.name != safeName(p.version) }
            ?.sortedByDescending { it.lastModified() }.orEmpty()
        for (v in versions) {
            val wcp = File(v, "$comp.wcp").takeIf { it.isFile } ?: continue
            val bundle = runCatching { bundleFiles(wcp, rels - found.keys) }.getOrDefault(emptyMap())
            for ((rel, bytes) in bundle) if (!ourBuild(context, comp, rel, Hashes.sha256(bytes))) found[rel] = bytes
            if (found.keys.containsAll(rels)) break
        }
        return found
    }

    fun snapshotAll(context: Context) = synchronized(lock) {
        migratePlugin(context)
        runCatching { migrateBattleNetFex(context) }.onFailure { Log.w(TAG, "Battle.net FEX selection", it) }
        val state = loadState(context)
        for (p in protons(context)) for (comp in COMPONENTS) {
            runCatching { ensureOriginal(context, p, comp, state) }.onFailure { Log.w(TAG, "original $comp of ${p.name}", it) }
        }
        runCatching { saveState(context, state) }.onFailure { Log.w(TAG, "launch state", it) }
    }


    fun snapshot(context: Context): Snapshot = synchronized(lock) {
        migratePlugin(context)
        runCatching { migrateBattleNetFex(context) }.onFailure { Log.w(TAG, "Battle.net FEX selection", it) }
        val state = loadState(context)
        val reapplied = HashMap<String, Long>()
        runCatching {
            File(launchDir(context), "reapplied.log").forEachLine { line ->
                val parts = line.split('\t')
                if (parts.size >= 2) parts[0].toLongOrNull()?.let { reapplied[parts[1]] = maxOf(reapplied[parts[1]] ?: 0, it) }
            }
        }
        val syncPacks = EsyncPacks.status(root(context))
        val views = protons(context).map { p ->
            val comps = COMPONENTS.associateWith { comp ->
                val detected = if (comp == "fex") fexVersion(p.dir, context.getString(R.string.cmgr_fex_unnamed)) else readVersionFile(File(p.dir, "${COMP_DIR.getValue(comp)}/version"))
                val detail = if (comp == "fex") context.getString(if (File(p.dir, FEX_FILES[2]).isFile) R.string.cmgr_fex_linux_helpers else R.string.cmgr_fex_dlls_only) else ""
                val active = state.sub("active").optJSONObject(p.id)?.optJSONObject(comp)
                val inUseLabel = when {
                    active == null -> context.getString(R.string.comp_tag_original)
                    active.optString("protonVersion") != p.version -> context.getString(R.string.cmgr_original_proton_updated)
                    else -> {
                        val want = active.optJSONObject("files") ?: JSONObject()
                        val fp = fingerprint(p.dir, comp)
                        if (want.keys().asSequence().all { fp[it] == want.optString(it) || ourBuild(context, comp, it, fp[it]) }) originalLabel(context, active) ?: active.optString("label", active.optString("file"))
                        else context.getString(R.string.cmgr_changed_outside)
                    }
                }
                val selectedLabel = when {
                    active == null || active.optString("protonVersion") != p.version ->
                        context.getString(R.string.comp_tag_original)
                    else -> originalLabel(context, active) ?: active.optString("label", active.optString("file"))
                }
                val q = state.sub("queued").optJSONObject(p.id)?.optJSONObject(comp)
                Component(
                    detected.ifEmpty { context.getString(R.string.cmgr_not_present) }, detail, inUseLabel, selectedLabel,
                    active?.optString("file")?.takeIf { active.optString("protonVersion") == p.version },
                    q?.let { originalLabel(context, it) ?: it.optString("label") },
                )
            }
            ProtonView(p, comps, originals(context, p.id), gameRunning(context, p), reapplied[p.dir.name] ?: 0, syncPacks.tool(p.guestPath))
        }
        Snapshot(views, packages(context))
    }

    private fun originalLabel(context: Context, entry: JSONObject): String? = when {
        entry.optString("kind") == "original" -> context.getString(R.string.cmgr_original_version, entry.optString("protonVersion"))
        entry.optString("file").startsWith("original ") -> context.getString(R.string.cmgr_original_from, entry.optString("file").removePrefix("original "))
        else -> null
    }


    private data class PreparedLaunchState(val text: String, val keep: Set<String>)

    private fun prepareLaunchState(context: Context, state: JSONObject): PreparedLaunchState {
        val dir = launchDir(context)
        val store = File(dir, "store").apply { mkdirs() }
        val all = protons(context)
        val lines = StringBuilder()
        val keep = HashSet<String>()

        fun unpack(key: String, wcp: File, comp: String): File {
            check(wcp.isFile) { context.getString(R.string.cmgr_not_stored) }
            val unpacked = File(store, key)
            if (!File(unpacked, ".complete").isFile) {
                check(packageInfo(context, wcp).comp == comp) { "Wrong component in ${wcp.name}" }
                unpacked.deleteRecursively()
                check(unpacked.mkdirs()) { "Could not stage component bundle ${wcp.name}" }
                readWcp(wcp) { tar ->
                    while (true) {
                        val e = tar.nextTarEntry ?: break
                        val rel = normalize(e.name)
                        if (e.isDirectory || !rel.startsWith("files/") || rel.split('/').any { it == ".." }) continue
                        val out = File(unpacked, rel)
                        out.parentFile?.mkdirs()
                        FileOutputStream(out).use { tar.copyTo(it) }
                    }
                }
                File(unpacked, ".complete").writeText("1\n")
            }
            keep += key
            return unpacked
        }

        fun managed(comp: String): Set<String> = if (comp == "fex") FEX_FILES.toSet() else buildSet {
            for (arch in PE_ARCHES) for (dll in COMP_DLLS.getValue(comp)) add("${COMP_DIR.getValue(comp)}/$arch/$dll")
        }

        val ceiling by lazy { runCatching { dxvkCeilingFor(context) }.getOrNull() }
        fun appendRows(scope: String, p: Proton, comp: String, key: String, wcp: File, skip: Set<String> = emptySet()) {
            val unpacked = unpack(key, wcp, comp)
            val files = unpacked.let { base ->
                File(base, "files").walkTopDown().filter { it.isFile }.map { it.relativeTo(base).invariantSeparatorsPath }
                    .filter { owned(comp, it) && it !in skip }.associateWith { File(base, it) }
            }
            // A bionic tool never loses a FEX file: its launch.sh would put the whole bundled FEX back.
            val lacking = if (comp == "fex" && bionicTool(p.dir.name)) emptySet() else managed(comp) - files.keys - skip
            // What the package lacks goes back to the Proton's own copy at launch, not away: Proton's
            // steampipe fixups stop the launch when a file they list is missing. Only a file the
            // Proton's saved original does not have either is removed.
            val own = if (lacking.isEmpty()) null else originalFile(context, p, comp)
                .takeIf { it.isFile && it.canonicalPath != wcp.canonicalPath }
                ?.let { unpack("original-${p.id}-${safeName(p.version)}-$comp", it, comp) }
            for (rel in lacking) {
                lines.append(scope).append('\t').append(p.dir.name).append('\t').append(p.version).append('\t').append(comp)
                    .append('\t').append(rel)
                val stockFile = own?.let { File(it, rel) }?.takeIf { it.isFile }
                if (stockFile == null) lines.append("\t-\t-\n")
                else lines.append('\t').append(Hashes.sha256(stockFile)).append('\t')
                    .append("/" + stockFile.relativeTo(root(context)).invariantSeparatorsPath).append('\n')
            }
            for ((rel, src) in files) {
                val guestSrc = "/" + src.relativeTo(root(context)).invariantSeparatorsPath
                lines.append(scope).append('\t').append(p.dir.name).append('\t').append(p.version).append('\t').append(comp)
                    .append('\t').append(rel).append('\t').append(Hashes.sha256(src)).append('\t').append(guestSrc).append('\n')
            }
        }

        // A DXVK above what this GPU is known to run is used as the player picked it (no refusal, no silent
        // redirect); the launch prints a warning note and the app shows it once (ReplacedNotice, gpu_ceiling_warn).
        fun append(scope: String, p: Proton, comp: String, key: String, wcp: File, skip: Set<String> = emptySet()) {
            val limit = if (comp == "dxvk") ceiling else null
            val version = limit?.let { if (key.startsWith("original-")) stockDxvkVersion(p) else dxvkVersion(wcp.name) }
            appendRows(scope, p, comp, key, wcp, skip)
            if (limit == null || version == null || !above(version, limit.max)) return
            val picked = if (key.startsWith("original-")) "the Proton's own DXVK ${version.joinToString(".")}" else wcp.name.removeSuffix(".wcp")
            val text = "#DXVK: $picked may not run on this GPU (${limit.reason}); it is used because you picked it. " +
                "${limit.file.removeSuffix(".wcp")} is the newest this GPU is known to run"
            lines.append(scope).append('\t').append(p.dir.name).append('\t').append(p.version).append("\tnote\t")
                .append(text.replace('\t', ' ').replace('\n', ' ')).append("\t-\t-\n")
            runCatching {
                ReplacedNotice.recordLocal(context, ReplacedNotice.Note(scope, "", "dxvk", picked, picked, "gpu_ceiling_warn", detail = limit.reason))
            }.onFailure { Log.w(TAG, "components: replaced notice not recorded", it) }
        }

        fun choice(p: Proton, comp: String, entry: JSONObject): Pair<String, File>? {
            val file = entry.optString("file")
            return if (file.startsWith("original ")) {
                val version = safeName(file.removePrefix("original "))
                "original-${p.id}-$version-$comp" to File(originalsDir(context), "${p.id}/$version/$comp.wcp")
            } else {
                val fit = (if (comp == "fex") launchFex(p.dir.name, file) { File(packagesDir(context), it).isFile } else file) ?: return null
                safeName(fit.removeSuffix(".wcp")) to File(packagesDir(context), fit)
            }.takeIf { it.second.isFile }
        }

        val profiles = state.sub("profiles")
        val profiledComponents = buildSet {
            state.optJSONArray("profiledComponents")?.let { stored ->
                for (index in 0 until stored.length()) {
                    stored.optString(index).takeIf(COMPONENTS::contains)?.let(::add)
                }
            }
            for (scope in profiles.keys()) {
                val profile = profiles.optJSONObject(scope) ?: continue
                COMPONENTS.filterTo(this) { profile.optString(it).isNotEmpty() }
            }
        }
        val active = state.sub("active")
        // MaliBridge's vkd3d for allow-listed games on DroidDeck-Proton under 14 GB (HeapClampPin): rows of the listed game's own
        // scope carry the Proton's vkd3d with the aarch64 pair replaced by ours; the '*' rows always name the stock vkd3d (Auto's or
        // the Proton's own), so the next launch of any other game gets the stock files back by sha.
        val (pinMode, pinWhy) = runCatching { HeapClampPin.mode(context) }.getOrDefault(HeapClampPin.Mode.OFF to "unknown")
        val pinGames = runCatching { HeapClampPin.games(context) }.getOrDefault(emptyMap())
        val declined = HeapClampPin.declined(state)
        val everPinned = HeapClampPin.pinned(state)
        val ours by lazy {
            runCatching { HeapClampPin.unpack(context, store) }.onFailure { Log.w(TAG, "MaliBridge vkd3d not unpacked", it) }.getOrNull()
        }
        // MaliBridge's DXVK for listed DX10/11 games (DxvkPin): rows of the game's own scope carry the Proton's DXVK with dxgi/d3d11/
        // d3d10core replaced by ours; the '*' rows name the stock DXVK. ANY DXVK pick of the player (Proton-wide or per game) wins.
        val (dxMode, dxWhy) = runCatching { DxvkPin.mode(context) }.getOrDefault(DxvkPin.Mode.OFF to "unknown")
        val dxGames = if (dxMode == DxvkPin.Mode.LISTED) DxvkPin.games else emptyMap()
        val dxEverPinned = state.optJSONObject("mbdx")?.optJSONArray("pinned")?.let { a -> (0 until a.length()).map { a.optString(it) }.toSet() } ?: emptySet()
        val dxOurs by lazy {
            runCatching { DxvkPin.unpack(context, store) }.onFailure { Log.w(TAG, "MaliBridge DXVK not unpacked", it) }.getOrNull()
        }
        fun dxRows(scope: String, p: Proton, dir: File, game: String?, text: String = DxvkPin.note(game)) {
            for (rel in DxvkPin.rels()) {
                val src = File(dir, rel)
                lines.append(scope).append('\t').append(p.dir.name).append('\t').append(p.version).append("\tdxvk\t").append(rel).append('\t')
                    .append(Hashes.sha256(src)).append('\t').append("/" + src.relativeTo(root(context)).invariantSeparatorsPath).append('\n')
            }
            lines.append(scope).append('\t').append(p.dir.name).append('\t').append(p.version).append("\tnote\t").append(text).append("\t-\t-\n")
        }
        val bnetDxvk = runCatching { BattleNetDxvk.files(context, root(context)) }.getOrDefault(emptyMap())
        fun note(scope: String, p: Proton, text: String) {
            lines.append(scope).append('\t').append(p.dir.name).append('\t').append(p.version).append("\tnote\t").append(text).append("\t-\t-\n")
        }
        fun ownRows(scope: String, p: Proton, dir: File, game: String?) {
            for (rel in HeapClampPin.rels()) {
                val src = File(dir, rel)
                lines.append(scope).append('\t').append(p.dir.name).append('\t').append(p.version).append("\tvkd3d\t").append(rel).append('\t')
                    .append(Hashes.sha256(src)).append('\t').append("/" + src.relativeTo(root(context)).invariantSeparatorsPath).append('\n')
            }
            lines.append(scope).append('\t').append(p.dir.name).append('\t').append(p.version).append("\tnote\t").append(HeapClampPin.note(game)).append("\t-\t-\n")
        }
        // MaliBridge's FEX for listed games (GameFexPin): rows of the game's own scope on every eligible DroidDeck-Proton, the '*'
        // rows of those Protons name their original FEX so any other game gets the stock FEX back by sha. The game's own FEX pick wins.
        val fexPin = runCatching { GameFexPin.build(context) }.onFailure { Log.w(TAG, "MaliBridge FEX pin", it) }.getOrNull()
        val fexPinGames = if (fexPin == null) emptyList() else GameFexPin.GAMES.keys.filter { profiles.optJSONObject(it)?.optString("fex").orEmpty().isEmpty() }
        val fexPinWcp = if (fexPinGames.isEmpty()) null else runCatching { GameFexPin.materialize(context, File(dataDir(context), "mbfex"), fexPin!!) }
            .onFailure { Log.w(TAG, "MaliBridge FEX not stored", it) }.getOrNull()
        val fexChoice = if (fexPin == null) "default" else runCatching { GameFexPin.choice(context) }.getOrDefault("default")
        fun fexPinned(p: Proton) = fexPinWcp != null && GameFexPin.eligible(ComponentUpdates.follows(p), bionicTool(p.dir.name), supports(p, "fex"))
        for (p in all) for (comp in COMPONENTS) {
            val entry = active.optJSONObject(p.id)?.optJSONObject(comp)
            // A hand pick of the nightly Auto placed is Auto's in Auto mode (ComponentUpdater.autoOwns), as the updater itself treats it.
            val autoOwns = comp == "vkd3d" && entry != null && !entry.optBoolean("auto") &&
                runCatching { ComponentUpdater.autoOwns(context, comp, Choice(entry.optString("file"), false, entry.optString("protonVersion"))) }.getOrDefault(false)
            val pin = comp == "vkd3d" && HeapClampPin.applies(pinMode != HeapClampPin.Mode.OFF, p, entry, declined, autoOwns) && ours != null
            if (pin) runCatching { ensureOriginal(context, p, comp, state) }.onFailure { Log.w(TAG, "original vkd3d of ${p.name}", it) }
            val selected = entry?.takeIf { it.optString("protonVersion") == p.version }?.let { choice(p, comp, it) }
            val dxEligible = comp == "dxvk" && dxMode != DxvkPin.Mode.OFF && ComponentUpdates.follows(p) && supports(p, comp)
            // 12-02: a DXVK pick for the whole Proton yields to MaliBridge's row for a listed game (as the vkd3d pin
            // does) and stays the base for every other game; a pick for the game itself still wins (that is how a player changes it)
            val dxPin = dxEligible && dxOurs != null
            val bnetPin = comp == "dxvk" && bnetDxvk.isNotEmpty() && ComponentUpdates.follows(p) && supports(p, comp)
            if (dxPin || bnetPin) runCatching { ensureOriginal(context, p, comp, state) }.onFailure { Log.w(TAG, "original dxvk of ${p.name}", it) }
            var base: Pair<String, File>? = null
            if (selected != null) base = selected
            else if (comp in profiledComponents || (comp == "vkd3d" && (pin || p.id in everPinned)) || (comp == "fex" && fexPinned(p)) ||
                (comp == "dxvk" && (dxPin || bnetPin || p.id in dxEverPinned))) {
                if (comp in profiledComponents) ensureOriginal(context, p, comp, state)
                else runCatching { ensureOriginal(context, p, comp, state) }.onFailure { Log.w(TAG, "original $comp of ${p.name}", it) }
                val original = originalFile(context, p, comp)
                if (comp in profiledComponents) check(original.isFile) { context.getString(R.string.cmgr_original_missing) }
                if (original.isFile) base = "original-${p.id}-${safeName(p.version)}-$comp" to original
                else Log.w(TAG, "no original $comp of ${p.name} ${p.version} to put back")
            }
            val everyGame = pin && pinMode == HeapClampPin.Mode.ALL
            val dxEveryGame = dxPin && dxMode == DxvkPin.Mode.ALL && selected == null
            base?.let { (key, wcp) -> append("*", p, comp, key, wcp, if (everyGame) HeapClampPin.rels() else if (dxEveryGame) DxvkPin.rels() else emptySet()) }
            if (pin) {
                val dir = ours!!
                keep += HeapClampPin.build.key
                if (everyGame) ownRows("*", p, dir, null)
                else for (game in pinGames.keys) {
                    if (profiles.optJSONObject(game)?.optString(comp).orEmpty().isNotEmpty()) {  // the game's own vkd3d pick wins, and its launch says so
                        lines.append(game).append('\t').append(p.dir.name).append('\t').append(p.version).append("\tnote\t").append(HeapClampPin.ownPickNote(game)).append("\t-\t-\n")
                        continue
                    }
                    base?.let { (key, wcp) -> append(game, p, comp, key, wcp, HeapClampPin.rels()) }
                    ownRows(game, p, dir, game)
                }
                HeapClampPin.markPinned(state, p.id)
            }
            if (dxPin && base != null) {
                val dir = dxOurs!!
                keep += DxvkPin.build.key
                if (dxEveryGame) dxRows("*", p, dir, null)
                else for (game in dxGames.keys) {
                    if (profiles.optJSONObject(game)?.optString(comp).orEmpty().isNotEmpty()) { note(game, p, DxvkPin.ownPickNote(game, forProton = false)); continue }
                    append(game, p, comp, base.first, base.second, DxvkPin.rels())
                    dxRows(game, p, dir, game, if (selected != null) DxvkPin.yieldNote(game) else DxvkPin.note(game))
                }
            }
            if (bnetPin && base != null && profiles.optJSONObject(BattleNetDxvk.APP)?.optString(comp).orEmpty().isEmpty()) {
                append(BattleNetDxvk.APP, p, comp, base.first, base.second, bnetDxvk.keys)
                for ((rel, src) in bnetDxvk) {
                    lines.append(BattleNetDxvk.APP).append('\t').append(p.dir.name).append('\t').append(p.version).append("\tdxvk\t").append(rel).append('\t')
                        .append(Hashes.sha256(src)).append('\t').append("/" + src.relativeTo(root(context)).invariantSeparatorsPath).append('\n')
                }
                note(BattleNetDxvk.APP, p, BattleNetDxvk.NOTE)
            }
            if ((dxPin || bnetPin) && base != null) {
                val m = state.optJSONObject("mbdx") ?: JSONObject().also { state.put("mbdx", it) }
                m.put("pinned", JSONArray((dxEverPinned + p.id).sorted()))
            }
            if (comp == "fex" && fexPinned(p) && base != null) {
                // only with the original in the '*' rows (base): without it the next other game could keep our FEX
                for (game in fexPinGames) {
                    append(game, p, comp, safeName(fexPin!!.key), fexPinWcp!!)
                    lines.append(game).append('\t').append(p.dir.name).append('\t').append(p.version).append("\tnote\t")
                        .append(GameFexPin.note(game, fexPin, fexChoice)).append("\t-\t-\n")
                }
            }
            if (comp == "vkd3d" && (pin || p.id in everPinned)) {
                val now = if (pin) (if (pinMode == HeapClampPin.Mode.LISTED) "${pinMode.name}:${pinGames.values.joinToString { it.name }}" else pinMode.name) else if (pinMode == HeapClampPin.Mode.OFF) pinWhy else "a vkd3d picked by hand"
                HeapClampPin.transition(state, p, now)?.let { noteChange(context, it) }
            }
        }
        for (scope in profiles.keys()) {
            val profile = profiles.optJSONObject(scope) ?: continue
            for (comp in COMPONENTS) {
                val chosen = profile.optString(comp)
                if (chosen.isEmpty()) continue
                for (p in all) {
                    val file = (if (comp == "fex") launchFex(p.dir.name, chosen) { File(packagesDir(context), it).isFile } else chosen) ?: continue
                    val wcp = File(packagesDir(context), file)
                    if (!wcp.isFile) continue
                    append(scope, p, comp, safeName(file.removeSuffix(".wcp")), wcp)
                }
            }
        }
        return PreparedLaunchState(lines.toString(), keep)
    }

    internal fun runtimeManaged(comp: String, systemPowerVr: Boolean): Boolean = comp == "dxvk" && systemPowerVr

    private fun runtimeManaged(context: Context, comp: String): Boolean =
        runtimeManaged(comp, SystemVulkanDriver.usesDefault(SessionPrefs.linuxDriver(context)))

    private fun requireSelectable(context: Context, comp: String, managed: (String) -> Boolean = { runtimeManaged(context, it) }) {
        check(!managed(comp)) { context.getString(R.string.cmgr_powervr_dxvk_managed) }
    }


    /** [updater]: the component updater moving a Proton along its line (ComponentUpdater), logged as 'Auto update:', never as a
     *  player's pick (12-01: a test tablet's changes.log said 'picked in Components:' for a DXVK nightly nobody picked). */
    fun swap(context: Context, protonId: String, file: String, auto: Boolean = false, updater: Boolean = false, hand: Boolean = false): String = synchronized(lock) {
        val p = proton(context, protonId)
        val wcp = File(packagesDir(context), safeName(file))
        val info = packageInfo(context, wcp)
        requireSelectable(context, info.comp)
        requireFits(p, info)
        val state = loadState(context)
        if (inUse(context, p)) {
            state.sub("queued").sub(p.id).put(info.comp, JSONObject().put("kind", "package").put("file", wcp.name).put("label", info.version)
                .apply { if (auto) put("auto", true) }.apply { if (updater) put("updater", true) }.apply { if (hand) put("hand", true) })
            saveState(context, state)
            return context.getString(R.string.cmgr_swap_queued, LABEL[info.comp], info.version, p.name)
        }
        applyPackage(context, p, info, wcp, state, auto, updater, hand)
        state.sub("queued").optJSONObject(p.id)?.remove(info.comp)
        saveState(context, state)
        context.getString(R.string.cmgr_swap_done, LABEL[info.comp], info.version, p.name)
    }

    private fun requireFits(p: Proton, info: Package) =
        check(info.comp != "fex" || fexFits(p.dir.name, info.file)) { "${info.file} is not a FEX build for ${p.name}" }

    private fun applyPackage(context: Context, p: Proton, info: Package, wcp: File, state: JSONObject, auto: Boolean = false, updater: Boolean = false, hand: Boolean = false) {
        requireFits(p, info)
        ensureOriginal(context, p, info.comp, state)
        val hashes = installFiles(context, p.dir, info.comp, wcp, originalFile(context, p, info.comp))
        state.sub("active").sub(p.id).put(info.comp, JSONObject()
            .put("file", wcp.name).put("label", info.version).put("protonVersion", p.version)
            .put("files", JSONObject(hashes.filterKeys { owned(info.comp, it) } as Map<*, *>))
            .put("at", System.currentTimeMillis() / 1000)
            .apply { if (auto) put("auto", true) }.apply { if (hand) put("hand", true) })
        noteChange(context, "components: ${if (auto) "Auto put" else if (updater) "Auto update:" else "picked in Components:"} ${LABEL[info.comp]} ${info.version} into ${p.name} (${p.version})")
    }

    private fun changesFile(context: Context) = File(dataDir(context), "changes.log")
    private fun changesMark(context: Context) = File(dataDir(context), "changes.mark")

    /**
     * One line per put or restore into a Proton (log-everything rule): a player's log showed a Components FEX nobody could
     * place, because Auto had put a nightly into the pinned Proton between sessions and that was logged only to logcat. The last
     * 200 lines are kept; the next session prints the new ones into app.log (changesForSession).
     */
    internal fun noteChange(context: Context, text: String) {
        Log.i(TAG, text)
        runCatching {
            val f = changesFile(context)
            val lines = (if (f.isFile) f.readLines() else emptyList()) + "${System.currentTimeMillis()}\t$text"
            f.writeText(lines.takeLast(200).joinToString("\n", postfix = "\n"))
        }.onFailure { Log.w(TAG, "components: changes.log not written", it) }
    }

    /** The changes no session printed yet, oldest first, each with its local time; they count as printed after this. */
    fun changesForSession(context: Context): List<String> = synchronized(lock) {
        val f = changesFile(context)
        if (!f.isFile) return emptyList()
        val mark = runCatching { changesMark(context).readText().trim().toLong() }.getOrDefault(0L)
        val rows = f.readLines().mapNotNull { l -> l.split('\t', limit = 2).takeIf { it.size == 2 }?.let { (it[0].toLongOrNull() ?: return@let null) to it[1] } }
        val fresh = rows.filter { it.first > mark }
        if (fresh.isEmpty()) return emptyList()
        runCatching { changesMark(context).writeText(fresh.last().first.toString()) }.onFailure { Log.w(TAG, "components: changes.mark not written", it) }
        val fmt = java.text.SimpleDateFormat("MM-dd HH:mm:ss", java.util.Locale.US)
        fresh.map { (t, text) -> "$text, at ${fmt.format(java.util.Date(t))} (before this session)" }
    }

    /** [player] = a Restore picked in Components. A DroidDeck-Proton's vkd3d Restore leaves MaliBridge's per-game pins (HeapClampPin) alone. */
    fun restore(context: Context, protonId: String, comp: String, protonVersion: String, player: Boolean = false): String = synchronized(lock) {
        requireSelectable(context, comp)
        val p = proton(context, protonId)
        val wcp = File(originalsDir(context), "$protonId/${safeName(protonVersion)}/$comp.wcp")
        check(wcp.isFile) { context.getString(R.string.cmgr_original_missing) }
        val state = loadState(context)
        if (inUse(context, p)) {
            state.sub("queued").sub(p.id).put(comp, JSONObject().put("kind", "original").put("protonVersion", protonVersion).put("label", "Original $protonVersion"))
            saveState(context, state)
            return context.getString(R.string.cmgr_restore_queued, LABEL[comp], p.name)
        }
        applyOriginal(context, p, comp, protonVersion, wcp, state)
        state.sub("queued").optJSONObject(p.id)?.remove(comp)
        saveState(context, state)
        context.getString(R.string.cmgr_restore_done, LABEL[comp], p.name, protonVersion)
    }

    fun restoreUnlessQueued(context: Context, protonId: String, comp: String, protonVersion: String): Boolean = synchronized(lock) {
        if (loadState(context).optJSONObject("queued")?.optJSONObject(protonId)?.has(comp) == true) return false
        restore(context, protonId, comp, protonVersion)
        true
    }

    private fun applyOriginal(context: Context, p: Proton, comp: String, protonVersion: String, wcp: File, state: JSONObject) {
        val current = protonVersion == safeName(p.version)
        if (!current) ensureOriginal(context, p, comp, state)
        installFiles(context, p.dir, comp, wcp, originalFile(context, p, comp))
        if (comp == "vkd3d" || comp == "dxvk") checkStock(context, p, comp, wcp)
        val active = state.sub("active").sub(p.id)
        if (current) active.remove(comp)
        else active.put(comp, JSONObject().put("file", "original $protonVersion").put("label", "Original from $protonVersion")
            .put("protonVersion", p.version).put("files", JSONObject(fingerprint(p.dir, comp) as Map<*, *>)).put("at", System.currentTimeMillis() / 1000))
        noteChange(context, "components: original ${LABEL[comp]} of ${p.name} put back (${if (current) p.version else "from $protonVersion"})")
    }

    /** After a Restore: the Proton's aarch64 vkd3d DLLs are the original's bytes (sha read back), never MaliBridge's build. */
    private fun checkStock(context: Context, p: Proton, comp: String, wcp: File) {
        val stock = bundleFiles(wcp, if (comp == "dxvk") DxvkPin.rels() else HeapClampPin.rels())
        for ((rel, bytes) in stock) {
            val have = Hashes.sha256(File(p.dir, rel))
            check(have == Hashes.sha256(bytes) && !ourBuild(context, comp, rel, have)) { "Restore of ${LABEL.getValue(comp)} in ${p.name}: $rel is not the original (sha $have)" }
        }
    }

    /** Runs the swaps that waited for a game to close. Cheap when nothing is queued. */
    fun applyQueued(context: Context): List<String> = applyQueued(context) { runtimeManaged(context, it) }

    internal fun applyQueued(context: Context, managed: (String) -> Boolean): List<String> = synchronized(lock) {
        val state = loadState(context)
        val queued = state.sub("queued")
        if (queued.length() == 0) return emptyList()
        val done = mutableListOf<String>()
        val all = protons(context)
        for (pid in queued.keys().asSequence().toList()) {
            val p = all.firstOrNull { it.id == pid } ?: run { queued.remove(pid); null } ?: continue
            if (inUse(context, p)) continue
            val comps = queued.optJSONObject(pid) ?: continue
            for (comp in comps.keys().asSequence().toList()) {
                val q = comps.optJSONObject(comp) ?: continue
                if (managed(comp)) continue
                runCatching {
                    if (q.optString("kind") == "original") {
                        val v = q.optString("protonVersion")
                        applyOriginal(context, p, comp, v, File(originalsDir(context), "$pid/${safeName(v)}/$comp.wcp"), state)
                    } else {
                        val wcp = File(packagesDir(context), q.optString("file"))
                        applyPackage(context, p, packageInfo(context, wcp), wcp, state, q.optBoolean("auto"), q.optBoolean("updater"), q.optBoolean("hand"))
                    }
                    done += "${LABEL[comp]} ${q.optString("label")} → ${p.name}"
                }.onFailure { Log.w(TAG, "queued $comp for ${p.name}", it) }
                comps.remove(comp)
            }
            if (comps.length() == 0) queued.remove(pid)
        }
        saveState(context, state)
        done
    }

    fun cancelQueued(context: Context, protonId: String, comp: String) = synchronized(lock) {
        val state = loadState(context)
        state.sub("queued").optJSONObject(protonId)?.remove(comp)
        saveState(context, state)
    }

    fun dropQueuedPackages(context: Context, files: Set<String>, keep: (String) -> Boolean): Int = synchronized(lock) {
        val state = loadState(context)
        val queued = state.sub("queued")
        var dropped = 0
        for (pid in queued.keys().asSequence().toList()) {
            if (keep(pid)) continue
            val comps = queued.optJSONObject(pid) ?: continue
            for (comp in comps.keys().asSequence().toList()) {
                val entry = comps.optJSONObject(comp) ?: continue
                if (entry.optString("kind") != "package" || entry.optBoolean("auto") || entry.optString("file") !in files) continue
                comps.remove(comp)
                dropped++
            }
            if (comps.length() == 0) queued.remove(pid)
        }
        if (dropped > 0) saveState(context, state)
        dropped
    }

    class StoredPackage(val pkg: Package, val inUse: Boolean)
    class StoredOriginal(val protonId: String, val protonName: String?, val comp: String, val protonVersion: String, val size: Long, val kept: Boolean)
    class Stored(val packages: List<StoredPackage>, val originals: List<StoredOriginal>)

    internal fun liveSelection(key: String, entry: JSONObject, proton: Proton?): Boolean =
        proton != null && (key == "queued" || entry.optString("protonVersion") == proton.version)

    internal fun liveOnAny(key: String, entry: JSONObject, installs: List<Proton>?): Boolean =
        installs?.any { liveSelection(key, entry, it) } == true

    // An installed tool that launches with `name` as the stored twin of a game's FEX choice (a Linux choice on
    // DroidDeck-Bionic, a -bionic one on another Proton): deleting the twin would drop that choice for that tool.
    internal fun twinUser(state: JSONObject, installed: List<Proton>, name: String): Proton? {
        val profiles = state.optJSONObject("profiles") ?: return null
        for (scope in profiles.keys()) {
            val chosen = profiles.optJSONObject(scope)?.optString("fex")?.takeIf { it.isNotEmpty() } ?: continue
            if (fexTwin(chosen) != name) continue
            installed.firstOrNull { !fexFits(it.dir.name, chosen) }?.let { return it }
        }
        return null
    }

    internal fun packagesInUse(state: JSONObject, installed: List<Proton>): Set<String> {
        val byId = installed.groupBy { it.id }
        val names = HashSet<String>()
        for (key in listOf("active", "queued")) {
            val byProton = state.optJSONObject(key) ?: continue
            for (pid in byProton.keys()) {
                val comps = byProton.optJSONObject(pid) ?: continue
                for (comp in comps.keys()) {
                    val entry = comps.optJSONObject(comp) ?: continue
                    if (liveOnAny(key, entry, byId[pid])) entry.optString("file").takeIf { it.isNotEmpty() }?.let(names::add)
                }
            }
        }
        val profiles = state.optJSONObject("profiles")
        for (scope in profiles?.keys() ?: emptyList<String>().iterator()) {
            val profile = profiles?.optJSONObject(scope) ?: continue
            COMPONENTS.forEach { comp ->
                val file = profile.optString(comp).takeIf { it.isNotEmpty() } ?: return@forEach
                names.add(file)
                if (comp == "fex" && installed.any { !fexFits(it.dir.name, file) }) fexTwin(file)?.let(names::add)
            }
        }
        return names
    }

    private fun originalKept(state: JSONObject, installed: Map<String, Proton>, protonId: String, comp: String, version: String): Boolean {
        val current = installed[protonId]?.let { safeName(it.version) == version } == true
        val queued = state.optJSONObject("queued")?.optJSONObject(protonId)?.optJSONObject(comp)
            ?.takeIf { it.optString("kind") == "original" }?.let { safeName(it.optString("protonVersion")) == version } == true
        return current || queued
    }

    fun stored(context: Context): Stored = synchronized(lock) {
        val state = loadState(context)
        val installed = protons(context).distinctBy { it.id }.associateBy { it.id }
        val used = packagesInUse(state, protons(context))
        val originals = originalsDir(context).listFiles()?.filter { it.isDirectory }?.flatMap { proton ->
            proton.listFiles()?.filter { it.isDirectory }?.flatMap { version ->
                COMPONENTS.mapNotNull { comp ->
                    val f = File(version, "$comp.wcp")
                    if (!f.isFile) null else StoredOriginal(
                        proton.name, installed[proton.name]?.name, comp, version.name, f.length(),
                        originalKept(state, installed, proton.name, comp, version.name),
                    )
                }
            }.orEmpty()
        }.orEmpty()
        Stored(packages(context).map { StoredPackage(it, it.file in used) }, originals)
    }

    fun deleteUnusedOriginal(context: Context, protonId: String, comp: String, protonVersion: String): Boolean = synchronized(lock) {
        val state = loadState(context)
        if (originalKept(state, protons(context).associateBy { it.id }, protonId, comp, protonVersion)) return false
        if (comp !in COMPONENTS || listOf(protonId, protonVersion).any { it.isEmpty() || '/' in it || it == "." || it == ".." }) return false
        val f = File(originalsDir(context), "$protonId/$protonVersion/$comp.wcp")
        if (!f.isFile || !f.delete()) return false
        f.parentFile?.takeIf { it.listFiles().isNullOrEmpty() }?.delete()
        f.parentFile?.parentFile?.takeIf { it.listFiles().isNullOrEmpty() }?.delete()
        true
    }

    private fun checkPackageUnused(context: Context, state: JSONObject, name: String) {
        val installed = protons(context).groupBy { it.id }
        for (key in listOf("queued", "active")) {
            val byProton = state.sub(key)
            for (pid in byProton.keys()) {
                val comps = byProton.optJSONObject(pid) ?: continue
                for (comp in comps.keys()) {
                    val entry = comps.optJSONObject(comp) ?: continue
                    check(entry.optString("file") != name || !liveOnAny(key, entry, installed[pid])) {
                        context.getString(R.string.cmgr_package_in_use, name, installed[pid]?.firstOrNull()?.name ?: pid)
                    }
                }
            }
        }
        val profiles = state.sub("profiles")
        for (scope in profiles.keys()) {
            val profile = profiles.optJSONObject(scope) ?: continue
            check(COMPONENTS.none { profile.optString(it) == name }) { context.getString(R.string.cmgr_package_in_use, name, scope) }
        }
    }

    fun carryOver(context: Context, fromDir: String, toDir: String) {
        synchronized(lock) {
            val target = protons(context).firstOrNull { it.id == safeName(toDir) } ?: return
            val state = loadState(context)
            val wanted = carried(state, safeName(fromDir)) { File(packagesDir(context), it).isFile }
            val active = state.sub("active").optJSONObject(target.id)
            val queued = state.sub("queued").sub(target.id)
            var changed = false
            wanted.forEach { (comp, entry) ->
                if (comp == "fex" && !fexFits(target.dir.name, entry.optString("file"))) return@forEach
                if (active?.has(comp) != true && !queued.has(comp)) {
                    queued.put(comp, entry)
                    changed = true
                }
            }
            if (queued.length() == 0) state.sub("queued").remove(target.id)
            if (changed) saveState(context, state)
        }
    }

    internal fun carried(state: JSONObject, from: String, present: (String) -> Boolean): Map<String, JSONObject> = buildMap {
        state.optJSONObject("active")?.optJSONObject(from)?.let { active ->
            active.keys().forEach { comp ->
                val entry = active.optJSONObject(comp) ?: return@forEach
                val file = entry.optString("file")
                if (comp in COMPONENTS && file.endsWith(".wcp") && present(file)) {
                    put(comp, JSONObject().put("kind", "package").put("file", file).put("label", entry.optString("label")))
                }
            }
        }
        state.optJSONObject("queued")?.optJSONObject(from)?.let { queued ->
            queued.keys().forEach { comp ->
                val entry = queued.optJSONObject(comp) ?: return@forEach
                if (comp in COMPONENTS && entry.optString("kind") == "package" && present(entry.optString("file"))) put(comp, entry)
            }
        }
    }

    fun forgetProton(context: Context, dirName: String): Boolean = synchronized(lock) {
        val id = safeName(dirName)
        if (protons(context).any { it.id == id }) return true
        val state = loadState(context)
        val selected = listOf("active", "queued").map { state.sub(it).remove(id) != null }.any { it }
        val published = File(launchDir(context), "desired.tsv")
        val listed = published.takeIf { it.isFile }
            ?.useLines { rows -> rows.any { it.split('\t').getOrNull(1) == dirName } } == true
        if ((selected || listed) && runCatching { saveState(context, state) }.onFailure { Log.w(TAG, "forget $id", it) }.isFailure) return false
        val originals = File(originalsDir(context), id)
        val store = File(launchDir(context), "store")
        val used = published.takeIf { it.isFile }?.useLines { rows ->
            rows.mapNotNull { it.substringAfterLast('\t').substringAfter("/store/", "").substringBefore('/').ifEmpty { null } }.toSet()
        }.orEmpty()
        val unpacked = originals.listFiles().orEmpty().flatMap { version ->
            version.listFiles().orEmpty().map { File(store, "original-$id-${version.name}-${it.name.removeSuffix(".wcp")}") }
        }.filter { it.name !in used }
        if (unpacked.any { File(it, ".complete").delete(); !it.deleteRecursively() && it.exists() }) return false
        originals.deleteRecursively()
        true
    }

    private fun storePackage(context: Context, part: File, dest: File, replaceInUse: Boolean = false): String {
        try {
            val existed = dest.exists()
            if (dest.isFile && runCatching { Hashes.sha256(dest) }.getOrNull()?.equals(Hashes.sha256(part), true) == true) return IMPORT_UNCHANGED
            if (existed && !replaceInUse) checkPackageUnused(context, loadState(context), dest.name)
            val store = File(launchDir(context), "store").canonicalFile
            val cacheKey = unpackedCacheKey(dest.name)
            val unpacked = File(store, cacheKey).canonicalFile
            check(unpacked.parentFile == store) { "Invalid unpacked component cache path for ${dest.name}" }
            val complete = File(unpacked, ".complete")
            if (complete.exists()) check(complete.delete()) { "Could not invalidate unpacked component ${dest.name}" }
            // Atomic swap; never delete the old package first (a failed rename used to leave nothing or the old one silently).
            try {
                java.nio.file.Files.move(part.toPath(), dest.toPath(), java.nio.file.StandardCopyOption.ATOMIC_MOVE, java.nio.file.StandardCopyOption.REPLACE_EXISTING)
            } catch (e: java.io.IOException) {
                Log.w(TAG, "atomic swap of ${dest.name} failed, trying a plain rename", e)
                check(part.renameTo(dest)) { "Could not store ${dest.name}" }
            }
            if (!unpacked.deleteRecursively() && unpacked.exists()) {
                check(!complete.exists()) { "Could not invalidate unpacked component ${dest.name}" }
                Log.w(TAG, "Could not remove stale unpacked files for ${dest.name}; cache marker is invalidated")
            }
            return if (existed) IMPORT_REPLACED else IMPORT_NEW
        } finally {
            part.delete()
        }
    }

    internal fun unpackedCacheKey(filename: String): String = safeName(filename.removeSuffix(".wcp")).also {
        require(it != "." && it != "..") { "Invalid component cache name" }
    }

    fun deletePackage(context: Context, file: String): String = synchronized(lock) {
        val name = safeName(file)
        val state = loadState(context)
        val twinTool = twinUser(state, protons(context), name)
        check(twinTool == null) { context.getString(R.string.cmgr_package_in_use, name, twinTool?.name ?: "") }
        val installed = protons(context).groupBy { it.id }
        var changed = false
        for (key in listOf("queued", "active")) {
            val byProton = state.sub(key)
            for (pid in byProton.keys().asSequence().toList()) {
                val comps = byProton.optJSONObject(pid) ?: continue
                for (comp in comps.keys().asSequence().toList()) {
                    val entry = comps.optJSONObject(comp) ?: continue
                    if (entry.optString("file") != name) continue
                    check(!liveOnAny(key, entry, installed[pid])) { context.getString(R.string.cmgr_package_in_use, name, installed[pid]?.firstOrNull()?.name ?: pid) }
                    comps.remove(comp)
                    changed = true
                }
                if (comps.length() == 0) byProton.remove(pid)
            }
        }
        val f = File(packagesDir(context), name)
        check(f.isFile) { context.getString(R.string.cmgr_package_not_stored, name) }
        val profiles = state.sub("profiles")
        for (scope in profiles.keys().asSequence().toList()) {
            val profile = profiles.optJSONObject(scope) ?: continue
            for (comp in COMPONENTS.filter { profile.optString(it) == name }) {
                rememberProfiledComponent(state, comp)
                profile.remove(comp)
                changed = true
            }
            if (profile.length() == 0) profiles.remove(scope)
        }
        check(f.delete()) { name }
        if (changed) saveState(context, state)
        context.getString(R.string.cmgr_deleted, name)
    }

    fun deleteOriginal(context: Context, protonId: String, comp: String, protonVersion: String): String = synchronized(lock) {
        val p = proton(context, protonId)
        check(safeName(p.version) != protonVersion) { context.getString(R.string.cmgr_original_kept) }
        val f = File(originalsDir(context), "$protonId/${safeName(protonVersion)}/$comp.wcp")
        check(f.isFile) { context.getString(R.string.cmgr_not_stored) }
        f.delete()
        f.parentFile?.takeIf { it.listFiles().isNullOrEmpty() }?.delete()
        context.getString(R.string.cmgr_deleted_original, protonVersion, LABEL[comp])
    }

    fun importPackage(context: Context, source: File, name: String): Package = synchronized(lock) {
        val info = packageInfo(context, source)
        val dest = File(packagesDir(context), safeName(name).let { if (it.endsWith(".wcp")) it else "$it.wcp" })
        // Extract-and-verify happened above (packageInfo read the profile); the swap below is a single atomic rename, so a
        // failure leaves the installed package as it was. A per-game pick holds the NAME, so it follows the new content.
        val outcome = storePackage(context, source.copyTo(File(dest.parentFile, dest.name + ".part"), overwrite = true), dest, replaceInUse = true)
        Log.i(TAG, "import of ${dest.name}: ${when (outcome) {
            IMPORT_UNCHANGED -> "already installed (same content), nothing changed"
            IMPORT_REPLACED -> "replaced the installed package with different content"
            else -> "installed"
        }}")
        info.copy(file = dest.name, importOutcome = outcome)
    }

    const val IMPORT_NEW = "new"
    const val IMPORT_REPLACED = "replaced"
    const val IMPORT_UNCHANGED = "unchanged"


    fun catalog(context: Context, force: Boolean): Catalog {
        val cache = catalogFile(context)
        if (!force && cache.isFile) runCatching { return parseCatalog(JSONObject(cache.readText())) }
        if (!force) return Catalog(emptyList(), 0)
        val items = JSONArray()
        val previous = if (cache.isFile) runCatching { JSONObject(cache.readText()).optJSONArray("items") }.getOrNull() else null
        var fetched = 0
        for ((repo, tag) in SOURCES) {
            val body = Downloader.downloadString("https://api.github.com/repos/$repo/releases/tags/$tag")
            val assets = body?.let { runCatching { JSONObject(it).optJSONArray("assets") }.getOrNull() }
            if (assets == null) {
                keepSource(previous, tag, items)
                continue
            }
            fetched++
            for (i in 0 until assets.length()) {
                val a = assets.getJSONObject(i)
                val name = a.optString("name")
                if (!name.endsWith(".wcp")) continue
                if (!Hashes.isGithubSha256(a.optString("digest"))) continue
                val comp = assetComp(tag, name) ?: continue
                items.put(JSONObject().put("file", name).put("comp", comp).put("release", tag)
                    .put("url", a.optString("browser_download_url")).put("size", a.optLong("size")).put("digest", a.optString("digest")))
            }
        }
        if (fetched == 0 && cache.isFile) runCatching { return parseCatalog(JSONObject(cache.readText())) }
        val out = JSONObject().put("items", items).put("fetchedAt", System.currentTimeMillis() / 1000)
        val tmp = File(cache.parentFile, cache.name + ".tmp")
        tmp.writeText(out.toString()); tmp.renameTo(cache)
        return parseCatalog(out)
    }

    internal fun keepSource(previous: JSONArray?, tag: String, into: JSONArray) {
        previous ?: return
        for (i in 0 until previous.length()) previous.optJSONObject(i)?.takeIf { it.optString("release") == tag }?.let(into::put)
    }

    private fun parseCatalog(o: JSONObject): Catalog {
        val arr = o.optJSONArray("items") ?: JSONArray()
        val items = (0 until arr.length()).map { arr.getJSONObject(it) }.map {
            CatalogItem(it.optString("file"), it.optString("comp"), it.optString("release"), it.optString("url"), it.optLong("size"), it.optString("digest"))
        }.sortedWith(CATALOG_ORDER)
        return Catalog(items, o.optLong("fetchedAt"))
    }

    internal fun assetComp(release: String, name: String): String? = RELEASES[release] ?: when (release) {
        DD_NIGHTLY -> NIGHTLY_PREFIXES.entries.firstOrNull { name.startsWith(it.key) }?.value
        DD_BIONIC -> "fex"
        else -> null
    }

    internal val CATALOG_ORDER: Comparator<CatalogItem> =
        compareBy<CatalogItem> { it.comp }.thenBy { it.release == DD_NIGHTLY }.then(newestFirst { it.file })

    internal fun nightlyPairs(items: List<CatalogItem>): Map<CatalogItem, CatalogItem> {
        val stable = items.filter { it.release != DD_NIGHTLY }
        return items.filter { it.release == DD_NIGHTLY }.mapNotNull { n ->
            val base = n.file.removePrefix("DD-").removeSuffix("-nightly.wcp").substringBefore('+')
            val rev = Regex(Regex.escape(base) + "(-\\d+)?-linux\\.wcp")
            stable.filter { it.comp == n.comp && rev.matches(it.file) }
                .maxWithOrNull { a, b -> ProtonExtras.compareVersions(a.file, b.file) }?.let { it to n }
        }.groupBy({ it.first }, { it.second })
            .mapValues { (_, ns) -> ns.maxWith { a, b -> ProtonExtras.compareVersions(a.file, b.file) } }
    }

    internal fun allowedDownload(url: String) = DOWNLOAD_REPOS.any { url.startsWith("https://github.com/$it/releases/download/") }

    private fun <T> newestFirst(of: (T) -> String): Comparator<T> =
        Comparator { a, b -> ProtonExtras.compareVersions(of(b), of(a)) }

    internal data class ForcedPackage(
        val families: Set<GpuInfo.Family>,
        val comp: String,
        val file: String,
        val release: String,
        val models: Set<Int> = emptySet(),
        val autoFile: String? = null,
        val autoRelease: String? = null,
    ) {
        fun matches(gpu: GpuInfo) = gpu.family in families && (models.isEmpty() || gpu.model in models)

        fun autoRule(): ForcedPackage? =
            if (autoFile != null && autoRelease != null) copy(file = autoFile, release = autoRelease, autoFile = null, autoRelease = null) else null
    }

    internal val FORCED_PACKAGES = listOf(
        ForcedPackage(setOf(GpuInfo.Family.A6XX), "dxvk", "dxvk-2.7.1-linux.wcp", "Dxvk-Linux",
            autoFile = "dxvk-gplasync-2.7.1-1-linux.wcp", autoRelease = "Dxvk-gplasync-Linux"),
    )

    internal fun autoDxvk(gpu: GpuInfo): ForcedPackage? = forcedDxvk(gpu)?.autoRule()

    internal fun forcedDxvk(gpu: GpuInfo): ForcedPackage? = FORCED_PACKAGES.firstOrNull { it.comp == "dxvk" && it.matches(gpu) }

    private val ARM64EC_PROBE = mapOf("dxvk" to "d3d11.dll", "vkd3d" to "d3d12.dll")

    fun arm64ec(context: Context, p: Proton, comp: String): Boolean? = stockProbe(context, p, comp)?.let(ComponentUpdates::arm64ec)

    fun arm64x(context: Context, p: Proton, comp: String): Boolean? = stockProbe(context, p, comp)?.let(ComponentUpdates::arm64x)

    fun packageArm64x(context: Context, file: String, comp: String): Boolean {
        val dir = "${COMP_DIR[comp] ?: return false}/aarch64-windows/"
        val f = File(packagesDir(context), safeName(file)).takeIf { it.isFile } ?: return false
        val dlls = runCatching {
            readWcp(f) { tar ->
                val found = HashMap<String, ByteArray>()
                while (true) {
                    val e = tar.nextTarEntry ?: break
                    val rel = normalize(e.name)
                    if (!e.isDirectory && rel.startsWith(dir) && '/' !in rel.removePrefix(dir)) found[rel.removePrefix(dir)] = tar.readBytes()
                }
                found
            }
        }.getOrNull() ?: return false
        return ComponentUpdates.allArm64x(dlls, COMP_DLLS.getValue(comp))
    }

    private fun readWcpEntry(f: File, rel: String): ByteArray? = readWcp(f) { tar ->
        var found: ByteArray? = null
        while (found == null) {
            val e = tar.nextTarEntry ?: break
            if (!e.isDirectory && normalize(e.name) == rel) found = tar.readBytes()
        }
        found
    }

    private fun stockProbe(context: Context, p: Proton, comp: String): ByteArray? {
        val rel = "${COMP_DIR[comp] ?: return null}/aarch64-windows/${ARM64EC_PROBE.getValue(comp)}"
        val original = synchronized(lock) {
            val swapped = loadState(context).optJSONObject("active")?.optJSONObject(p.id)?.optJSONObject(comp)
                ?.let { liveSelection("active", it, p) } == true
            if (!swapped) return File(p.dir, rel).takeIf { it.isFile }?.let { runCatching { it.readBytes() }.getOrNull() }
            originalFile(context, p, comp).takeIf { it.isFile } ?: return null
        }
        return runCatching { readWcpEntry(original, rel) }.getOrNull()
    }

    // DroidDeck-Bionic loads only Android builds of FEX's unix libraries; other Protons only glibc builds.
    internal fun bionicTool(dirName: String?): Boolean = dirName?.startsWith("DroidDeck-Bionic") == true

    internal fun bionicFex(file: String): Boolean = file.endsWith("-bionic.wcp", ignoreCase = true)

    internal fun fexFits(toolDir: String?, file: String): Boolean = bionicTool(toolDir) == bionicFex(file)

    internal fun fexTwin(file: String): String? = when {
        file.endsWith("-linux.wcp", ignoreCase = true) -> file.dropLast("-linux.wcp".length) + "-bionic.wcp"
        file.endsWith("-bionic.wcp", ignoreCase = true) -> file.dropLast("-bionic.wcp".length) + "-linux.wcp"
        else -> null
    }

    internal fun launchFex(toolDir: String, file: String, stored: (String) -> Boolean): String? =
        if (fexFits(toolDir, file)) file else fexTwin(file)?.takeIf(stored)

    internal fun <T> forTool(comp: String, toolDir: String?, items: List<T>, selected: String? = null, file: (T) -> String): List<T> =
        if (comp != "fex") items else items.filter { file(it) == selected || fexFits(toolDir, file(it)) }

    fun supports(p: Proton, comp: String): Boolean =
        if (comp == "fex") File(p.dir, FEX_FILES.first()).isFile else File(p.dir, "${COMP_DIR.getValue(comp)}/aarch64-windows").isDirectory

    fun hardwareDxvk(context: Context): Boolean =
        runtimeManaged(context, "dxvk") || FORCED_PACKAGES.any { it.comp == "dxvk" && it.matches(GpuInfo.detect()) } ||
            (com.droiddeck.launcher.core.DeviceSupport.vkBridge(context) && !SessionPrefs.bridgeProtonDxvk(context) &&
                bridgeDxvk(AppVulkan.detect(context)) != null)

    /**
     * DroidDeck 0.7.0's component auto-updates (#2156) must not manage DXVK where the bridge's own DXVK rule decides (ledger 220:
     * a DXVK needing Vulkan 1.3 swapped in on a Vulkan 1.1 bridge phone). That covers the first start too, before the bridge
     * has written what Vulkan it offers (AppVulkan unknown): auto-updates wait until it is known.
     */
    fun autoUpdatesLeaveDxvk(context: Context): Boolean {
        if (hardwareDxvk(context)) return true
        val bridge = com.droiddeck.launcher.core.DeviceSupport.vkBridge(context)
        return leaveDxvkFor(false, bridge, bridge && SessionPrefs.bridgeProtonDxvk(context), if (bridge) AppVulkan.detect(context) else null)
    }

    internal fun leaveDxvkFor(hardware: Boolean, bridge: Boolean, protonDxvk: Boolean, vk: AppVulkan?): Boolean =
        hardware || (bridge && !protonDxvk && (vk == null || bridgeDxvk(vk) != null))

    /** DXVK on this device is chosen by DroidDeck (a hardware rule or the PowerVR system runtime), not per game. */
    fun dxvkPickedByDroidDeck(context: Context): Boolean =
        runtimeManaged(context, "dxvk") || FORCED_PACKAGES.any { it.comp == "dxvk" && it.matches(GpuInfo.detect()) }

    /** The newest DXVK version this bridge device can run (bridgeDxvk, ledger 220), null = no limit; [vk] null = not known. */
    fun bridgeDxvkCap(vk: AppVulkan?): String? =
        bridgeDxvk(vk)?.file?.removePrefix("dxvk-")?.removeSuffix("-linux.wcp")

    fun autoDxvkHeld(context: Context): Boolean =
        hardwareDxvk(context) && (runtimeManaged(context, "dxvk") || autoDxvk(GpuInfo.detect()) == null)

    fun pinnedAutoDxvk(context: Context): String? =
        if (SessionPrefs.componentMode(context, "dxvk") == ComponentUpdates.AUTO) autoDxvk(GpuInfo.detect())?.file else null

    data class Choice(val file: String, val auto: Boolean, val protonVersion: String, val hand: Boolean = false) /* hand: picked in Components (12-01) */

    /** Every pick a player already has (not an Auto put) marked as made by hand, so Auto never moves it (12-01: never
     *  change a player's existing pick; run once, by the update that brings the app-update rule). Returns how many were marked. */
    fun markPicksByHand(context: Context): Int = synchronized(lock) {
        val state = loadState(context)
        val active = state.optJSONObject("active") ?: return 0
        var n = 0
        for (pid in active.keys()) {
            val comps = active.optJSONObject(pid) ?: continue
            for (c in comps.keys()) {
                val e = comps.optJSONObject(c) ?: continue
                if (e.optBoolean("auto") || e.optBoolean("hand")) continue
                e.put("hand", true)
                n++
            }
        }
        if (n > 0) saveState(context, state)
        n
    }

    fun activeChoices(context: Context): Map<String, Map<String, Choice>> = synchronized(lock) {
        val active = loadState(context).optJSONObject("active") ?: return emptyMap()
        active.keys().asSequence().toList().associateWith { pid ->
            val comps = active.optJSONObject(pid) ?: JSONObject()
            comps.keys().asSequence().toList().mapNotNull { c ->
                comps.optJSONObject(c)?.let { c to Choice(it.optString("file"), it.optBoolean("auto"), it.optString("protonVersion"), it.optBoolean("hand")) }
            }.toMap()
        }
    }

    fun selectedPackages(context: Context): Set<String> = synchronized(lock) {
        packagesInUse(loadState(context), protons(context))
    }

    fun deleteUnused(context: Context, file: String): Boolean = synchronized(lock) {
        val name = safeName(file)
        val f = File(packagesDir(context), name)
        if (!f.isFile || name in packagesInUse(loadState(context), protons(context))) return false
        deletePackage(context, name)
        true
    }

    fun storedFiles(context: Context): List<String> =
        packagesDir(context).listFiles()?.filter { it.isFile && it.name.endsWith(".wcp") }?.map { it.name } ?: emptyList()

    fun isStored(context: Context, file: String): Boolean = File(packagesDir(context), safeName(file)).isFile

    /** `handPicked`: the player's own pick (not an automatic one) that can still be put on the updated Proton (pick508, D2). */
    internal fun forcedPackageWanted(activeFile: String?, protonVersionMatches: Boolean, handPicked: Boolean = false): Boolean =
        activeFile.isNullOrEmpty() || (!protonVersionMatches && !handPicked)

    /** The GPU's limit when a hand-picked DXVK is above it (it is kept and warned about, never replaced), else null. */
    internal fun handPickAbove(file: String, ceiling: DxvkCeiling?): String? =
        ceiling?.takeIf { c -> dxvkVersion(file)?.let { above(it, c.max) } == true }?.reason

    internal fun bridgeDxvk(vk: AppVulkan?): ForcedPackage? = when {
        vk == null -> null
        !vk.atLeast(1, 1) -> null
        !vk.atLeast(1, 3) -> ForcedPackage(emptySet(), "dxvk", DXVK_FOR_VULKAN_1_1, "Dxvk-Linux")
        vk.shaderInt64 == false || (vk.maxPushConstants ?: 256) < 256 ->
            ForcedPackage(emptySet(), "dxvk", DXVK_FOR_VULKAN_1_3_NO_INT64, "Dxvk-Linux")
        else -> null
    }

    internal const val DXVK_FOR_VULKAN_1_1 = "dxvk-1.10.3-linux.wcp"
    internal const val DXVK_FOR_VULKAN_1_3_NO_INT64 = "dxvk-2.6.2-linux.wcp"

    /** The newest DXVK package this GPU can run, and why ([bridgeDxvk]'s thresholds). null = any. */
    internal data class DxvkCeiling(val file: String, val max: List<Int>, val reason: String)

    internal fun dxvkCeiling(vk: AppVulkan?): DxvkCeiling? {
        val pkg = bridgeDxvk(vk) ?: return null
        val reason = when {
            vk == null -> return null
            !vk.atLeast(1, 3) -> "this GPU offers Vulkan ${vk.major}.${vk.minor}; DXVK 2 and later need 1.3"
            vk.shaderInt64 == false -> "this GPU has no 64-bit integers in shaders"
            else -> "this GPU has ${vk.maxPushConstants} bytes of push constants; newer DXVK needs 256"
        }
        return DxvkCeiling(pkg.file, dxvkVersion(pkg.file) ?: return null, reason)
    }

    /** What the launch table is guarded against: the device's ceiling in a bridge session that picks DXVK. */
    internal var dxvkCeilingFor: (Context) -> DxvkCeiling? = { ctx ->
        if (com.droiddeck.launcher.core.DeviceSupport.vkBridge(ctx) && !SessionPrefs.bridgeProtonDxvk(ctx)) dxvkCeiling(AppVulkan.detect(ctx)) else null
    }

    private val VERSION = Regex("""(\d+)\.(\d+)(?:\.(\d+))?""")

    internal fun dxvkVersion(name: String): List<Int>? =
        VERSION.find(name)?.groupValues?.let { g -> listOf(g[1].toInt(), g[2].toInt(), g[3].toIntOrNull() ?: 0) }

    private val EMBEDDED = Regex("""\u0000v(\d+)\.(\d+)(?:\.(\d+))?(?:-\d+-g[0-9a-f]{6,})?\u0000""")

    /** DXVK's version string inside its own dxgi.dll ('v3.1.1-134-g2cb40186c43d6170'). */
    internal fun embeddedDxvkVersion(bytes: ByteArray): List<Int>? =
        EMBEDDED.find(String(bytes, Charsets.ISO_8859_1))?.groupValues?.let { g -> listOf(g[1].toInt(), g[2].toInt(), g[3].toIntOrNull() ?: 0) }

    private val stockVersions = HashMap<String, List<Int>?>()

    private fun stockDxvkVersion(p: Proton): List<Int>? {
        val dll = File(p.dir, "${COMP_DIR.getValue("dxvk")}/aarch64-windows/dxgi.dll")
        val key = "${dll.path}:${dll.length()}:${dll.lastModified()}"
        return synchronized(stockVersions) {
            stockVersions.getOrPut(key) { runCatching { embeddedDxvkVersion(dll.readBytes()) }.getOrNull() }
        }
    }

    internal fun above(v: List<Int>, max: List<Int>): Boolean {
        for (i in 0 until 3) {
            val a = v.getOrElse(i) { 0 }
            val b = max.getOrElse(i) { 0 }
            if (a != b) return a > b
        }
        return false
    }

    private data class ForcedRule(
        val pkg: ForcedPackage,
        val auto: Boolean,
        val covers: (Proton) -> Boolean,
        val replaces: String? = null,
        val label: String? = null,
    )

    internal fun autoDxvkUndoWanted(bridgeSession: Boolean, keepProtonDxvk: Boolean, vulkan: AppVulkan?, bridgeRule: ForcedPackage?): Boolean =
        !bridgeSession || keepProtonDxvk || (vulkan != null && bridgeRule == null)

    private fun dropQueuedAuto(context: Context, installed: List<Proton>) = synchronized(lock) {
        val state = loadState(context)
        var changed = false
        for (p in installed) {
            val q = state.optJSONObject("queued")?.optJSONObject(p.id) ?: continue
            if (q.optJSONObject("dxvk")?.optBoolean("auto") == true) { q.remove("dxvk"); changed = true }
        }
        if (changed) saveState(context, state)
    }

    internal fun autoChoiceStale(entry: JSONObject?, wantedFile: String?): Boolean =
        entry != null && entry.optBoolean("auto") && entry.optString("file") != wantedFile

    internal fun catalogMatch(items: List<CatalogItem>, file: String, release: String): CatalogItem? =
        items.firstOrNull { it.file == file && it.release == release }

    private val forcedLock = Any()

    fun ensureForcedPackages(context: Context): String? = synchronized(forcedLock) { ensureForcedPackages(
        context, GpuInfo.detect(),
        { file, release -> catalogItem(context, file, release) },
        { download(context, it) {} },
        { id, file -> swap(context, id, file) },
        vulkan = AppVulkan.detect(context),
        bridgeSession = com.droiddeck.launcher.core.DeviceSupport.vkBridge(context),
        applyAuto = { id, file -> swap(context, id, file, auto = true) },
        undoAuto = { id, comp -> undoAutoChoice(context, id, comp) },
        keepProtonDxvk = SessionPrefs.bridgeProtonDxvk(context),
        autoPossible = !com.droiddeck.launcher.core.DeviceSupport.adreno(),
        dxvkAuto = pinnedAutoDxvk(context) != null,
    ) }

    fun settleAutoDxvk(context: Context) {
        val app = context.applicationContext
        Thread({
            runCatching { ensureForcedPackages(app) }
                .onSuccess { if (it != null) Log.i(TAG, it) }
                .onFailure { Log.w(TAG, "automatic DXVK", it) }
        }, "auto-dxvk").start()
    }

    internal fun undoAutoChoice(context: Context, protonId: String, comp: String): String = synchronized(lock) {
        val p = proton(context, protonId)
        val state = loadState(context)
        val entry = state.sub("active").optJSONObject(p.id)?.optJSONObject(comp)
        val sameProton = entry?.optString("protonVersion") == p.version
        if (sameProton && originalFile(context, p, comp).isFile)
            return restore(context, protonId, comp, safeName(p.version))
        if (sameProton) {
            Log.w(TAG, "${p.name}: its own ${LABEL[comp]} copy is gone; keeping ${entry?.optString("label")}")
            return "${LABEL[comp]}: ${p.name} keeps ${entry?.optString("label")} (its own copy is gone)"
        }
        state.sub("active").optJSONObject(p.id)?.remove(comp)
        saveState(context, state)
        "${LABEL[comp]}: ${p.name} keeps its own copy"
    }

    internal fun ensureForcedPackages(
        context: Context,
        gpu: GpuInfo,
        lookup: (file: String, release: String) -> CatalogItem?,
        fetch: (CatalogItem) -> Unit,
        apply: (protonId: String, file: String) -> String,
        vulkan: AppVulkan? = null,
        bridgeSession: Boolean = false,
        applyAuto: (protonId: String, file: String) -> String = apply,
        undoAuto: (protonId: String, comp: String) -> String = { _, _ -> "" },
        keepProtonDxvk: Boolean = false,
        autoPossible: Boolean = true,
        dxvkAuto: Boolean = false,
        follows: (Proton) -> Boolean = ComponentUpdates::follows,
        stored: (String) -> Boolean = { File(packagesDir(context), safeName(it)).isFile },
        report: (ReplacedNotice.Note) -> Unit = { note -> runCatching { ReplacedNotice.recordLocal(context, note) } },
    ): String? {
        val chooseDxvk = bridgeSession && !keepProtonDxvk
        val bridgeRule = if (chooseDxvk) bridgeDxvk(vulkan) else null
        val family = FORCED_PACKAGES.filter { it.matches(gpu) }
        val pinned = if (dxvkAuto) family.mapNotNull { base -> base.autoRule()?.let { base to it } } else emptyList()
        val rules = family.map { base -> ForcedRule(base, false, if (pinned.any { it.first == base }) { p -> !follows(p) } else { _ -> true }) } +
            pinned.map { (base, rule) -> ForcedRule(rule, true, follows, replaces = base.file) } +
            listOfNotNull(bridgeRule?.let { ForcedRule(it, true, { true }, label = "${vulkan?.label}: DXVK ${it.file}") })
        if (rules.isEmpty() && !autoPossible) return null
        val installed = protons(context)
        val lines = mutableListOf<String>()
        fun each(p: Proton, what: () -> String): String =
            runCatching(what).getOrElse { e -> Log.w(TAG, "${p.name}: ${e.message}", e); "${p.name}: ${e.message ?: e.javaClass.simpleName}" }
        if (autoPossible && autoDxvkUndoWanted(bridgeSession, keepProtonDxvk, vulkan, bridgeRule)) {
            dropQueuedAuto(context, installed)
            val state = loadState(context)
            for (p in installed) {
                val entry = state.optJSONObject("active")?.optJSONObject(p.id)?.optJSONObject("dxvk")
                if (autoChoiceStale(entry, null)) lines.add(each(p) { undoAuto(p.id, "dxvk") })
            }
        }
        val ceiling = if (chooseDxvk) dxvkCeiling(vulkan) else null
        val handled = HashSet<String>()
        for ((rule, auto, covers, replaces, label) in rules) {
            val state = loadState(context)
            val targets = installed.filter { p ->
                val active = state.optJSONObject("active")?.optJSONObject(p.id)?.optJSONObject(rule.comp)
                val current = active?.optString("protonVersion") == p.version
                val file = active?.optString("file")
                // pick508 (D2): the player's own DXVK pick goes back onto the updated Proton when this GPU can run it; the
                // forced package replaces it only where it cannot (and the player is told).
                val handPick = rule.comp == "dxvk" && active != null && !active.optBoolean("auto") && !current &&
                    !file.isNullOrEmpty() && file != rule.file && !file.startsWith("original ") && covers(p)
                if (handPick && stored(file!!)) {
                    if (handled.add(p.id)) {
                        lines.add(each(p) { apply(p.id, file) })
                        handPickAbove(file, ceiling)?.let { reason ->
                            report(ReplacedNotice.Note("proton:${p.id}", p.name, rule.comp, file.removeSuffix(".wcp"), file.removeSuffix(".wcp"),
                                "gpu_ceiling_warn", detail = reason))
                        }
                    }
                    false
                } else {
                    if (handPick && handled.add(p.id)) {
                        report(ReplacedNotice.Note("proton:${p.id}", p.name, rule.comp, file!!.removeSuffix(".wcp"),
                            rule.file.removeSuffix(".wcp"), "not_installed"))
                        noteChange(context, "components: ${p.name} updated, your ${LABEL[rule.comp]} pick ${file.removeSuffix(".wcp")} is not stored any more; " +
                            "${rule.file.removeSuffix(".wcp")} is put in")
                    }
                    covers(p) && (forcedPackageWanted(file, current) ||
                        (auto && autoChoiceStale(active, rule.file)) || (replaces != null && current && active?.optString("file") == replaces))
                }
            }
            if (targets.isEmpty()) continue
            val missing = missingPackage(context, rule, lookup, fetch)
            if (missing != null) {
                lines.add(missing)
                continue
            }
            if (label != null) lines.add(label)
            lines.add(targets.joinToString("; ") { p -> if (auto) each(p) { applyAuto(p.id, rule.file) } else apply(p.id, rule.file) })
        }
        // The launch guard (prepareLaunchState) needs the ceiling's package stored even where every Proton keeps the
        // player's own pick.
        if (bridgeRule != null && !File(packagesDir(context), safeName(bridgeRule.file)).isFile)
            missingPackage(context, bridgeRule, lookup, fetch)?.let { lines.add(it) }
        return lines.filter { it.isNotEmpty() }.joinToString("; ").ifEmpty { null }
    }

    private fun missingPackage(
        context: Context,
        rule: ForcedPackage,
        lookup: (file: String, release: String) -> CatalogItem?,
        fetch: (CatalogItem) -> Unit,
    ): String? {
        val wcp = File(packagesDir(context), safeName(rule.file))
        if (wcp.isFile && runCatching { packageInfo(context, wcp) }.isSuccess) return null
        wcp.delete()
        val item = lookup(rule.file, rule.release)
            ?: return "${rule.file} is not in the Nightlies listing; ${LABEL.getValue(rule.comp)} stays on the Proton's copy"
        if (!autoDigestMatches(rule.release, item))
            return "${rule.file} in the Nightlies listing is not the build MaliBridge pinned; ${LABEL.getValue(rule.comp)} stays on the Proton's copy"
        fetch(item)
        return null
    }

    /**
     * MaliBridge: a package the app picks by itself (bridge DXVK, forced packages, known games) must be the build pinned
     * in this release (CatalogPins.nightlySha256), not whatever the live listing now carries under that name. A
     * package without a pin, or one the player picks from the list, is taken as listed.
     */
    internal fun autoDigestMatches(release: String, item: CatalogItem, pinned: String? = com.droiddeck.launcher.core.CatalogPins.nightlySha256(release, item.file)): Boolean =
        pinned == null || item.digest.substringAfter(':').equals(pinned, ignoreCase = true)

    internal fun catalogItem(context: Context, file: String, release: String): CatalogItem? =
        resolveCatalogItem(file, release, { catalog(context, false).items }, { catalog(context, true).items })

    internal fun resolveCatalogItem(
        file: String,
        release: String,
        cached: () -> List<CatalogItem>,
        refresh: () -> List<CatalogItem>,
    ): CatalogItem? = catalogMatch(cached(), file, release) ?: catalogMatch(refresh(), file, release)

    fun download(context: Context, item: CatalogItem, progress: (Int) -> Unit): Package {
        require(allowedDownload(item.url)) { context.getString(R.string.cmgr_nightlies_only) }
        require(Hashes.isGithubSha256(item.digest)) { context.getString(R.string.cmgr_list_predates_checksums) }
        val dest = File(packagesDir(context), safeName(item.file))
        val part = File(dest.parentFile, dest.name + ".part")
        check(Downloader.downloadFile(item.url, part, true, item.digest.substringAfter(':')) { f -> progress(if (f < 0) -1 else (f * 100).toInt().coerceIn(0, 100)) }) {
            context.getString(if (item.release == DD_NIGHTLY) R.string.cmgr_nightly_replaced else R.string.user_apps_download_failed)
        }
        if (!Hashes.sha256(part).equals(item.digest.substringAfter(':'), true)) { part.delete(); error(context.getString(R.string.cmgr_checksum_mismatch)) }
        val info = runCatching { packageInfo(context, part) }.getOrElse { part.delete(); throw it }
        synchronized(lock) { storePackage(context, part, dest) }
        return info.copy(file = dest.name)
    }
}
