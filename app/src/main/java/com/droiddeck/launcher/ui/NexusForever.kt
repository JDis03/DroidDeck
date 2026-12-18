package com.droiddeck.launcher.ui

import android.content.Context
import android.util.Log
import com.droiddeck.launcher.BuildConfig
import com.droiddeck.launcher.frontend.AddedGames
import com.droiddeck.launcher.frontend.Library
import com.droiddeck.launcher.runtime.LinuxRuntime
import com.droiddeck.launcher.session.SessionPrefs
import java.io.File

/**
 * Nexus: the Forever Plus launcher set up by itself, as Battle.net is. The launcher (ForeverPlus-Mali.exe with its
 * arm64x/ DXVK Mali DLLs) comes from a private repository, so this public source never holds it: a Nexus build made
 * with DROIDDECK_FOREVER_LAUNCHER_DIR (app/build.gradle) carries that folder under assets/forever-launcher, and the
 * app copies it into the runtime's /root/Launchers/ForeverPlus, adds the exe as a game and keeps it as the Forever
 * launcher, started without Steam (NexusGames.choose). A build without the folder keeps the hand-picked launcher.
 */
internal object NexusForever {
    private const val TAG = "NexusForever"
    const val ASSETS = "forever-launcher"
    const val EXE = "ForeverPlus-Mali.exe"
    private const val STAMP = ".nexus-bundle"
    private const val NAME = "Forever Plus"

    fun bundled(context: Context): Boolean =
        BuildConfig.FOREVER_BUNDLED && runCatching { context.assets.list(ASSETS)?.contains(EXE) == true }.getOrDefault(false)

    /** The guest sees it as /root/Launchers/ForeverPlus (AddedGames.guestPath maps the runtime root to "/"). */
    fun folder(context: Context): File = File(LinuxRuntime.rootDir(context), "root/Launchers/ForeverPlus")

    /** This APK's copy: an update of Nexus copies the launcher again, nothing else does. */
    private fun stamp(context: Context): String = runCatching {
        val info = context.packageManager.getPackageInfo(context.packageName, 0)
        "${info.lastUpdateTime}"
    }.getOrDefault("0")

    fun needsInstall(context: Context): Boolean {
        if (!bundled(context) || !LinuxRuntime.rootDir(context).isDirectory) return false
        val dir = folder(context)
        if (!File(dir, EXE).isFile) return true
        if (runCatching { File(dir, STAMP).readText() }.getOrNull() != stamp(context)) return true
        return NexusGames.saved(context).let { it == null || !File(it).exists() }
    }

    /**
     * Copies the bundled launcher (only when this APK's copy is not there yet), adds its exe as a game and, unless the
     * player picked another launcher by hand that is still there, keeps it as the Forever launcher. Runs off the main thread.
     */
    fun install(context: Context): AddedGames.Game? {
        val app = context.applicationContext
        if (!bundled(app) || !LinuxRuntime.rootDir(app).isDirectory) return null
        val dir = folder(app)
        val stamp = stamp(app)
        if (!File(dir, EXE).isFile || runCatching { File(dir, STAMP).readText() }.getOrNull() != stamp) {
            copyAssets(app, ASSETS, dir)
            File(dir, STAMP).writeText(stamp)
            Log.i(TAG, "copied the Forever Plus launcher to ${dir.path}")
        }
        val exe = File(dir, EXE)
        val game = when (val result = AddedGames.addExe(app, exe)) {
            is AddedGames.AddResult.Added -> result.game
            is AddedGames.AddResult.Existing -> result.game
            is AddedGames.AddResult.Switched -> result.game
            else -> { Log.w(TAG, "could not add ${exe.path}: $result"); return null }
        }
        if (SessionPrefs.addedGameName(app, game.folder.path).isEmpty()) SessionPrefs.setAddedGameName(app, game.folder.path, NAME)
        val saved = NexusGames.saved(app)
        if (saved == null || saved == game.folder.path || !File(saved).exists()) NexusGames.choose(app, Library.addedGame(app, game))
        return game
    }

    /** Copies assets/[path] into [target] file by file, each through a .part file; files already there are replaced. */
    private fun copyAssets(context: Context, path: String, target: File) {
        val names = context.assets.list(path).orEmpty()
        if (names.isEmpty()) {
            target.parentFile?.mkdirs()
            val part = File(target.path + ".part")
            context.assets.open(path).use { input -> part.outputStream().use { input.copyTo(it) } }
            if (!part.renameTo(target)) { target.delete(); check(part.renameTo(target)) { "could not write ${target.path}" } }
            return
        }
        target.mkdirs()
        for (name in names) copyAssets(context, "$path/$name", File(target, name))
    }
}
