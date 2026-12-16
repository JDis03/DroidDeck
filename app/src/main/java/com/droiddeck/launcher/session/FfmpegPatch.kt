package com.droiddeck.launcher.session

import com.droiddeck.launcher.files.guestFiles
import android.content.Context
import android.util.Log
import org.json.JSONObject
import java.io.File

/**
 * Undo of droiddeck-game-env's mb_ffmpeg_patch (FIXES ledger 509): at a game start MaliBridge puts its FFmpeg n7.1.1 libs into a
 * proton-cachyos tool (the tool's own files are kept as <name>.mb-orig and a marker lists what was done). [restore] puts the tool's
 * own files back, removes the files that tool did not have, drops the marker, and writes the "off" file so the next game start does
 * not patch that tool again (installing the tool anew gives it a fresh folder). Same file formats as the launcher script.
 */
object FfmpegPatch {
    private const val TAG = "FfmpegPatch"
    const val MARKER = "files/lib/.malibridge-ffmpeg"
    const val OFF = "files/lib/.malibridge-ffmpeg-off"
    const val ORIG = ".mb-orig"
    const val STAMP = ".malibridge-ffmpeg"

    /** The libs the rootfs overlay ships in /usr/local/lib/mb-ffmpeg (SessionFiles extracts them). */
    val LIBS = listOf("libavcodec.so.61.19.101", "libavformat.so.61.7.100", "libavfilter.so.10.4.100", "libavutil.so.59.39.100",
        "libswresample.so.5.3.100")

    /** Tool folders under [toolsDir] that carry our marker. */
    fun patched(toolsDir: File): List<File> =
        toolsDir.guestFiles()?.filter { File(it, MARKER).isFile }?.sortedBy { it.name } ?: emptyList()

    /** Puts one tool's own files back; true when it had our marker and now has none. */
    fun restoreTool(tool: File): Boolean {
        val marker = File(tool, MARKER)
        val info = runCatching { JSONObject(marker.readText()) }.getOrNull() ?: return false
        val files = info.optJSONArray("files")
        for (i in 0 until (files?.length() ?: 0)) {
            val entry = files!!.getJSONObject(i)
            val target = File(tool, entry.getString("path"))
            val kept = File(target.path + ORIG)
            // "original": null = a lib that tool did not have; org.json's optString() gives the text "null" for a JSON null, so test isNull
            val original = if (entry.isNull("original")) "" else entry.optString("original")
            if (original.isNotEmpty() && kept.isFile) {
                if (!kept.renameTo(target)) Log.w(TAG, "${target.path}: the original did not come back")
            } else if (original.isEmpty()) {
                target.delete()  // a lib that tool did not have
            }
        }
        val links = info.optJSONArray("links")
        for (i in 0 until (links?.length() ?: 0)) File(tool, links!!.getString(i)).delete()
        File(tool, OFF).writeText("restored by the player; MaliBridge does not patch this tool again\n")
        return marker.delete()
    }

    /** Every prefix keeps a gst registry scanned with the libs it saw; drop it so the next start scans the restored ones. */
    fun dropRegistries(compatData: File) {
        for (prefix in compatData.guestFiles() ?: return) {
            val folder = File(prefix, "gstreamer-1.0")
            if (!File(folder, STAMP).exists()) continue
            folder.guestFiles()?.filter { it.name.startsWith("registry") && it.name.endsWith(".bin") }?.forEach { it.delete() }
            File(folder, STAMP).delete()
        }
    }

    /** The app's "Restore original Proton files": every tool under [toolsDir] (and the prefixes' registries); returns the tool count. */
    fun restoreAll(toolsDir: File, compatData: File): Int {
        val restored = patched(toolsDir).count { restoreTool(it) }
        if (restored > 0) dropRegistries(compatData)
        return restored
    }

    fun restoreAll(context: Context): Int {
        val root = File(com.droiddeck.launcher.runtime.LinuxRuntime.rootDir(context), "root/.local/share/Steam")
        return restoreAll(File(root, "compatibilitytools.d"), File(root, "steamapps/compatdata"))
    }
}
