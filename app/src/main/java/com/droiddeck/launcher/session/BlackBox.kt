package com.droiddeck.launcher.session

import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/**
 * The bridge server's black box (LOG-DESIGN G6; server_report.c bb_*): vkbridge-blackbox.bin holds one 256-byte text record a
 * second in a ring of 256. The app turns its newest records into blackbox.txt when a session is collected or found abandoned
 * (a restart or a kill: the seconds before it). The .bin itself never leaves the phone (SessionLogShare leaves out *.bin).
 */
object BlackBox {
    const val RING = "vkbridge-blackbox.bin"
    const val TEXT = "blackbox.txt"
    private const val REC = 256
    private const val SHOWN = 60

    fun render(dir: File): File? {
        val ring = File(dir, RING)
        if (!ring.isFile || ring.length() == 0L) return null
        val data = runCatching { ring.readBytes() }.getOrNull() ?: return null
        val records = (0 until data.size / REC).mapNotNull { i ->
            val line = String(data, i * REC, REC, Charsets.UTF_8).trimEnd()
            val fields = line.split(' ', limit = 3)
            val wall = fields.getOrNull(0)?.toLongOrNull()
            val mono = fields.getOrNull(1)?.toLongOrNull()
            if (wall == null || mono == null) null else Triple(mono, wall, fields.getOrElse(2) { "" })
        }.sortedBy { it.first }.takeLast(SHOWN)
        if (records.isEmpty()) return null
        val f = SimpleDateFormat("HH:mm:ss.SSS", Locale.US)
        val text = StringBuilder()
        text.append("The bridge server's last ${records.size} second(s), newest last (from $RING, which stays on the phone).\n")
        text.append("Each line: time, MB available, the server's RSS MB, then per program: pid, name, pipelines compiled in that\n")
        text.append("second (c+), GPU waits over 2 s (w), devices lost (l), and a request running for a second or more.\n\n")
        for ((_, wall, rest) in records) text.append(f.format(Date(wall))).append(' ').append(rest).append('\n')
        val out = File(dir, TEXT)
        return runCatching { out.writeText(text.toString()); out }.getOrNull()
    }
}
