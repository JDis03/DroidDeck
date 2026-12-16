package com.droiddeck.launcher.stores.gog

import android.util.Log
import org.json.JSONObject
import java.io.File

/**
 * The exe a GOG game itself names: the primary FileTask in goggame-<id>.info's playTasks (GOG Galaxy
 * starts exactly this). The old pick took the first exe found when no name matched the title, so
 * TimeShift started galaxy_timeshift_2.0.0.3.exe and closed with no frame (a player log).
 * Idea from reading how other GOG launchers start games; our own code.
 */
object GogPlayTask {
    private const val TAG = "GogPlayTask"

    /** Path relative to [folder] with '/' separators, or null when no readable primary task names an existing exe inside it. */
    @JvmStatic
    fun primaryExe(folder: File): String? {
        val root = runCatching { folder.canonicalFile }.getOrNull() ?: return null
        val infos = folder.listFiles { f -> f.isFile && f.name.startsWith("goggame-") && f.name.endsWith(".info") }
            ?.sortedBy { it.name } ?: return null
        for (info in infos) {
            val json = runCatching { JSONObject(info.readText()) }
                .onFailure { Log.w(TAG, "${info.name}: not readable JSON ($it)") }.getOrNull() ?: continue
            val tasks = json.optJSONArray("playTasks") ?: continue
            for (i in 0 until tasks.length()) {
                val task = tasks.optJSONObject(i) ?: continue
                if (!task.optBoolean("isPrimary") || task.optString("type", "FileTask") != "FileTask") continue
                val rel = task.optString("path").replace('\\', '/').trimStart('/')
                if (!rel.endsWith(".exe", ignoreCase = true)) continue
                val exe = runCatching { File(root, rel).canonicalFile }.getOrNull() ?: continue
                if (!exe.path.startsWith(root.path + File.separator)) {
                    Log.w(TAG, "${info.name}: primary task $rel points outside the game folder; ignored"); continue
                }
                if (!exe.isFile) {
                    Log.w(TAG, "${info.name}: primary task $rel is not installed; ignored"); continue
                }
                return exe.path.substring(root.path.length + 1).replace('\\', '/')
            }
        }
        return null
    }

    /** True when [storedExe] is what the old pick took as a last resort (its name doesn't match [title] the way the
     *  old GogDownloadManager.pickExe matched), so a primary play task may replace it; a title match is kept as it is. */
    @JvmStatic
    fun storedExeLooksGuessed(storedExe: String, title: String): Boolean {
        val key = title.lowercase().replace(Regex("[^a-z0-9]"), "")
        val n = storedExe.substringAfterLast('/').lowercase().removeSuffix(".exe").replace(Regex("[^a-z0-9]"), "")
        return !(n.isNotEmpty() && (n == key || key.startsWith(n) || n.startsWith(key)))
    }
}
