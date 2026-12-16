package com.droiddeck.launcher.mblibrary

import com.droiddeck.launcher.session.ProtonDefault
import com.droiddeck.launcher.session.ProtonExtras
import android.util.Log
import org.json.JSONObject

/**
 * "Best settings in one tap": what the game page's Apply sets for one game from a shared result, and how Undo puts
 * each store back exactly. Kept apart from the stores (Store) so every rule is tested on the host.
 *
 * Applied per game, each undoable:
 *  - Proton: the per-game pick (ProtonDefault), as before;
 *  - Steam launch options: compare-and-set into localconfig.vdf after the player saw now/after (SteamLaunchOptions), as before;
 *  - MaliBridge mode: VKBRIDGE_MODE in the bridge's per-game file <bridge cache dir>/presets/<appid>.env (server_presets.c: read at
 *    each client hello, a file line beats the built-in preset per key, so the game's other preset lines stay). Only the mode line is
 *    added or replaced; Undo writes the file's old bytes back (or deletes a file Apply made);
 *  - translation layer: "dxvk X.Y[.Z]" -> the game's DXVK (ComponentsManager component profile), "WineD3D" -> PROTON_USE_WINED3D=1
 *    for the game (GameEnvironmentStore). A DXVK this device cannot run is never set (ledger 220: a DXVK needing Vulkan 1.3 on a
 *    Vulkan 1.1 bridge phone), nor one a known-games row for this game on this device replaces; the card says why.
 * Resolution and in-game settings stay shown for the player to set (no per-game store on this line).
 * What was set also goes to a small record in the guest (malibridge-settings.json), so droiddeck-game-env can print, at the game's
 * start, the line "MaliBridge settings for <game>: ..." from what that start really has.
 */
object MbOneTap {
    private const val TAG = "MbOneTap"
    const val MODE_KEY = "VKBRIDGE_MODE"
    const val WINED3D_KEY = "PROTON_USE_WINED3D"

    sealed class Layer {
        data class Dxvk(val version: String) : Layer() {
            val file: String get() = "dxvk-$version-linux.wcp"
        }
        object WineD3D : Layer()
    }

    private val DXVK = Regex("""\s*dxvk[\s_-]*v?(\d+\.\d+(?:\.\d+)?)\s*""", RegexOption.IGNORE_CASE)
    private val WINED3D = Regex("""\s*wine[\s_-]*d3d\s*""", RegexOption.IGNORE_CASE)

    /** A layer value from a result that the app can set, or null (a bare "dxvk", vkd3d, free text: shown only). */
    fun layerOf(value: String?): Layer? {
        val v = value ?: return null
        DXVK.matchEntire(v)?.let { return Layer.Dxvk(it.groupValues[1]) }
        return if (WINED3D.matches(v)) Layer.WineD3D else null
    }

    /** "safe" / "performance" (the bridge's names, server_mode.c; "perf" too), else null. */
    fun modeOf(value: String?): String? = when (value?.trim()?.lowercase()) {
        "safe" -> "safe"
        "performance", "perf" -> "performance"
        else -> null
    }

    private val SEP = Regex("""[\s_]+""")
    private fun protonKey(s: String) = s.trim().lowercase().replace(SEP, "-")

    /**
     * Whether an installed Proton is the one a result names. Results carry the tool's Steam name ("DroidDeck-Proton-11-11.10", the
     * compatibilitytool.vdf key and the version file's second word) while the folder can differ ("DroidDeck-Proton 11-11.10" on a
     * tablet, id "DroidDeck-Proton_11-11.10"): case, spaces and underscores are not a different Proton.
     */
    fun protonMatches(wanted: String, names: List<String>): Boolean {
        val w = protonKey(wanted)
        return w.isNotEmpty() && names.any { protonKey(it) == w }
    }

    /** Why a field from a result is not set on this device (shown on the card). */
    enum class Skip {
        NO_BRIDGE,           // mode: this device does not run games through the bridge
        KNOWN_GAME_MODE,     // mode: a known-games row for this game on this device sets the bridge preset itself
        PROTON_MISSING,      // Proton: the result's Proton is not installed here
        VULKAN_UNKNOWN,      // DXVK: the Vulkan this device offers is not known yet (written by the bridge at its first start)
        NEEDS_NEWER_VULKAN,  // DXVK: newer than this device's Vulkan can run (ledger 220)
        DXVK_MANAGED,        // DXVK: picked by DroidDeck on this device (hardware rule)
        PROTON_DXVK_SETTING, // DXVK: the player chose Proton's own DXVK for bridge sessions
        KNOWN_GAME_DXVK,     // DXVK: a known-games row for this game on this device sets another DXVK
        DOWNLOAD_FAILED,     // DXVK: the package is not here and could not be fetched
        WRITE_FAILED,        // any: its store could not be written (logged)
        LAUNCH_INVALID,      // launch options that cannot be put in a form Steam runs (shell characters, quotes, free text)
        LAUNCH_UNSAFE,       // launch options with a word a shared result may not set (Step.detail: which): not an allowed env name, a path, ~
    }

    /** What this device is, for the rules above. [dxvkCap]: the newest DXVK version this device can run, null = no limit. */
    data class Device(
        val bridge: Boolean,
        val vulkanKnown: Boolean,
        val dxvkCap: String?,
        val dxvkManaged: Boolean,
        val protonDxvk: Boolean,
        val knownGameDxvk: String? = null,
        val knownGameBridge: Boolean = false,
    )

    fun dxvkSkip(version: String, d: Device): Skip? = when {
        d.dxvkManaged -> Skip.DXVK_MANAGED
        d.knownGameDxvk != null && d.knownGameDxvk != version -> Skip.KNOWN_GAME_DXVK
        d.bridge && d.protonDxvk -> Skip.PROTON_DXVK_SETTING
        d.bridge && !d.vulkanKnown -> Skip.VULKAN_UNKNOWN
        d.dxvkCap != null && ProtonExtras.compareVersions(version, d.dxvkCap) > 0 -> Skip.NEEDS_NEWER_VULKAN
        else -> null
    }

    fun modeSkip(d: Device): Skip? = when {
        !d.bridge -> Skip.NO_BRIDGE
        d.knownGameBridge -> Skip.KNOWN_GAME_MODE
        else -> null
    }

    private val ENV_WORD = Regex("""[A-Za-z_][A-Za-z0-9_]*=\S*""")
    private val UNSAFE = Regex("""[;|&`<>()$\\"'\n]""")
    private const val COMMAND = "%command%"
    private const val LAUNCH_MAX = 200

    /*
     * SEC-063 #2 (security review 11-15): a shared result's launch options run on the player's phone after one tap, so only what games
     * use is set. The same rule as the site's (malibridge-catalog src/lib/launch-options.ts, LAUNCH_ENV and ARG; 11-15: keep them
     * identical): env words only of the graphics stack (DXVK_, VKD3D_, PROTON_, MESA_, RADV_, DRIRC_) with path-free values, and game
     * flags or plain words. Everything else is refused with the word shown on the card: LD_PRELOAD / LD_LIBRARY_PATH (load code), PATH,
     * HOME, WINEPREFIX, STEAM_* (another game's prefix or saves), WINEDLLOVERRIDES (native DLLs from the game folder), WINEDEBUG
     * (+all fills storage), VKBRIDGE_* (the bridge's settings come from its per-game preset file, never launch options), any "~" (sh
     * expands it in assignments) or "/" (absolute paths, "..").
     */
    private val LAUNCH_ENV = Regex("""(DXVK|VKD3D|PROTON|MESA|RADV|DRIRC)_[A-Z0-9_]{1,40}=[A-Za-z0-9_.,:=+-]{1,80}""")
    private val LAUNCH_ENV_NAME = Regex("""(DXVK|VKD3D|PROTON|MESA|RADV|DRIRC)_[A-Z0-9_]{1,40}""")
    private val LAUNCH_ARG = Regex("""-{1,2}[A-Za-z][\w.-]{0,40}|[a-z0-9][\w.-]{0,40}""")

    /** Launch options as Steam runs them correctly, and the game flags that had to move after %command%. */
    data class Launch(val options: String, val moved: List<String>)

    private class Parsed(val launch: Launch?, val refused: String?)

    private fun shown(word: String) = if (word.length > 48) word.take(47) + "\u2026" else word

    private fun parse(raw: String): Parsed {
        val text = raw.trim()
        if (text.isEmpty() || text.length > LAUNCH_MAX || UNSAFE.containsMatchIn(text)) return Parsed(null, null)
        val words = text.split(Regex("""\s+"""))
        if (words.count { it == COMMAND } > 1 || words.any { it.contains(COMMAND) && it != COMMAND }) return Parsed(null, null)
        val at = words.indexOf(COMMAND)
        val rest = words.filter { it != COMMAND }
        val env = rest.filter { ENV_WORD.matches(it) }
        val args = rest.filterNot { ENV_WORD.matches(it) }
        env.firstOrNull { !LAUNCH_ENV.matches(it) }?.let { w ->
            val name = w.substringBefore('=')
            return Parsed(null, if (LAUNCH_ENV_NAME.matches(name)) shown(w) else shown(name))
        }
        args.firstOrNull { !LAUNCH_ARG.matches(it) }?.let { w -> return Parsed(null, if ('~' in w || '/' in w) shown(w) else null) }
        // the game flags that stood before %command% (sh took them as its own options: "Illegal option -d", S10+ 11-15)
        val moved = if (at < 0) emptyList() else words.subList(0, at).filterNot { ENV_WORD.matches(it) }
        val out = when {
            env.isNotEmpty() -> env + COMMAND + args
            at >= 0 -> listOf(COMMAND) + args
            else -> args   // game arguments only ("-vulkan"): Steam passes them as they are
        }
        return Parsed(Launch(out.joinToString(" "), moved), null)
    }

    /**
     * Launch options put in the form Steam runs: Steam passes them through sh with %command% replaced, so every word before %command%
     * must be NAME=value. Results carry the common mistake of game flags before it ("-novid %command%": sh took -novid as its own
     * options, "Illegal option -d", and the game closed at once, S10+ 11-15) or env words without it ("DRIRC_CONFIGURATION=..." alone
     * is passed to the game as an argument): those are fixed, env words go before %command%, everything else after. Null when it
     * cannot be fixed safely (shell characters, quotes, free text: "X=0 %command% (also tried, same result)" in the collector's data)
     * or a word is not allowed ([launchRefusal]).
     */
    fun normalizeLaunch(raw: String): Launch? = parse(raw).launch

    /** The word of [raw] a shared result may not set (an env name, or the word with a path or "~"), for the card; null otherwise. */
    fun launchRefusal(raw: String): String? = parse(raw).refused

    fun launchValid(options: String): Boolean = normalizeLaunch(options)?.let { it.options == options.trim() } == true

    /** One field of the plan: [skip] null = Apply sets it. */
    data class Step(val kind: MbRecommend.Kind, val value: String, val skip: Skip? = null, val detail: String? = null)

    /**
     * The one-tap fields of [plan] for this device. [protonDir]: the folder of the installed Proton the result names (null: not
     * installed here); [launchable]: the game's Steam launch options can be set at all (a Steam game, not an added one). Launch
     * options that already read the same are not a step.
     */
    fun steps(plan: MbRecommend.Plan, d: Device, protonDir: String?, launchChange: MbRecommend.LaunchChange?, launchable: Boolean): List<Step> =
        plan.items.filter { it.oneTap }.mapNotNull { item ->
            when (item.kind) {
                MbRecommend.Kind.PROTON -> if (protonDir != null) Step(item.kind, protonDir) else Step(item.kind, item.value, Skip.PROTON_MISSING)
                MbRecommend.Kind.LAUNCH -> if (launchable && launchChange != null)
                    parse(launchChange.wanted).let { p ->
                        when {
                            p.launch != null -> Step(item.kind, launchChange.wanted)
                            p.refused != null -> Step(item.kind, launchChange.wanted, Skip.LAUNCH_UNSAFE, p.refused)
                            else -> Step(item.kind, launchChange.wanted, Skip.LAUNCH_INVALID)
                        }
                    } else null
                MbRecommend.Kind.MODE -> modeOf(item.value)?.let { Step(item.kind, it, modeSkip(d)) }
                MbRecommend.Kind.LAYER -> when (val l = layerOf(item.value)) {
                    is Layer.Dxvk -> Step(item.kind, item.value, dxvkSkip(l.version, d))
                    Layer.WineD3D -> Step(item.kind, item.value)
                    null -> null
                }
                else -> null
            }
        }

    /** The card's "Not set" lines: what the last Apply could not set (it includes the device's skips), else the device's skips. */
    fun notSetShown(steps: List<Step>, lastApplyNotSet: List<Step>): List<Step> =
        lastApplyNotSet.ifEmpty { steps.filter { it.skip != null } }

    /** Whether Apply has anything to set. */
    fun anything(steps: List<Step>): Boolean = steps.any { it.skip == null }

    /** The game's preset file with the mode line put in (other lines kept); a new file says who wrote it. */
    fun presetWithMode(old: String?, mode: String): String {
        if (old == null) return "# Set by MaliBridge (best settings from the MaliBridge tab). Edit or delete this file and MaliBridge leaves it to you.\n" +
            "$MODE_KEY=$mode\n"
        val kept = old.lines().let { if (it.lastOrNull() == "") it.dropLast(1) else it }
            .filterNot { it.substringBefore('=').trim() == MODE_KEY }
        return (kept + "$MODE_KEY=$mode").joinToString("\n") + "\n"
    }

    /** The game's own Proton pick as it was: none at all (it follows the default), or a pick (a null choice = "the default", picked). */
    data class ProtonWas(val present: Boolean, val choice: ProtonDefault.GameChoice?)

    /** A per-game environment value as it was: absent, or present (a null value = the variable is unset for the game). */
    data class EnvWas(val present: Boolean, val value: String?)

    /** The stores Apply writes, for one game. */
    interface Store {
        fun proton(): ProtonWas
        /** Sets the game's Proton to [dir] (the result's), or back to [previous] when [dir] is null (no pick before = the pick removed). */
        fun setProton(dir: String?, previous: ProtonWas?)
        /** Compare-and-set: true when the options were [expected] and are now [options]. */
        fun setLaunch(options: String, expected: String): Boolean
        fun preset(): String?
        /** null deletes the file. */
        fun setPreset(text: String?)
        fun dxvk(): String?
        fun setDxvk(file: String?)
        /** null when the package is here now, else why not. */
        fun fetchDxvk(file: String): String?
        fun env(key: String): EnvWas
        fun setEnv(key: String, was: EnvWas)
        fun record(): String?
        fun setRecord(json: String?)
    }

    /** What one Apply changed, so Undo puts back exactly that. */
    class Applied(
        val set: List<Step>,
        val protonBefore: ProtonWas?,
        val launch: MbRecommend.LaunchChange?,
        val presetBefore: String?,
        val dxvkBefore: String?,
        val envBefore: EnvWas?,
        val recordBefore: String?,
    ) {
        val any: Boolean get() = set.isNotEmpty()
        fun has(kind: MbRecommend.Kind) = set.any { it.kind == kind }
    }

    class Outcome(val applied: Applied, val skipped: List<Step>, val launchRefused: Boolean)

    /**
     * Sets every step without a skip. Every value it will change is read first and handed to [journal] before the first write
     * (the card keeps it on disk), so an app killed mid-Apply still has its Undo on the next start; Undo of a step that was not
     * reached puts back the value it still has. A launch-options write that is refused (changed meanwhile) is left out and said
     * ([Outcome.launchRefused]); a DXVK that cannot be fetched becomes a skip. [name], [from], [date]: for the record.
     */
    fun apply(steps: List<Step>, store: Store, launch: MbRecommend.LaunchChange?, name: String, from: String, date: String,
              journal: (Applied) -> Unit = {}): Outcome {
        val skipped = steps.filter { it.skip != null }.toMutableList()
        val todo = steps.filter { it.skip == null && (it.kind != MbRecommend.Kind.LAUNCH || launch != null) }.toMutableList()
        // Every value a step will change is read first; a step whose value cannot be read is not done (its Undo could not put it back).
        fun <T> before(kind: (Step) -> Boolean, read: () -> T): T? {
            val s = todo.firstOrNull(kind) ?: return null
            return try { read() } catch (e: Exception) {
                Log.w(TAG, "one tap: ${s.kind} not set (its current value could not be read)", e)
                todo.remove(s); skipped += s.copy(skip = Skip.WRITE_FAILED); null
            }
        }
        val protonBefore = before({ it.kind == MbRecommend.Kind.PROTON }) { store.proton() }
        val presetBefore = before({ it.kind == MbRecommend.Kind.MODE }) { store.preset() }
        val dxvkBefore = before({ it.kind == MbRecommend.Kind.LAYER && layerOf(it.value) is Layer.Dxvk }) { store.dxvk() }
        val envBefore = before({ it.kind == MbRecommend.Kind.LAYER && layerOf(it.value) == Layer.WineD3D }) { store.env(WINED3D_KEY) }
        val recordBefore = runCatching { store.record() }.getOrNull()
        if (todo.isNotEmpty()) runCatching { journal(Applied(todo, protonBefore, launch, presetBefore, dxvkBefore, envBefore, recordBefore)) }
            .onFailure { Log.w(TAG, "one tap: undo journal not written", it) }
        val set = mutableListOf<Step>()
        var launchDone: MbRecommend.LaunchChange? = null
        var refused = false
        for (s in todo) {
            try {
                when (s.kind) {
                    MbRecommend.Kind.PROTON -> { store.setProton(s.value, null); set += s }
                    MbRecommend.Kind.LAUNCH -> {
                        val c = launch!!
                        if (store.setLaunch(c.wanted, c.now)) { launchDone = c; set += s } else refused = true
                    }
                    MbRecommend.Kind.MODE -> { store.setPreset(presetWithMode(presetBefore, s.value)); set += s }
                    MbRecommend.Kind.LAYER -> when (val l = layerOf(s.value)) {
                        is Layer.Dxvk -> {
                            // a download that throws (offline: 'Download failed', S10+ 11-15) is a failed download, not a failed write
                            val why = try { store.fetchDxvk(l.file) } catch (e: Exception) { e.message ?: e.javaClass.simpleName }
                            if (why != null) {
                                Log.w(TAG, "one tap: DXVK ${l.version} not set ($why)")
                                skipped += s.copy(skip = Skip.DOWNLOAD_FAILED)
                            } else { store.setDxvk(l.file); set += s }
                        }
                        Layer.WineD3D -> { store.setEnv(WINED3D_KEY, EnvWas(true, "1")); set += s }
                        null -> {}
                    }
                    else -> {}
                }
            } catch (e: Exception) {
                // Not set: said on the card as not set, the rest goes on; nothing half-done is kept as applied.
                Log.w(TAG, "one tap: ${s.kind} ${s.value} not set", e)
                skipped += s.copy(skip = Skip.WRITE_FAILED)
            }
        }
        // The record only feeds the start's settings line: a failed write is logged, never in the way of what was set.
        if (set.isNotEmpty()) runCatching { store.setRecord(record(set, name, from, date)) }.onFailure { Log.w(TAG, "one tap: settings record not written", it) }
        return Outcome(Applied(set, protonBefore, launchDone, presetBefore, dxvkBefore, envBefore, recordBefore), skipped, refused)
    }

    /** The undo journal entry of one game (files/malibridge-library/onetap-undo.json), and back. */
    fun appliedJson(a: Applied): String {
        val o = JSONObject()
        o.put("steps", org.json.JSONArray().apply { a.set.forEach { put(JSONObject().put("kind", it.kind.name).put("value", it.value)) } })
        a.protonBefore?.let { p -> o.put("protonBefore", JSONObject().put("present", p.present).apply { p.choice?.let { put("valve", it.valve).put("dir", it.dir) } }) }
        a.launch?.let { o.put("launch", JSONObject().put("now", it.now).put("wanted", it.wanted)) }
        a.presetBefore?.let { o.put("presetBefore", it) }
        a.dxvkBefore?.let { o.put("dxvkBefore", it) }
        a.envBefore?.let { e -> o.put("envBefore", JSONObject().put("present", e.present).apply { e.value?.let { put("value", it) } }) }
        a.recordBefore?.let { o.put("recordBefore", it) }
        return o.toString()
    }

    fun appliedOf(json: String?): Applied? = json?.let { text ->
        runCatching {
            val o = JSONObject(text)
            val arr = o.getJSONArray("steps")
            val steps = (0 until arr.length()).map { i -> arr.getJSONObject(i).let { Step(MbRecommend.Kind.valueOf(it.getString("kind")), it.getString("value")) } }
            fun JSONObject.str(k: String) = if (has(k) && !isNull(k)) getString(k) else null
            val p = o.optJSONObject("protonBefore")?.let { ProtonWas(it.optBoolean("present"), it.str("dir")?.let { d -> ProtonDefault.GameChoice(it.optBoolean("valve"), d) }) }
            val l = o.optJSONObject("launch")?.let { MbRecommend.LaunchChange(it.getString("now"), it.getString("wanted")) }
            val e = o.optJSONObject("envBefore")?.let { EnvWas(it.optBoolean("present"), it.str("value")) }
            Applied(steps, p, l, o.str("presetBefore"), o.str("dxvkBefore"), e, o.str("recordBefore")).takeIf { it.any }
        }.onFailure { Log.w(TAG, "one tap: undo journal entry unreadable", it) }.getOrNull()
    }

    /** Puts back what [a] changed, in reverse order. */
    fun undo(a: Applied, store: Store): Boolean {
        var ok = true
        if (a.set.isNotEmpty()) runCatching { store.setRecord(a.recordBefore) }.onFailure { Log.w(TAG, "one tap: settings record not put back", it) }
        for (s in a.set.asReversed()) try { undoOne(a, s, store) } catch (e: Exception) {
            ok = false
            Log.w(TAG, "one tap: ${s.kind} not put back", e)
        }
        return ok
    }

    private fun undoOne(a: Applied, s: Step, store: Store) {
        when (s.kind) {
            MbRecommend.Kind.PROTON -> store.setProton(null, a.protonBefore)
            MbRecommend.Kind.LAUNCH -> a.launch?.let { store.setLaunch(it.now, it.wanted) }
            MbRecommend.Kind.MODE -> store.setPreset(a.presetBefore)
            MbRecommend.Kind.LAYER -> when (layerOf(s.value)) {
                is Layer.Dxvk -> store.setDxvk(a.dxvkBefore)
                Layer.WineD3D -> store.setEnv(WINED3D_KEY, a.envBefore ?: EnvWas(false, null))
                null -> {}
            }
            else -> {}
        }
    }

    /** The game's entry in the guest record: what Apply set, for droiddeck-game-env's settings line. No personal data. */
    fun record(set: List<Step>, name: String, from: String, date: String): String {
        val o = JSONObject().put("name", name).put("from", from).put("date", date)
        for (s in set) when (s.kind) {
            MbRecommend.Kind.PROTON -> o.put("proton", s.value)
            MbRecommend.Kind.LAUNCH -> o.put("launch", s.value)
            MbRecommend.Kind.MODE -> o.put("mode", s.value)
            MbRecommend.Kind.LAYER -> when (val l = layerOf(s.value)) {
                is Layer.Dxvk -> o.put("dxvk", l.version)
                Layer.WineD3D -> o.put("wined3d", true)
                null -> {}
            }
            else -> {}
        }
        return o.toString()
    }

    /** The whole guest file with [appId]'s entry replaced by [entry] (null removes it). A broken file starts over. */
    fun recordFile(old: String?, appId: String, entry: String?): String {
        val root = old?.let { runCatching { JSONObject(it) }.getOrNull() } ?: JSONObject().put("version", 1)
        val games = root.optJSONObject("games") ?: JSONObject().also { root.put("games", it) }
        if (entry == null) games.remove(appId) else games.put(appId, JSONObject(entry))
        root.put("version", 1)
        return root.toString(1) + "\n"
    }

    fun recordEmpty(file: String): Boolean =
        runCatching { JSONObject(file).optJSONObject("games")?.length() ?: 0 }.getOrDefault(0) == 0

    fun recordOf(file: String?, appId: String): String? =
        file?.let { runCatching { JSONObject(it).optJSONObject("games")?.optJSONObject(appId)?.toString() }.getOrNull() }

    /** One line of the card's "Next start uses": [notUsed] = launch options on a start without Steam. */
    data class Uses(val kind: MbRecommend.Kind, val value: String, val notUsed: Boolean = false)

    fun nextStart(a: Applied, withoutSteam: Boolean): List<Uses> =
        a.set.map { Uses(it.kind, it.value, notUsed = it.kind == MbRecommend.Kind.LAUNCH && withoutSteam) }

    /**
     * One "Start through Steam" for a game whose Start without Steam is on: asked on the card, taken once by the launch,
     * so the setting itself stays the player's.
     */
    object ThroughSteamOnce {
        /** A request the launch never reached (blocked, cancelled) does not change a later start. */
        const val VALID_MS = 120_000L
        private val wanted = HashMap<String, Long>()
        @Synchronized fun request(gameId: String, now: Long = System.currentTimeMillis()) { wanted[gameId] = now }
        @Synchronized fun take(gameId: String, now: Long = System.currentTimeMillis()): Boolean =
            wanted.remove(gameId)?.let { now - it in 0..VALID_MS } == true
        @Synchronized fun clear() = wanted.clear()
    }
}
