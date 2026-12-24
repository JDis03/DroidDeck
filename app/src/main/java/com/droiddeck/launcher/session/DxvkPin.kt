package com.droiddeck.launcher.session

import android.content.Context
import com.droiddeck.launcher.core.Hashes
import com.github.luben.zstd.ZstdInputStream
import java.io.File
import java.io.InputStream

/**
 * MaliBridge's DXVK (DXVK 3.2 + the lazy STORAGE switch MB_DXVK_LAZY_UAV) for ALLOW-LISTED DirectX 10/11
 * games on DroidDeck-Proton with the Mali bridge. Same shape as HeapClampPin: per launch, rows of the listed game's own scope point
 * the Proton's aarch64 dxgi/d3d11/d3d10core at ours, the '*' rows keep naming the Proton's stock DXVK, so the next other game gets
 * the stock files back by sha. d3d9/d3d8 and the 32-bit DLLs stay the Proton's. Never written into a game folder.
 *
 * A game joins [GAMES] only after an in-game A/B on a tablet shows BOTH 'ours with MB_DXVK_LAZY_UAV=0 vs the Proton's own DXVK' =
 * no regression (ours is a newer DXVK than DroidDeck-Proton's 3.1.1) AND 'MB_DXVK_LAZY_UAV=1 vs 0' = a gain. droiddeck-game-env sets
 * MB_DXVK_LAZY_UAV=1 when the Proton's d3d11.dll carries the switch and the player has not set it.
 *
 * The player wins: ANY DXVK pick (for the Proton or for that game) means no rows of ours, and the launch note says so. Nothing is
 * remembered between launches (no 'declined' list: one Restore must never end the pin for good, ledger t153). Not where DroidDeck
 * chooses DXVK itself (a hardware rule, the PowerVR runtime, a bridge Vulkan cap: [Inputs.dxvkFree] false).
 * DD_MB_DXVK=0 in droiddeck-env: no rows anywhere; =1: ours for every game of DroidDeck-Proton (tests).
 */
object DxvkPin {
    const val ENV_KEY = "DD_MB_DXVK"
    const val SWITCH = "MB_DXVK_LAZY_UAV"
    private const val DIR = "files/lib/wine/dxvk/aarch64-windows"

    /** rel -> (asset path, sha256 of the DLL). */
    data class Build(val key: String, val label: String, val files: Map<String, Pair<String, String>>)

    val BUILD = Build(
        key = "MaliBridge-dxvk-3.2-f7895bd",
        label = "DXVK 3.2, MaliBridge build (its shader cache survives our updates: translator id mbt1-c4104de6539273e2)",
        files = mapOf(
            "$DIR/dxgi.dll" to ("mbdx/f7895bd/dxgi.dll.zst" to "1111dfb3152224921b852cc94859628ac87942a10484a2708f27b4314085fe84"),
            "$DIR/d3d11.dll" to ("mbdx/f7895bd/d3d11.dll.zst" to "bdf947e8b9e440218cf44c96e5076ad21b09d5db4678dd2033d84fcf48f46279"),
            "$DIR/d3d10core.dll" to ("mbdx/f7895bd/d3d10core.dll.zst" to "8bc1556d2e5f11914349bfd213fd26650d198db4d76d69e6eda0410e749261fa"),
        ),
    )

    /** [dxvkFree] = DroidDeck does not choose DXVK itself on this device (no hardware rule, no PowerVR runtime, no bridge Vulkan cap). */
    data class Inputs(val bridge: Boolean, val dxvkFree: Boolean, val envFile: String?)

    enum class Mode { OFF, LISTED, ALL }

    /** [seedPipelines]: pipelines in the state-cache seed MaliBridge ships for the game (droiddeck-game-env turns the cache on); 0 = none. */
    data class Game(val name: String, val why: String, val seedPipelines: Int = 0)

    /** Steam app ids that get ours (DX10/11 only; each needs both A/B results, see above). Empty until the first game passes. */
    val GAMES: Map<String, Game> = mapOf(
        "2357570" to Game("Overwatch", "its DXVK shader cache is kept across DroidDeck and MaliBridge updates (before: every DXVK change discarded it = minutes of shader translation at the next start)", seedPipelines = 1961),
    )

    @Volatile internal var build: Build = BUILD
    @Volatile internal var games: Map<String, Game> = GAMES
    @Volatile internal var inputs: ((Context) -> Inputs)? = null
    @Volatile internal var openAsset: (Context, String) -> InputStream = { c, path -> c.assets.open(path) }

    internal fun read(context: Context): Inputs = inputs?.invoke(context) ?: Inputs(
        com.droiddeck.launcher.core.DeviceSupport.vkBridge(context),
        runCatching { !ComponentsManager.hardwareDxvk(context) && !ComponentsManager.autoUpdatesLeaveDxvk(context) }.getOrDefault(false),
        runCatching { SessionService.envSwitchFile(context)?.takeIf { it.isFile }?.readText() }.getOrNull(),
    )

    /** (mode, why): the Mali bridge, a DXVK DroidDeck does not choose itself, a listed game or DD_MB_DXVK=1; DD_MB_DXVK=0 = off. */
    internal fun mode(i: Inputs): Pair<Mode, String> {
        val s = HeapClampPin.switch(i.envFile, ENV_KEY)
        return when {
            build.files.isEmpty() -> Mode.OFF to "no MaliBridge DXVK in this build"
            !i.bridge -> Mode.OFF to "not the Mali bridge"
            !i.dxvkFree -> Mode.OFF to "DXVK chosen by DroidDeck on this device"
            s == "0" -> Mode.OFF to "$ENV_KEY=0 in droiddeck-env"
            s == "1" -> Mode.ALL to "$ENV_KEY=1 in droiddeck-env"
            games.isNotEmpty() -> Mode.LISTED to games.values.joinToString { it.name }
            else -> Mode.OFF to "no listed game"
        }
    }

    fun mode(context: Context): Pair<Mode, String> = mode(read(context))

    fun patched(rel: String, sha: String?): Boolean = sha != null && build.files[rel]?.second == sha

    fun rels(): Set<String> = build.files.keys

    /** The launch note (a log line of the launch) of [game]'s rows; '*' rows of DD_MB_DXVK=1 pass null. */
    fun note(game: String? = null): String {
        val g = game?.let { games[it] }
        val why = if (g != null) "${g.name}: ${g.why}" else "$ENV_KEY=1 in droiddeck-env"
        val cache = if ((g?.seedPipelines ?: 0) > 0) "state cache on (seed of ${g!!.seedPipelines} pipelines shipped by MaliBridge, compiled in the " +
            "background; MB_DXVK_STATECACHE=0 for the game turns it off)" else "state cache off"
        return "#DXVK: ${build.label} for this launch ($why; $cache; lazy STORAGE off unless MB_DXVK_LAZY_UAV=1; dxgi, d3d11, d3d10core only; other games keep the Proton's DXVK; " +
            "$ENV_KEY=0 in droiddeck-env turns it off, $SWITCH=0 for the game keeps ours with the switch off)"
    }

    /** The launch note of a listed [game] whose player picked a DXVK (for the game or for the whole Proton). */
    /** A DXVK pick for the whole Proton: the listed game gets ours, every other game keeps the pick (12-02). */
    fun yieldNote(game: String): String {
        val name = games[game]?.name ?: game
        return "#DXVK: ${build.label} for $name; your DXVK pick for all games stays for every other game (pick a DXVK for $name itself to use yours there)"
    }

    fun ownPickNote(game: String, forProton: Boolean): String {
        val name = games[game]?.name ?: game
        val where = if (forProton) "for this Proton" else "for this game"
        return "#DXVK: your own DXVK pick $where is used, not ${build.label} ($name gets ours by default; pick Default to get it back)"
    }

    /** Our DLLs unpacked under [store]/<key>, sha read back each time; the folder is rewritten when a file is missing or wrong. */
    fun unpack(context: Context, store: File): File? {
        if (build.files.isEmpty()) return null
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
        check(good()) { "MaliBridge's DXVK in the APK does not match its sha256" }
        complete.writeText("1\n")
        return dir
    }
}
