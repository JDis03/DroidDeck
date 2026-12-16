package com.droiddeck.launcher.core

import android.content.Context
import android.os.SystemClock
import android.provider.Settings
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/**
 * Which boot of the phone a session ran in (LOG-DESIGN G6, a player log: every log stopped within a second and the phone
 * came back 2 minutes later; that it had restarted was inferred, not shown). Written into the session folder at its
 * start (boot.txt); when the app finds that session abandoned, a different boot id (or boot count, or boot time) means
 * the phone restarted while it ran, and ended-without-teardown.txt says so with the last write and the new boot time.
 * Three reads at the session's start, nothing while it runs.
 */
object BootInfo {
    const val FILE = "boot.txt"

    data class Boot(val id: String?, val count: Int?, val bootedAtMs: Long)

    /** Tests replace this: the real one reads the phone's /proc and settings. */
    @Volatile
    var reader: (Context) -> Boot = ::readCurrent

    fun current(context: Context): Boot = reader(context)

    private fun readCurrent(context: Context): Boot {
        val id = runCatching { File(BOOT_ID).readText().trim().takeIf { it.isNotEmpty() } }
            .onSuccess { if (it != null) Readability.ok("boot id") else Readability.absent("boot id", "$BOOT_ID empty") }
            .onFailure { Readability.refused("boot id", "$BOOT_ID: ${Readability.why(it)}") }
            .getOrNull()
        val count = runCatching { Settings.Global.getInt(context.contentResolver, Settings.Global.BOOT_COUNT) }
            .onSuccess { Readability.ok("boot count") }
            .onFailure { Readability.absent("boot count", "Settings.Global.BOOT_COUNT: ${Readability.why(it)}") }
            .getOrNull()
        // The ROM's boot reason (sys.boot.reason, last_kmsg, pstore) is closed to apps.
        Readability.absent("boot reason", "sys.boot.reason and pstore are not readable by apps")
        return Boot(id, count, System.currentTimeMillis() - SystemClock.elapsedRealtime())
    }

    fun write(dir: File, boot: Boot) {
        runCatching {
            File(dir, FILE).writeText(
                "boot_id=${boot.id ?: ""}\nboot_count=${boot.count ?: ""}\nbooted_at_ms=${boot.bootedAtMs}\n"
            )
        }
    }

    fun read(dir: File): Boot? {
        val lines = runCatching { File(dir, FILE).readLines() }.getOrNull() ?: return null
        val map = lines.mapNotNull { l -> l.indexOf('=').takeIf { it > 0 }?.let { l.substring(0, it) to l.substring(it + 1).trim() } }.toMap()
        val at = map["booted_at_ms"]?.toLongOrNull() ?: return null
        // A collected folder is scrubbed in place, boot.txt with it ('boot_id=<redacted:guid>'): that is no id to compare, so the
        // boot count decides (a player log GTA V: "boot id changed" with boot count 69 -> 69 and the same boot time).
        val id = map["boot_id"]?.takeIf { it.isNotEmpty() && !it.startsWith("<redacted") }
        return Boot(id, map["boot_count"]?.toIntOrNull(), at)
    }

    /**
     * The sentence for an abandoned session's note, or null when the phone did not restart (or it cannot be told).
     * [lastWriteMs]: the newest write in the session folder, the closest the logs get to when it went down.
     * Boot ids decide when both are known; else the boot count; else a boot time that moved by more than a minute
     * (the wall clock can be set, so that is the weakest sign, and said as such).
     */
    fun restartSentence(then: Boot, now: Boot, lastWriteMs: Long?): String? {
        val restarted = when {
            then.id != null && now.id != null -> then.id != now.id
            then.count != null && now.count != null -> then.count != now.count
            else -> kotlin.math.abs(then.bootedAtMs - now.bootedAtMs) > 60_000
        }
        if (!restarted) return null
        val f = SimpleDateFormat("yyyy-MM-dd HH:mm:ss.S", Locale.US)
        val by = when {
            then.id != null && now.id != null -> "its boot id changed"
            then.count != null && now.count != null -> "its boot count changed"
            else -> "its boot time moved (no boot id or count to compare: the weakest sign)"
        }
        val count = if (then.count != null && now.count != null) " (boot count ${then.count} -> ${now.count})" else ""
        val last = lastWriteMs?.let { "last write to these logs ${f.format(Date(it))}, " } ?: ""
        val booted = "phone booted again at ${f.format(Date(now.bootedAtMs))}$count"
        // Booted long after the logs stopped: the phone restarted later, so the restart need not be what ended the session.
        if (lastWriteMs != null && now.bootedAtMs - lastWriteMs > LATE_BOOT_MS) {
            val minutes = (now.bootedAtMs - lastWriteMs) / 60_000
            return "The phone has restarted since this session ($by), but $minutes min after its logs stopped: " +
                "${last}$booted. The restart may not be what ended it.\n"
        }
        return "The phone restarted while this session ran: ${by}. ${last}$booted.\n"
    }

    /** For a session from this same boot: the phone stayed up, only the app's process ended. */
    const val SAME_BOOT = "Boot: still this session's boot (no restart), so the phone stayed up and only the app's process ended.\n"

    private const val LATE_BOOT_MS = 10L * 60 * 1000

    /** The newest write in [dir] (any file, any depth): when the session's logs stopped. */
    fun lastWrite(dir: File): Long? = dir.walkTopDown().filter { it.isFile && it.name != FILE }.maxOfOrNull { it.lastModified() }
        ?.takeIf { it > 0 }

    private const val BOOT_ID = "/proc/sys/kernel/random/boot_id"
}
