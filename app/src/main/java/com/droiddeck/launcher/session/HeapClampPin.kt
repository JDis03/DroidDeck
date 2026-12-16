package com.droiddeck.launcher.session

import android.content.Context
import com.droiddeck.launcher.core.Hashes
import com.github.luben.zstd.ZstdInputStream
import com.github.luben.zstd.ZstdOutputStream
import com.droiddeck.launcher.R
import org.apache.commons.compress.archivers.tar.TarArchiveEntry
import org.apache.commons.compress.archivers.tar.TarArchiveOutputStream
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.io.InputStream

/**
 * MaliBridge's vkd3d-proton for ALLOW-LISTED games on DroidDeck-Proton, phones under 14 GB of RAM (ledger 500 +
 * No-regress rule 11-24: Stray DX12 grew its heap in every arm, so only games with a proven 0-grow run get it).
 *
 * 12-01: d3d12core = vkd3d fix/t165-fp16-clean 61d92bd8 (sha 6bc8799e) = pin + desc shadow + defer cap (2e7dfb12, scrubbed 10d2ada8)
 * + 16-bit shaders allowed when only minStorageBufferOffsetAlignment > 16 fails (Mali reports 64; ledger 456: FSR compute shaders);
 * its mb_heap_clamp path is the RE8 pin's (off-path test), mb_desc_shadow refuses next to the clamp. d3d12.dll unchanged (7a93f76c).
 * The APK carries one build: upstream vkd3d-proton 30b0eb9b (= the DroidDeck-Components nightly 3.1+90) with the mb_heap_clamp
 * patch (shader heap-index clamp + small shader-visible heap sets; RE Village on a 12 GB S10+: driver set pages 936 -> 167 MB at
 * the same fps). Without VKD3D_CONFIG=mb_heap_clamp it behaves as upstream 30b0eb9b; droiddeck-game-env adds that word under
 * 14 GB when the Proton's d3d12core.dll has it (472f8c880).
 *
 * Its two ARM64X DLLs (aarch64-windows d3d12core.dll + d3d12.dll; 32-bit games keep the Proton's) reach a listed game through
 * the component launch table, PER LAUNCH: prepareLaunchState writes rows of that game's own scope pointing at them for every
 * DroidDeck-Proton, while the Proton's '*' rows keep naming its stock vkd3d (Auto's or its own); the launch copies any row whose
 * sha differs into the Proton before the game starts, so the next other game gets the stock files back. Auto is untouched.
 * DD_MB_HEAP_CLAMP=0 in droiddeck-env: no rows (stock everywhere); =1: ours for every game of DroidDeck-Proton on any RAM (tests).
 * A vkd3d the player picks for THAT game wins (its launch note says so). A pick or a Restore for the whole Proton changes every
 * other game and leaves the listed games' rows alone (one Restore used to end the pins for good on a Mali-G925 tablet, so Elden
 * Ring and Lies of P ran the Proton's own vkd3d again); a 'declined' list an older build saved is not read any more.
 * Proton Experimental and every other Proton stay stock (their vkd3d moves with each weekly tag together with Wine).
 */
object HeapClampPin {
    const val RAM_MB = 14336L  // as server_pcache.c LAZY_LOAD_RAM_MB and droiddeck-game-env MB_HEAP_CLAMP_RAM_GB
    const val ENV_KEY = "DD_MB_HEAP_CLAMP"
    private const val COMP = "vkd3d"
    private const val DIR = "files/lib/wine/vkd3d-proton/aarch64-windows"

    data class Build(val key: String, val label: String, val files: Map<String, Pair<String, String>>)

    /** rel -> (asset path, sha256 of the DLL). */
    val BUILD = Build(
        key = "MaliBridge-vkd3d-30b0eb9-fp16",
        label = "VKD3D-Proton 30b0eb9, MaliBridge build (DD nightly 3.1+90 + heap clamp + descriptor shadow + 16-bit shaders)",
        files = mapOf(
            "$DIR/d3d12core.dll" to ("mbhc/30b0eb9/d3d12core.dll.zst" to "6bc8799edf7b0e2aa4a4008a1e1d2a80e1d3bbd3aa6da73ae01c727829146d7d"),
            "$DIR/d3d12.dll" to ("mbhc/30b0eb9/d3d12.dll.zst" to "7a93f76c69369450e66359988abf0e0f3b166bd5136fef105fd05a79005b697b"),
        ),
    )

    data class Inputs(val bridge: Boolean, val memTotalMb: Long, val envFile: String?)

    /** OFF = stock everywhere; LISTED = ours for the [GAMES] launches; ALL = ours for every game (DD_MB_HEAP_CLAMP=1). */
    enum class Mode { OFF, LISTED, ALL }

    /**
     * A listed game: [maxRamMb] = only on phones under that much RAM (null = any RAM), [word] = the VKD3D_CONFIG word
     * droiddeck-game-env adds for it (same table as its MB_VKD3D_GAMES; "" = none, the build alone), [why] = the reason shown
     * in the launch note.
     */
    data class Game(val name: String, val maxRamMb: Long?, val word: String, val why: String)

    const val SHADOW_ENV_KEY = "DD_MB_DESC_SHADOW"

    /** Steam app ids that get ours; the same table as droiddeck-game-env MB_VKD3D_GAMES. */
    val GAMES = mapOf(
        // a G720 tablet: 0 grows in 4 sessions (heapclamp1 11-23) + LB/B1/B2
        "1196590" to Game("Resident Evil Village", RAM_MB, "mb_heap_clamp", "memory saving on phones under 14 GB"),
        // mb_desc_shadow (ER-PIN-DESIGN-V2): ER writes ~46k descriptors a frame; the CPU shadow takes them off the main thread
        "1245620" to Game("Elden Ring", null, "mb_desc_shadow", "less CPU work for descriptors"),
        // no word: the build as upstream 30b0eb9. On Mali-G925, DX12 level loads hit a GPU fault on the Proton's own vkd3d
        // (two sessions) and loaded + played on ours; every earlier good DX12 session also ran a MaliBridge or nightly vkd3d
        "1627720" to Game("Lies of P", null, "", "DX12 level loads on the Mali bridge"),
        // no word: the build allows 16-bit shader ops when only the storage-buffer alignment rule fails (Mali reports 64); the Proton's
        // own vkd3d refuses its FSR compute shaders and Unreal exits on the failed command list (ledger 456, a G720 tablet 12-01)
        "1178830" to Game("Bright Memory: Infinite", null, "", "16-bit shaders (FSR) on Mali"),
    )

    @Volatile internal var build: Build = BUILD
    @Volatile internal var inputs: ((Context) -> Inputs)? = null
    @Volatile internal var openAsset: (Context, String) -> InputStream = { c, path -> c.assets.open(path) }

    private fun read(context: Context): Inputs = inputs?.invoke(context) ?: Inputs(
        com.droiddeck.launcher.core.DeviceSupport.vkBridge(context),
        com.droiddeck.launcher.gpu.VkBridgeComponent.memTotalMb(),
        runCatching { SessionService.envSwitchFile(context)?.takeIf { it.isFile }?.readText() }.getOrNull(),
    )

    /** The last [key]= line of droiddeck-env (default DD_MB_HEAP_CLAMP), or "". */
    internal fun switch(envFile: String?, key: String = ENV_KEY): String = envFile.orEmpty().lineSequence().map { it.trim() }
        .lastOrNull { it.startsWith("$key=") }?.substringAfter('=')?.trim()?.trim('"', '\'').orEmpty()

    /** The listed games whose own rule passes on this device: the bridge, the game's RAM limit, its word not switched off. */
    internal fun games(i: Inputs): Map<String, Game> {
        if (!i.bridge || switch(i.envFile) == "0") return emptyMap()
        val shadowOff = switch(i.envFile, SHADOW_ENV_KEY) == "0"
        return GAMES.filterValues { g ->
            (g.maxRamMb == null || i.memTotalMb in 1 until g.maxRamMb) && !(shadowOff && g.word == "mb_desc_shadow")
        }
    }

    fun games(context: Context): Map<String, Game> = games(read(context))

    /** (mode, why) for this device: the bridge, a listed game whose rule passes, unless droiddeck-env says 0 or 1. */
    internal fun mode(i: Inputs): Pair<Mode, String> {
        val s = switch(i.envFile)
        val listed = games(i)
        return when {
            !i.bridge -> Mode.OFF to "not the Mali bridge"
            s == "0" -> Mode.OFF to "$ENV_KEY=0 in droiddeck-env"
            s == "1" -> Mode.ALL to "$ENV_KEY=1 in droiddeck-env"
            listed.isNotEmpty() -> Mode.LISTED to "%.1f GB of RAM: %s".format(i.memTotalMb / 1024.0, listed.values.joinToString { it.name })
            else -> Mode.OFF to "no listed game for this phone (%.1f GB of RAM)".format(i.memTotalMb / 1024.0)
        }
    }

    fun mode(context: Context): Pair<Mode, String> = mode(read(context))

    /** Whether [p]'s listed launches get ours on this device: a DroidDeck-Proton that takes a vkd3d. Its own vkd3d pick or Restore
     *  does not count (only a game's own pick does, per game); [entry], [declined] and [autoOwns] are kept for the callers. */
    @Suppress("UNUSED_PARAMETER")
    internal fun applies(on: Boolean, p: ComponentsManager.Proton, entry: JSONObject?, declined: Set<String>, autoOwns: Boolean = false): Boolean =
        on && ComponentUpdates.follows(p) && ComponentsManager.supports(p, COMP)

    fun patched(rel: String, sha: String?): Boolean = sha != null && build.files[rel]?.second == sha

    fun patchedShas(): Set<String> = build.files.values.mapTo(HashSet()) { it.second }

    fun rels(): Set<String> = build.files.keys

    // state.json "mbhc": {"pinned": [proton ids ever given our DLLs], "declined": [proton ids the player restored], "last": {id: text}}
    private fun JSONObject.mbhc(): JSONObject = optJSONObject("mbhc") ?: JSONObject().also { put("mbhc", it) }
    private fun JSONArray?.set(): Set<String> = this?.let { a -> (0 until a.length()).map { a.optString(it) }.toSet() } ?: emptySet()

    fun declined(state: JSONObject): Set<String> = state.optJSONObject("mbhc")?.optJSONArray("declined").set()
    fun pinned(state: JSONObject): Set<String> = state.optJSONObject("mbhc")?.optJSONArray("pinned").set()

    fun markPinned(state: JSONObject, id: String) {
        val m = state.mbhc()
        m.put("pinned", JSONArray((m.optJSONArray("pinned").set() + id).sorted()))
    }

    fun decline(state: JSONObject, id: String) {
        val m = state.mbhc()
        m.put("declined", JSONArray((m.optJSONArray("declined").set() + id).sorted()))
    }

    /** The changes.log text when [id]'s state moved since the last publish (null = same as before). */
    fun transition(state: JSONObject, p: ComponentsManager.Proton, now: String): String? {
        val last = state.mbhc().optJSONObject("last") ?: JSONObject().also { state.mbhc().put("last", it) }
        if (last.optString(p.id) == now) return null
        val before = last.optString(p.id)
        last.put(p.id, now)
        return when {
            now.startsWith(Mode.LISTED.name) -> "components: ${build.label} for ${now.substringAfter(':', "").ifEmpty { GAMES.values.joinToString { it.name } }} " +
                "launches in ${p.name}; every other game keeps the Proton's or Auto's vkd3d; $ENV_KEY=0 in droiddeck-env turns it off"
            now == Mode.ALL.name -> "components: ${build.label} for every game in ${p.name} ($ENV_KEY=1 in droiddeck-env)"
            before.startsWith(Mode.LISTED.name) || before == Mode.ALL.name -> "components: VKD3D-Proton of ${p.name} stock for every game again ($now)"
            else -> null
        }
    }

    /** The launch note of [game]'s rows ('*' rows of DD_MB_HEAP_CLAMP=1 pass null). */
    fun note(game: String? = null): String {
        val g = game?.let { GAMES[it] }
        val why = if (g != null) "${g.name}: ${g.why}" else "$ENV_KEY=1 in droiddeck-env"
        val off = if (g?.word == "mb_desc_shadow") "$SHADOW_ENV_KEY=0 or $ENV_KEY=0" else "$ENV_KEY=0"
        return "#VKD3D: ${build.label} for this launch ($why; other games keep the Proton's or Auto's vkd3d; $off in droiddeck-env turns it off)"
    }

    /** The launch note of a listed [game] whose own vkd3d pick wins over ours. */
    fun ownPickNote(game: String): String {
        val name = GAMES[game]?.name ?: game
        return "#VKD3D: your own vkd3d pick for this game is used, not ${build.label} ($name gets ours by default; pick Default for this game to get it back)"
    }

    /** Our DLLs unpacked under [store]/<key>, sha read back each time; the folder is rewritten when a file is missing or wrong. */
    private const val PACKAGE_PREFIX = "MaliBridge-vkd3d-"

    /**
     * Our build as a Components package: written once into
     * the packages folder [dir], so a player can pick it for one game or for a Proton like any other VKD3D-Proton package. The
     * 64-bit DLLs only: a 32-bit game keeps the Proton's (as with the listed games' rows). Nobody gets it without a pick except
     * the [GAMES] rows, which are unchanged. Not written without the Mali bridge. The file name carries the build key, so a newer
     * APK's build replaces an older one's file. Null when not written.
     */
    fun ensurePackage(context: Context, dir: File): File? {
        if (!read(context).bridge) return null
        val out = File(dir, "${build.key}.wcp")
        val label = context.getString(R.string.mb_vkd3d_package)
        val mark = File(dir, ".${out.name}.label")  // the label it was written with: a new label or language writes it again
        if (out.isFile && out.length() > 0 && runCatching { mark.readText() }.getOrNull() == label) return out
        dir.listFiles()?.filter { it.isFile && it.name.startsWith(PACKAGE_PREFIX) && it.name.endsWith(".wcp") && it.name != out.name }
            ?.forEach { it.delete() }
        val profile = JSONObject().put("type", "VKD3D-Linux").put("versionName", label)
            .put("description", build.label).toString().toByteArray()
        val tmp = File(dir, ".${out.name}.tmp")
        TarArchiveOutputStream(ZstdOutputStream(tmp.outputStream().buffered())).use { tar ->
            fun put(path: String, body: ByteArray) {
                tar.putArchiveEntry(TarArchiveEntry(path).apply { size = body.size.toLong() }); tar.write(body); tar.closeArchiveEntry()
            }
            put("profile.json", profile)
            for ((rel, a) in build.files) {
                val body = ZstdInputStream(openAsset(context, a.first).buffered()).use { it.readBytes() }
                check(Hashes.sha256(body) == a.second) { "MaliBridge's vkd3d-proton in the APK does not match its sha256 ($rel)" }
                put(rel, body)
            }
        }
        if (!tmp.renameTo(out)) { out.delete(); if (!tmp.renameTo(out)) { tmp.delete(); return null } }
        mark.writeText(label)
        return out
    }

    fun unpack(context: Context, store: File): File {
        val dir = File(store, build.key)
        val complete = File(dir, ".complete")
        fun good() = build.files.all { (rel, a) -> File(dir, rel).let { it.isFile && Hashes.sha256(it) == a.second } }
        if (complete.isFile && good()) return dir
        dir.deleteRecursively()
        for ((rel, a) in build.files) {
            val out = File(dir, rel).apply { parentFile?.mkdirs() }
            ZstdInputStream(openAsset(context, a.first).buffered()).use { src -> out.outputStream().use { src.copyTo(it) } }
            out.setReadable(true, false)
        }
        check(good()) { "MaliBridge's vkd3d-proton in the APK does not match its sha256" }
        complete.writeText("1\n")
        return dir
    }
}
