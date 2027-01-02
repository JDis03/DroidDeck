package com.droiddeck.launcher.runtime

import android.content.Context
import android.util.Log
import com.droiddeck.launcher.frontend.Library
import java.io.File
import java.io.InputStream

/**
 * Nexus: the ForeverPlus launcher for WoW Forever, built in like Battle.net: its own Library tab ("WoW Forever+") with an
 * Open button, one entry, its own prefix (compatdata/[APP_ID]) and its own game settings.
 *
 * The launcher is a closed, separate program: the public repository never carries its source or its exe. A build on the owner's
 * PC puts it in the APK (tools/build_local.sh copies private/foreverplus/ForeverPlus-Mali.exe, git-ignored, to
 * assets/foreverplus/); a build without it has no asset, no tab and no entry. Published APKs always carry it, by the owner's
 * decision, with docs/third-party/foreverplus/NOTICE (tools/nexus.sh publicar checks both).
 *
 * At session start the launcher and DXVK for Mali (arm64x/, which the launcher copies into the game) are copied into the
 * rootfs at [GUEST_DIR]. The launcher finds WoW Forever in /root/Storage/wow/World of Warcraft or Battle.net's prefix, and
 * installs the minimal client there when there is none.
 */
object ForeverPlusBundle {
    private const val TAG = "ForeverPlus"
    const val APP_ID = 2596113180L
    const val NAME = "WoW Forever+"
    internal const val EXE = "ForeverPlus-Mali.exe"
    internal const val ASSET = "foreverplus/$EXE"
    const val GUEST_DIR = "/usr/local/lib/droiddeck/foreverplus"
    const val GUEST_EXE = "$GUEST_DIR/$EXE"
    private const val DXVK_DIR = "usr/local/lib/droiddeck/dxvk-mali-arm64x"
    internal val DXVK_DLLS = listOf("d3d8.dll", "d3d9.dll", "d3d10core.dll", "d3d11.dll", "dxgi.dll")

    @Volatile private var bundledCache: Boolean? = null

    fun bundled(context: Context): Boolean = bundledCache ?: runCatching {
        context.assets.list("foreverplus")?.contains(EXE) == true
    }.getOrDefault(false).also { bundledCache = it }

    /** The Library entry, or null when this build carries no launcher. */
    fun entry(context: Context): Library.SteamGame? {
        if (!bundled(context)) return null
        return Library.SteamGame(
            appId = APP_ID.toInt(), name = NAME, art = icon(context), library = Library.FOREVERPLUS_LAUNCHER, gameId = APP_ID,
            source = Library.SOURCE_FOREVERPLUS,
        )
    }

    /**
     * The Proton build the launcher and WoW Forever run on (the owner's choice; Battle.net and other games keep theirs). Nexus
     * installs it on its own when this build carries the launcher ([protonToInstall]); droiddeck-proton-run uses it when it is
     * installed and otherwise keeps its own choice.
     */
    const val PROTON = "DroidDeck-Proton-11-19.12"

    /** The command that opens the launcher (session program and arguments). */
    fun args(): List<String> = listOf("--prefix", APP_ID.toString(), "--tool", PROTON, GUEST_EXE)

    /** Whether Nexus installs [PROTON] on its own; null = when this build carries the launcher. Tests of the Proton updates
     *  set false (a local build's assets carry the launcher). */
    @Volatile internal var installsProton: Boolean? = null

    fun installsProton(context: Context): Boolean = installsProton ?: bundled(context)

    /** [PROTON] when this build carries the launcher and no installed build ([installed]: tags) is it, else null. */
    internal fun protonToInstall(bundled: Boolean, installed: List<String>, versionKey: (String) -> List<Long>): String? =
        PROTON.takeIf { bundled && installed.none { versionKey(it) == versionKey(PROTON) } }

    /**
     * Copies the launcher from [open] into [root]'s [GUEST_DIR] when it differs, and DXVK for Mali from the rootfs into
     * arm64x/ next to it when a DLL is missing or differs. Returns the launcher, or null when [open] has none.
     */
    internal fun stage(root: File, open: (String) -> InputStream?): File? {
        val wanted = open(ASSET)?.use { it.readBytes() } ?: return null
        val dir = File(root, GUEST_DIR.removePrefix("/"))
        val exe = File(dir, EXE)
        if (!exe.isFile || !exe.readBytes().contentEquals(wanted)) {
            dir.mkdirs()
            write(exe) { it.write(wanted) }
            Log.i(TAG, "launcher staged at $GUEST_EXE")
        }
        for (name in DXVK_DLLS) {
            val from = File(root, "$DXVK_DIR/$name").takeIf { it.isFile } ?: continue
            val to = File(dir, "arm64x/$name")
            if (to.isFile && to.length() == from.length() && to.readBytes().contentEquals(from.readBytes())) continue
            to.parentFile?.mkdirs()
            write(to) { out -> from.inputStream().use { it.copyTo(out) } }
        }
        return exe
    }

    /** [stage] from the APK's assets; called while the session files are staged. */
    fun stage(context: Context, root: File) {
        if (!bundled(context)) return
        runCatching { stage(root) { name -> runCatching { context.assets.open(name) }.getOrNull() } }
            .onFailure { Log.w(TAG, "launcher not staged: ${it.message}") }
    }

    private fun write(target: File, body: (java.io.OutputStream) -> Unit) {
        val tmp = File(target.path + ".tmp")
        tmp.outputStream().use(body)
        check(tmp.renameTo(target)) { "could not move $tmp to $target" }
    }

    /** The launcher's own icon (from the exe in the APK), cached as a PNG. */
    fun icon(context: Context): File? {
        val out = File(context.filesDir, "foreverplus-art/icon.png")
        if (out.isFile) return out
        return runCatching {
            val exe = File(context.cacheDir, "foreverplus-icon.exe")
            context.assets.open(ASSET).use { input -> exe.outputStream().use { input.copyTo(it) } }
            val bitmap = com.droiddeck.launcher.files.PeIconExtractor.extract(exe).also { exe.delete() } ?: return null
            out.parentFile?.mkdirs()
            val tmp = File(out.path + ".tmp")
            tmp.outputStream().use { check(bitmap.compress(android.graphics.Bitmap.CompressFormat.PNG, 100, it)) }
            check(tmp.renameTo(out))
            out
        }.getOrNull()
    }
}
