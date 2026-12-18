package com.droiddeck.launcher.runtime

import android.content.Context
import android.os.Environment
import android.util.Log
import java.io.File
import java.io.InputStream
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Nexus: the ForeverPlus launcher for WoW Forever, ready in the library like Battle.net.
 *
 * The launcher is private: the public repository never carries it. A local build puts it in the APK
 * (tools/build_local.sh copies private/foreverplus/ForeverPlus-Mali.exe, git-ignored, to assets/foreverplus/);
 * a build without it has no asset and this does nothing. Such an APK is for the owner's devices only.
 *
 * With all-files access, the launcher and DXVK for Mali (ARM64X, which the launcher copies into the game) are
 * copied to /sdcard/wow/WoW Forever+/ whenever the installed APK changes, and the folder is added once as a game
 * ("Add game"), so it shows in the library. A player who removes it keeps it removed. The launcher finds WoW Forever
 * in /root/Storage/wow/World of Warcraft or Battle.net's prefix, and installs the minimal client there when there is none.
 */
object ForeverPlusBundle {
    private const val TAG = "ForeverPlusBundle"
    internal const val EXE = "ForeverPlus-Mali.exe"
    internal const val ASSET = "foreverplus/$EXE"
    private const val DXVK_ASSETS = "linuxfs/usr/local/lib/droiddeck/dxvk-mali-arm64x"
    internal val DXVK_DLLS = listOf("d3d8.dll", "d3d9.dll", "d3d10core.dll", "d3d11.dll", "dxgi.dll")
    internal const val FOLDER = "wow/WoW Forever+"
    internal const val STAMP = ".nexus-bundle"
    private const val PREFS = "foreverplus-bundle"
    private const val KEY_ADDED = "added"

    private val running = AtomicBoolean(false)

    fun bundled(context: Context): Boolean =
        runCatching { context.assets.list("foreverplus")?.contains(EXE) == true }.getOrDefault(false)

    fun folder(): File = File(Environment.getExternalStorageDirectory(), FOLDER)

    /**
     * Copies the launcher (and the DXVK DLLs the APK carries) into [folder] when [stamp] differs from the one written
     * by the last copy or a file is missing. Returns the launcher, or null when [open] has no launcher.
     */
    internal fun stage(folder: File, stamp: String, open: (String) -> InputStream?): File? {
        val exe = File(folder, EXE)
        val stampFile = File(folder, STAMP)
        val dlls = DXVK_DLLS.map { File(folder, "arm64x/$it") }
        if (exe.isFile && runCatching { stampFile.readText() }.getOrNull() == stamp) return exe
        val launcher = open(ASSET) ?: return null
        folder.mkdirs()
        launcher.use { copy(it, exe) }
        DXVK_DLLS.forEachIndexed { i, name -> open("$DXVK_ASSETS/$name")?.use { copy(it, dlls[i]) } }
        stampFile.writeText(stamp)
        Log.i(TAG, "ForeverPlus launcher copied to $folder")
        return exe
    }

    private fun copy(input: InputStream, target: File) {
        target.parentFile?.mkdirs()
        val tmp = File(target.path + ".tmp")
        tmp.outputStream().use { input.copyTo(it) }
        check(tmp.renameTo(target)) { "could not move $tmp to $target" }
    }

    /** The installed APK's update time: a new install copies the launcher again. */
    private fun stamp(context: Context): String = runCatching {
        context.packageManager.getPackageInfo(context.packageName, 0).lastUpdateTime.toString()
    }.getOrDefault("0")

    fun added(context: Context): Boolean = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getBoolean(KEY_ADDED, false)

    fun setAdded(context: Context) {
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putBoolean(KEY_ADDED, true).apply()
    }

    /**
     * Copies the launcher when the APK carries it, and returns it when it still has to be added to the library (the
     * first time only). Runs on a background thread; null when there is nothing to add or another call is running.
     */
    fun prepare(context: Context): File? {
        if (!bundled(context) || !running.compareAndSet(false, true)) return null
        try {
            val app = context.applicationContext
            val exe = stage(folder(), stamp(app)) { name -> runCatching { app.assets.open(name) }.getOrNull() } ?: return null
            return exe.takeIf { !added(app) }
        } catch (e: Exception) {
            Log.w(TAG, "ForeverPlus launcher not copied: ${e.message}")
            return null
        } finally {
            running.set(false)
        }
    }
}
