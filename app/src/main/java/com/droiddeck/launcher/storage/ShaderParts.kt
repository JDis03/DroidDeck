package com.droiddeck.launcher.storage

import com.droiddeck.launcher.files.guestFiles
import com.droiddeck.launcher.files.FileOps
import java.io.File

enum class ShaderPart { VIDEOS, RECORDINGS, FEX }

class ShaderSplit(
    val videos: Long = 0, val recordings: Long = 0, val recordingFiles: Int = 0, val fex: Long = 0, val other: Long = 0,
) {
    val total: Long get() = videos + recordings + fex + other
    operator fun plus(o: ShaderSplit) = ShaderSplit(
        videos + o.videos, recordings + o.recordings, recordingFiles + o.recordingFiles, fex + o.fex, other + o.other,
    )
    fun bytes(part: ShaderPart): Long = when (part) {
        ShaderPart.VIDEOS -> videos
        ShaderPart.RECORDINGS -> recordings
        ShaderPart.FEX -> fex
    }
}

/** The parts of one game's steamapps/shadercache/<appid> folder, and clearing each part on its own. */
object ShaderParts {
    const val VIDEO_FILE = "transcoded_video.foz"
    const val FEX_DIR = "fex-emu"
    private const val REC_PARENT = "fozpipelinesv6"
    private const val REC_PREFIX = "steamapprun_pipeline_cache"

    private fun isLink(f: File) = FileOps.isSymlink(f)

    /** Recording files that may go: every regular file of each pipeline-cache folder except its newest. Links are never listed. */
    internal fun recordings(dir: File): List<File> =
        File(dir, REC_PARENT).guestFiles().orEmpty()
            .filter { it.name.startsWith(REC_PREFIX) && it.isDirectory && !isLink(it) }
            .flatMap { d ->
                val files = d.guestFiles().orEmpty().filter { it.isFile && !isLink(it) }
                    .sortedWith(compareBy<File>({ it.lastModified() }, { it.name }))
                files.dropLast(1)
            }

    private fun video(dir: File): File? = File(dir, VIDEO_FILE).takeIf { it.isFile && !isLink(it) }

    private fun fex(dir: File): File? = File(dir, FEX_DIR).takeIf { it.isDirectory && !isLink(it) }

    fun split(dir: File): ShaderSplit {
        val total = StorageScan.measure(dir)
        val videos = video(dir)?.let { StorageScan.measure(it) } ?: 0
        val recs = recordings(dir)
        val recBytes = recs.sumOf { StorageScan.measure(it) }
        val fexBytes = fex(dir)?.let { StorageScan.measure(it) } ?: 0
        return ShaderSplit(videos, recBytes, recs.size, fexBytes, (total - videos - recBytes - fexBytes).coerceAtLeast(0))
    }

    /**
     * Only a game's own steamapps/shadercache/<appid> under a known library root, spelled that way and not itself a link,
     * so nothing outside it can be reached through the path.
     */
    fun allowed(dir: File, appId: Int, roots: Collection<File>): Boolean {
        if (isLink(dir) || !dir.isDirectory) return false
        if (roots.none { File(it, "steamapps/shadercache/$appId").path == dir.path }) return false
        return runCatching { dir.canonicalFile.name == appId.toString() }.getOrDefault(false)
    }

    fun clear(part: ShaderPart, dir: File, appId: Int, roots: Collection<File>): Boolean {
        if (!allowed(dir, appId, roots)) return false
        val targets = when (part) {
            ShaderPart.VIDEOS -> listOfNotNull(video(dir))
            ShaderPart.RECORDINGS -> recordings(dir)
            ShaderPart.FEX -> listOfNotNull(fex(dir))
        }
        return targets.map { FileOps.delete(it) }.all { it }
    }

    fun clearEnabled(sessionRunning: Boolean, busy: Boolean, bytes: Long): Boolean = !sessionRunning && !busy && bytes > 0

    /** MaliBridge's own pipeline cache for one game: files/vkbridge-pipelines/<...>-steam<appid>.vkpc and files with the same stem. */
    fun pipelineFiles(cacheDir: File, appId: Int): List<File> {
        val mine = Regex(".+-steam$appId\\..+")
        return cacheDir.guestFiles().orEmpty().filter { it.isFile && !isLink(it) && mine.matches(it.name) }
    }

    /** Deletes those files, only plain files directly inside [cacheDir] (a link or a folder is left alone). */
    fun clearPipeline(files: Collection<File>, cacheDir: File): Boolean {
        val dir = runCatching { cacheDir.canonicalFile }.getOrNull() ?: return false
        val ok = files.all { f ->
            f.isFile && !isLink(f) && runCatching { f.canonicalFile.parentFile == dir }.getOrDefault(false)
        }
        if (!ok) return false
        return files.map { it.delete() }.all { it }
    }
}
