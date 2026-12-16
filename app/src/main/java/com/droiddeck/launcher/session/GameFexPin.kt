package com.droiddeck.launcher.session

import android.content.Context
import com.droiddeck.launcher.core.Hashes
import java.io.File
import java.io.InputStream

/**
 * MaliBridge's FEX for listed games (11-29, ledger 564/568/569): Overwatch 2 (2357570) never leaves the splash, then crashes in
 * the Practice Range, on DroidDeck-Proton 11-11.10's own FEX. The APK carries three FEX packages (FEX-Emu, MIT licence in each package):
 *  - FEX-2611-76-mbow1cf (default, SUP1R5 11-29): FEX-2611-76-mbow1 + the CF-after-mid-block-fault fix (ledger 570; own DiskCache
 *    FormatVersion 0x4D45 + CodeCache format 3, so its code cache never mixes with mbow1's). The +76 base runs Overwatch's CPU work
 *    ~2-3x faster than the 2610-30 base on a G720 tablet (menu 22-31 vs 6-11 fps, gameplay ~50 vs ~30).
 *  - FEX-2611-76-mbow1: the +76 base with the TLS fix + PF/AF carry (player-confirmed on Overwatch, 11-29);
 *  - FEX-2610-30-shipN2c: the players' shipped FEX base 0e9347e06 + nightly flags + InSyscallCallback wrap + ARM64EC TLS fix +
 *    PF/AF carry (a G720 tablet: splash 4/4, Practice Range 3/3; slow CPU phase after each launch).
 * They reach a listed game through the component launch table as rows of that game's own scope, for every DroidDeck-Proton that is
 * not bionic; the '*' rows of those Protons name their original FEX, so every other game gets the stock FEX back by sha.
 * The player's own FEX pick for the game wins. droiddeck-env DD_MB_GAME_FEX=0: no rows (stock FEX for every game);
 * DD_MB_GAME_FEX=mbow1: the +76 build without the CF fix; DD_MB_GAME_FEX=shipN2c: the 2610-30-based build (A/B).
 */
object GameFexPin {
    const val ENV_KEY = "DD_MB_GAME_FEX"

    data class Build(val key: String, val asset: String, val sha: String)

    val SHIP = Build("FEX-2610-30-shipN2c", "mbfex/FEX-2610-30-shipN2c.wcp", "a807df503d54391c3244ae02ad4ff8673b49ac2f300175f612f7b37d99775816")
    val MBOW1CF = Build("FEX-2611-76-mbow1cf", "mbfex/FEX-2611-76-mbow1cf.wcp", "cf2e9464fc9fef91bab5524f61339668fb446d157fee18ad7ce4c745379b609a")
    val MBOW1 = Build("FEX-2611-76-mbow1", "mbfex/FEX-2611-76-mbow1.wcp", "61e2ed2b8619820822f68ba557b8ab0254d26b18f733e0f087753238bf4ae42e")

    /** Steam app id -> name. */
    val GAMES = mapOf("2357570" to "Overwatch 2")

    @Volatile internal var mbow1cf: Build = MBOW1CF
    @Volatile internal var ship: Build = SHIP
    @Volatile internal var mbow1: Build = MBOW1
    @Volatile internal var envFile: ((Context) -> String?)? = null
    @Volatile internal var openAsset: (Context, String) -> InputStream = { c, path -> c.assets.open(path) }

    /** The build for this device's droiddeck-env, null = off. */
    internal fun build(env: String?): Build? = when (HeapClampPin.switch(env, ENV_KEY).lowercase()) {
        "0", "off" -> null
        "mbow1" -> mbow1
        "shipn2c" -> ship
        else -> mbow1cf
    }

    fun build(context: Context): Build? = build(
        envFile?.invoke(context) ?: runCatching { SessionService.envSwitchFile(context)?.takeIf { it.isFile }?.readText() }.getOrNull()
    )

    /** Whether [p] gets the listed games' rows: a DroidDeck-Proton with a FEX of its own, not a bionic tool. */
    internal fun eligible(follows: Boolean, bionic: Boolean, supportsFex: Boolean): Boolean = follows && !bionic && supportsFex

    /** Where the build came from, for the launch's FEX log line: "default" or the droiddeck-env value ("DD_MB_GAME_FEX=mbow1"). */
    internal fun choice(env: String?): String = HeapClampPin.switch(env, ENV_KEY).let { if (it.isEmpty()) "default" else "$ENV_KEY=$it" }

    fun choice(context: Context): String = choice(
        envFile?.invoke(context) ?: runCatching { SessionService.envSwitchFile(context)?.takeIf { it.isFile }?.readText() }.getOrNull()
    )

    /** The note row of the launch table; steam-compatibility prints the build and the trailing "[choice: ...]" in its per-launch FEX line. */
    fun note(game: String, b: Build, choice: String = "default"): String =
        "#FEX: MaliBridge's FEX build ${b.key} for ${GAMES[game] ?: game} (other games keep the Proton's FEX; " +
            "$ENV_KEY=0 in droiddeck-env turns it off, $ENV_KEY=mbow1 or =shipN2c picks another build) [choice: $choice]"

    /** The package copied out of the APK into [dir] (sha read back; rewritten when missing or wrong). */
    fun materialize(context: Context, dir: File, b: Build): File {
        val out = File(dir.apply { mkdirs() }, "${b.key}.wcp")
        if (out.isFile && Hashes.sha256(out) == b.sha) return out
        val temp = File(dir, "${b.key}.wcp.new")
        openAsset(context, b.asset).use { src -> temp.outputStream().use { src.copyTo(it) } }
        check(Hashes.sha256(temp) == b.sha) { "MaliBridge's FEX ${b.key} in the APK does not match its sha256" }
        check(temp.renameTo(out)) { "Could not store MaliBridge's FEX ${b.key}" }
        return out
    }
}
