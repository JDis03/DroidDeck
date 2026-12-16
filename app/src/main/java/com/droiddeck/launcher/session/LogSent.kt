package com.droiddeck.launcher.session

import android.content.Context
import com.droiddeck.launcher.runtime.LinuxRuntime
import java.io.File
import org.json.JSONObject

/**
 * When the player last sent logs successfully (HTTP 201): logs/sent.json. What a Send logs adds from earlier sessions is
 * what came after it, so one Send carries every session the problem may sit in, and the next one does not repeat them.
 * A failed upload does not move it.
 */
object LogSent {
    private const val FILE = "sent.json"

    private fun file(context: Context) = File(LinuxRuntime.logDir(context), FILE)

    /** [packedAt]: when the zip that was accepted was made (its file time), so a session written after it still counts as new. */
    fun mark(context: Context, packedAt: Long, folder: String?) {
        runCatching {
            val f = file(context)
            val tmp = File(f.parentFile, ".$FILE.tmp")
            tmp.writeText(JSONObject().put("at", packedAt).put("folder", folder ?: "").toString() + "\n")
            if (!tmp.renameTo(f)) tmp.delete()
        }
    }

    fun at(context: Context): Long? = runCatching { JSONObject(file(context).readText()).getLong("at") }.getOrNull()?.takeIf { it > 0 }
}
