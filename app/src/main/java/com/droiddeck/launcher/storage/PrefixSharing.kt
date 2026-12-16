package com.droiddeck.launcher.storage

import com.droiddeck.launcher.files.guestFiles
import java.io.File
import java.nio.file.Files
import java.nio.file.LinkOption

/**
 * What prefix sharing saves (the Storage page's line under its switch): droiddeck-pfxlinks writes droiddeck-pfxlinks.tsv beside
 * each prefix (path, sha256, size, kind, mode, mtime per linked file); a row counts while its file is a link into a guest store
 * (<home>/.local/share/droiddeck-pfxstore/<sha256>, targets written as guest paths) whose content file is there. The stores
 * themselves cost what their content files take, so saved = linked sizes - store sizes (never below 0).
 */
object PrefixSharing {
    const val MANIFEST = "droiddeck-pfxlinks.tsv"
    private const val STORE_DIR = "droiddeck-pfxstore"
    private val SHA = Regex("[0-9a-f]{64}")

    fun savedBytes(rootfs: File, compatRoots: List<File>): Long {
        var linked = 0L
        val stores = HashSet<File>()
        for (root in compatRoots.distinctBy { runCatching { it.canonicalPath }.getOrDefault(it.path) }) {
            for (compat in root.guestFiles().orEmpty()) {
                val manifest = File(compat, MANIFEST)
                if (!manifest.isFile) continue
                val rows = runCatching { manifest.readLines() }.getOrDefault(emptyList())
                for (line in rows) {
                    if (line.startsWith("#")) continue
                    val parts = line.split('\t')
                    if (parts.size < 6) continue
                    val size = parts[2].toLongOrNull() ?: continue
                    val store = storeOf(rootfs, File(compat, "pfx/" + parts[0]), parts[1]) ?: continue
                    stores.add(store)
                    linked += size
                }
            }
        }
        val storeBytes = stores.sumOf { s -> s.guestFiles().orEmpty().filter { SHA.matches(it.name) && it.isFile }.sumOf { it.length() } }
        return (linked - storeBytes).coerceAtLeast(0)
    }

    /** The host folder of the store [file] links into with content [sha], or null when it is not such a link. */
    private fun storeOf(rootfs: File, file: File, sha: String): File? = runCatching {
        val path = file.toPath()
        if (!Files.isSymbolicLink(path)) return null
        val target = Files.readSymbolicLink(path).toString()
        val guestDir = target.substringBeforeLast('/', "")
        if (target.substringAfterLast('/') != sha || !guestDir.endsWith("/$STORE_DIR") || !guestDir.startsWith("/")) return null
        val host = File(rootfs, guestDir.removePrefix("/"))
        host.takeIf { Files.isRegularFile(File(it, sha).toPath(), LinkOption.NOFOLLOW_LINKS) }
    }.getOrNull()
}
