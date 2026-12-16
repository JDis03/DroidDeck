package com.droiddeck.launcher.core

import java.io.File
import java.io.FileOutputStream

/**
 * A log that keeps its start AND its end within a fixed size (LOG-DESIGN G9; LOG-REVIEW P6.1: the clocks log used to STOP at
 * 4 MB, so the temperature at the end of a long session, the heat question, was the part that was lost).
 * The first [headMax] bytes stay in [file]. After that the log goes on in `<name>-tail.<ext>`; when that reaches [tailMax]
 * it becomes `<name>-tail.1.<ext>` (replacing the older one) and a new tail starts. At most headMax + 2 x tailMax (+ the
 * marker lines) on disk, and the newest tailMax..2 x tailMax bytes always there. All three are top-level files of the
 * session folder, so the 2 s syncer, the scrub at rest and Send logs take them like any other log.
 * Writes are appended and flushed at once (page cache), as before; one lock, held only for the write.
 */
class CappedLog(val file: File, private val headMax: Long, private val tailMax: Long, private val header: String = "") {
    val tailFile: File = sibling(file, "-tail")
    val olderTailFile: File = sibling(file, "-tail.1")

    private var out: FileOutputStream? = null
    private var inTail = false
    private var bytes = 0L

    @Synchronized
    fun write(text: String) {
        val data = text.toByteArray(Charsets.UTF_8)
        try {
            val o = stream()
            o.write(data)
            o.flush()
            bytes += data.size
        } catch (e: Exception) {
            // a full or gone folder: the line is dropped, the next write tries again
            close()
        }
    }

    private fun stream(): FileOutputStream {
        out?.let { o ->
            if (!inTail && bytes >= headMax) {
                o.write("== this log goes on in ${tailFile.name} (the oldest part of it moves to ${olderTailFile.name})\n".toByteArray())
                o.close()
                inTail = true
                return openTail(rotate = false)
            }
            if (inTail && bytes >= tailMax) {
                o.close()
                return openTail(rotate = true)
            }
            return o
        }
        // first write, or after an error: pick up where the files are
        bytes = if (file.exists()) file.length() else 0L
        if (bytes < headMax) {
            inTail = false
            return FileOutputStream(file, true).also { out = it }
        }
        inTail = true
        return openTail(rotate = tailFile.length() >= tailMax)
    }

    private fun openTail(rotate: Boolean): FileOutputStream {
        if (rotate) {
            olderTailFile.delete()
            if (!tailFile.renameTo(olderTailFile)) tailFile.delete()
        }
        val fresh = !tailFile.exists() || tailFile.length() == 0L
        val o = FileOutputStream(tailFile, true)
        bytes = tailFile.length()
        if (fresh) {
            val start = "== continued from " + (if (olderTailFile.exists()) olderTailFile.name else file.name) +
                " (the start of the log is in ${file.name})\n" + header
            val b = start.toByteArray()
            o.write(b)
            bytes += b.size
        }
        out = o
        return o
    }

    @Synchronized
    fun close() {
        runCatching { out?.close() }
        out = null
    }

    /** Every file of this log, oldest part first. */
    fun files(): List<File> = listOf(file, olderTailFile, tailFile).filter { it.isFile }

    companion object {
        fun sibling(f: File, suffix: String): File {
            val name = f.name
            val dot = name.lastIndexOf('.')
            return File(f.parentFile, if (dot > 0) name.substring(0, dot) + suffix + name.substring(dot) else name + suffix)
        }
    }
}
