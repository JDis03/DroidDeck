package com.droiddeck.launcher.session

import com.droiddeck.launcher.files.guestDeleteRecursively
import com.droiddeck.launcher.files.guestFiles
import org.apache.commons.compress.archivers.tar.TarArchiveInputStream
import org.apache.commons.compress.compressors.gzip.GzipCompressorInputStream
import org.apache.commons.compress.compressors.xz.XZCompressorInputStream
import java.io.BufferedInputStream
import java.io.File
import java.io.InputStream
import java.nio.file.Files
import java.security.DigestInputStream
import java.security.MessageDigest

/**
 * Import a Proton build from a file the player picked. The archive is
 * untrusted, so it is unpacked here entry by entry instead of by tar in the guest (which would replace a folder of the same
 * name and extract device nodes), straight from the picked file (no copy of a 300-600 MB archive first):
 *  - a tar compressed with gzip, xz or zstd, told by its first bytes; exactly one top folder;
 *  - no absolute name, no '..', nothing written through a link, links (symbolic and hard) only to places inside the build,
 *    also when several links are taken together (checked again on disk at the end); only files, folders and links;
 *  - owner exec bit kept, nothing else of the mode (no setuid, no world-writable files);
 *  - about 4 GB free before it starts, and it stops past [Limits.maxBytes] or [Limits.maxEntries];
 *  - the result must be an ARM64 Proton: toolmanifest.vdf and compatibilitytool.vdf (from windows) at its root, the
 *    manifest's command there and executable, files/bin/wine an AArch64 ELF (an x86-64 build and a Winlator package are
 *    named as such);
 *  - its folder must not exist, must not be a name the guest keeps for its own tools, and must not start with
 *    "DroidDeck-Proton": the guest treats those folders as MaliBridge builds under the pin, so a renamed folder could pose
 *    as the validated 11-11.10 and become the default for every game. Its Steam name must not be taken by another tool.
 * It is unpacked into a hidden folder of compatibilitytools.d and moved into place with one rename; a refusal leaves nothing.
 */
object ProtonImport {
    enum class Refusal {
        FORMAT, NOT_ONE_FOLDER, UNSAFE_PATH, UNSAFE_LINK, UNSUPPORTED_ENTRY, TOO_BIG, NO_SPACE,
        NOT_PROTON, WINLATOR, X86_64, NOT_ARM64, OWN_NAME, RESERVED_NAME, EXISTS, NAME_CLASH,
    }

    class Refused(val why: Refusal, val detail: String) : Exception("$why: $detail")

    data class Limits(
        val maxBytes: Long = 8L * 1024 * 1024 * 1024,
        val maxEntries: Int = 200_000,
        val needFree: Long = 4L * 1024 * 1024 * 1024,
    )

    data class Imported(val dir: String, val internalName: String?, val sha256: String, val bytes: Long)

    const val STAGING_PREFIX = ".droiddeck-import-"
    private const val OWN_PREFIX = "DroidDeck-Proton"
    /** Folders steam-compatibility keeps for its own tools (OWN_TOOLS, LEGACY_TOOL, FEX_TOOL). */
    private val RESERVED_DIRS = setOf("droiddeck-proton-arm64", "droiddeck-proton-11-arm64", "bannerlator-proton-arm64", "droiddeck-fex")
    /** Steam names of Valve's tools and the guest's own ones: an imported build must not take them. */
    private val RESERVED_NAMES = RESERVED_DIRS + setOf("proton_experimental", "proton-experimental-arm64", "proton_11", "proton_11-arm64")
    private const val EM_X86_64 = 62
    private const val EM_386 = 3
    private const val EM_AARCH64 = 183
    private const val MAX_NAME = 4096
    private const val MAX_HOPS = 40
    private val INTERNAL_NAME = Regex("\"compat_tools\"\\s*\\{\\s*\"([^\"]+)\"")
    private val COMMAND = Regex("\"commandline\"\\s+\"/?([^\" ]+)")
    private val FROM_WINDOWS = Regex("\"from_oslist\"\\s+\"[^\"]*windows", RegexOption.IGNORE_CASE)

    /** The Steam name of the tool in [dir] (compatibilitytool.vdf's key), or null. */
    internal fun internalName(dir: File): String? =
        runCatching { INTERNAL_NAME.find(File(dir, "compatibilitytool.vdf").readText())?.groupValues?.get(1) }.getOrNull()

    /** Unpacks the build in [input] into [tools] (compatibilitytools.d); [free] = bytes free there. Throws [Refused]. */
    fun import(input: InputStream, tools: File, free: Long, limits: Limits = Limits()): Imported {
        if (free < limits.needFree) throw Refused(Refusal.NO_SPACE, "$free bytes free, ${limits.needFree} needed")
        val toolsDir = tools.canonicalFile
        toolsDir.guestFiles()?.filter { it.name.startsWith(STAGING_PREFIX) }?.forEach { it.guestDeleteRecursively() }
        val staging = File(toolsDir, STAGING_PREFIX + System.nanoTime()).canonicalFile
        check(staging.mkdirs()) { "could not create $staging" }
        try {
            val digest = MessageDigest.getInstance("SHA-256")
            val raw = BufferedInputStream(DigestInputStream(input, digest), 1 shl 16)
            val unpacked = try {
                Unpacker(raw, staging, toolsDir, minOf(limits.maxBytes, free - (1L shl 30)), limits.maxEntries).unpack().also {
                    val rest = ByteArray(1 shl 16)
                    while (raw.read(rest) >= 0) Unit  // the rest of the file, for its sha256
                }
            } finally {
                runCatching { raw.close() }
            }
            val built = File(staging, unpacked.top)
            val internal = validate(built, toolsDir)
            val target = File(toolsDir, unpacked.top)
            if (target.exists()) throw Refused(Refusal.EXISTS, unpacked.top)
            if (!built.renameTo(target)) error("could not move ${unpacked.top} into place")
            return Imported(unpacked.top, internal, digest.digest().joinToString("") { "%02x".format(it) }, unpacked.bytes)
        } finally {
            staging.guestDeleteRecursively()
        }
    }

    private class Result(val top: String, val bytes: Long)

    private class Unpacker(val raw: BufferedInputStream, val staging: File, val toolsDir: File, val maxBytes: Long, val maxEntries: Int) {
        var top: String? = null
        var bytes = 0L
        var entries = 0
        val links = mutableListOf<File>()
        val linkPaths = HashSet<String>()
        val written = HashSet<String>()

        fun unpack(): Result {
            // not closed here: the caller reads the rest of the file for its sha256, then closes it
            val tar = TarArchiveInputStream(open(raw))
            kotlin.run {
                while (true) {
                    val e = try { tar.nextEntry } catch (x: java.io.IOException) {
                        if (top == null && entries == 0) throw Refused(Refusal.FORMAT, x.message ?: "not a tar")
                        throw x
                    } ?: break
                    if (++entries > maxEntries) throw Refused(Refusal.TOO_BIG, "more than $maxEntries entries")
                    val segs = segments(e.name) ?: continue
                    if (segs.size == 1 && !e.isDirectory) {
                        if (segs[0] == "profile.json") throw Refused(Refusal.WINLATOR, e.name)
                        throw Refused(Refusal.NOT_ONE_FOLDER, e.name)
                    }
                    val first = top
                    if (first == null) { checkName(segs[0]); top = segs[0] }
                    else if (segs[0] != first) throw Refused(Refusal.NOT_ONE_FOLDER, "${segs[0]} next to $first")
                    // nothing is written through a link the archive made
                    for (i in 1 until segs.size) if (segs.subList(0, i).joinToString("/") in linkPaths) throw Refused(Refusal.UNSAFE_PATH, e.name)
                    val rel = segs.joinToString("/")
                    val out = File(staging, rel)
                    val parent = out.parentFile!!
                    when {
                        e.isDirectory -> { inside(out); out.mkdirs() }
                        e.isSymbolicLink -> {
                            parent.mkdirs(); inside(parent)
                            val target = e.linkName
                            if (target.isEmpty() || target.startsWith("/") || target.contains('\u0000')) throw Refused(Refusal.UNSAFE_LINK, "${e.name} -> $target")
                            if (escapes(File(staging, segs[0]), parent, target)) throw Refused(Refusal.UNSAFE_LINK, "${e.name} -> $target")
                            if (out.exists() || Files.isSymbolicLink(out.toPath())) throw Refused(Refusal.UNSAFE_PATH, "${e.name} twice")
                            Files.createSymbolicLink(out.toPath(), File(target).toPath())
                            links.add(out); linkPaths.add(rel)
                        }
                        e.isLink -> {
                            val to = runCatching { segments(e.linkName) }.getOrNull()?.joinToString("/")
                            if (to == null || to !in written) throw Refused(Refusal.UNSAFE_LINK, "${e.name} => ${e.linkName}")
                            parent.mkdirs(); inside(parent)
                            val from = File(staging, to)
                            count(from.length())
                            from.copyTo(out, overwrite = false)
                            if (from.canExecute()) out.setExecutable(true, true)
                            written.add(rel)
                        }
                        e.isFile && !e.isSparse && !e.isCharacterDevice && !e.isBlockDevice && !e.isFIFO -> {
                            parent.mkdirs(); inside(parent)
                            if (Files.isSymbolicLink(out.toPath())) throw Refused(Refusal.UNSAFE_PATH, e.name)
                            val buffer = ByteArray(1 shl 16)
                            out.outputStream().use { o ->
                                while (true) {
                                    val n = tar.read(buffer)
                                    if (n < 0) break
                                    count(n.toLong())
                                    o.write(buffer, 0, n)
                                }
                            }
                            out.setExecutable(e.mode and 0b001_000_000 != 0, true)
                            out.setWritable(true, true)
                            written.add(rel)
                        }
                        else -> throw Refused(Refusal.UNSUPPORTED_ENTRY, e.name)
                    }
                }
            }
            val name = top ?: throw Refused(Refusal.NOT_PROTON, "empty archive")
            // links checked together, on disk: one may lead out through another made after it
            val root = File(staging, name)
            for (link in links) {
                val target = Files.readSymbolicLink(link.toPath()).toString()
                if (escapes(root, link.parentFile!!, target)) throw Refused(Refusal.UNSAFE_LINK, "${link.relativeTo(staging)} -> $target")
            }
            return Result(name, bytes)
        }

        fun count(n: Long) {
            bytes += n
            if (bytes > maxBytes) throw Refused(Refusal.TOO_BIG, "more than $maxBytes bytes")
        }

        fun inside(f: File) {
            val c = f.canonicalPath
            if (!c.startsWith(staging.path + File.separator)) throw Refused(Refusal.UNSAFE_PATH, f.path)
        }

        fun checkName(name: String) {
            if (name.startsWith(".")) throw Refused(Refusal.RESERVED_NAME, name)
            if (name.lowercase() in RESERVED_DIRS) throw Refused(Refusal.RESERVED_NAME, name)
            if (name.startsWith(OWN_PREFIX, ignoreCase = true)) throw Refused(Refusal.OWN_NAME, name)
            if (File(toolsDir, name).exists()) throw Refused(Refusal.EXISTS, name)
        }
    }

    /** The parts of an entry name ("./" and empty parts dropped), or null for the archive's own "./"; refuses unsafe names. */
    private fun segments(name: String): List<String>? {
        if (name.length > MAX_NAME || name.contains('\u0000') || name.contains('\\')) throw Refused(Refusal.UNSAFE_PATH, name.take(200))
        if (name.startsWith("/")) throw Refused(Refusal.UNSAFE_PATH, name)
        val parts = name.split('/').filter { it.isNotEmpty() && it != "." }
        if (parts.any { it == ".." }) throw Refused(Refusal.UNSAFE_PATH, name)
        return parts.ifEmpty { null }
    }

    /** Whether link [target], read in folder [from], leads outside [root]: followed part by part on disk, through the links
     *  that are there, so two links that each stay inside but lead out together are caught. A part that does not exist is
     *  taken as a plain folder (a dangling link pointing outside is refused too). */
    private fun escapes(root: File, from: File, target: String): Boolean {
        val base = root.path
        fun under(p: String) = p == base || p.startsWith(base + File.separator)
        val pending = ArrayDeque(target.split('/'))
        var current = from.path
        var hops = 0
        if (!under(current)) return true
        while (pending.isNotEmpty()) {
            val part = pending.removeFirst()
            when (part) {
                "", "." -> continue
                ".." -> {
                    current = File(current).parent ?: return true
                    if (!under(current)) return true
                }
                else -> {
                    val next = File(current, part)
                    if (Files.isSymbolicLink(next.toPath())) {
                        if (++hops > MAX_HOPS) return true
                        val t = Files.readSymbolicLink(next.toPath()).toString()
                        if (t.startsWith("/")) return true
                        t.split('/').asReversed().forEach { pending.addFirst(it) }
                    } else {
                        current = next.path
                        if (!under(current)) return true
                    }
                }
            }
        }
        return false
    }

    private fun open(raw: BufferedInputStream): InputStream {
        val head = ByteArray(6)
        raw.mark(16)
        var n = 0
        while (n < head.size) { val r = raw.read(head, n, head.size - n); if (r < 0) break; n += r }
        raw.reset()
        fun starts(vararg b: Int) = n >= b.size && b.indices.all { head[it] == b[it].toByte() }
        return when {
            starts(0x1F, 0x8B) -> GzipCompressorInputStream(raw)
            starts(0xFD, 0x37, 0x7A, 0x58, 0x5A, 0x00) -> XZCompressorInputStream(raw)
            starts(0x28, 0xB5, 0x2F, 0xFD) -> com.github.luben.zstd.ZstdInputStream(raw)
            else -> throw Refused(Refusal.FORMAT, head.take(maxOf(n, 0)).joinToString(" ") { "%02x".format(it) })
        }
    }

    /** The unpacked build must be an ARM64 Proton; returns its Steam name. */
    private fun validate(dir: File, toolsDir: File): String? {
        val manifest = File(dir, "toolmanifest.vdf")
        if (!manifest.isFile) {
            if (File(dir, "profile.json").isFile) throw Refused(Refusal.WINLATOR, dir.name)
            throw Refused(Refusal.NOT_PROTON, "no toolmanifest.vdf")
        }
        val command = COMMAND.find(manifest.readText())?.groupValues?.get(1) ?: throw Refused(Refusal.NOT_PROTON, "no commandline")
        val compat = File(dir, "compatibilitytool.vdf").takeIf { it.isFile }?.readText() ?: throw Refused(Refusal.NOT_PROTON, "no compatibilitytool.vdf")
        if (!FROM_WINDOWS.containsMatchIn(compat)) throw Refused(Refusal.NOT_PROTON, "not a Windows compatibility tool")
        val entry = File(dir, command)
        if (command.contains("..") || !entry.isFile || !entry.canExecute()) throw Refused(Refusal.NOT_PROTON, "$command missing or not executable")
        // the Proton list's own rule: a build without files/lib/wine or a proton script would get no row and no remove button
        if (!ComponentsManager.isProtonDir(dir)) throw Refused(Refusal.NOT_PROTON, "no files/lib/wine or proton script")
        val wine = listOf("files/bin/wine", "files/bin/wine64").map { File(dir, it) }.firstOrNull { it.isFile }
            ?: throw Refused(Refusal.NOT_PROTON, "no files/bin/wine")
        val head = ByteArray(20)
        val n = wine.inputStream().use { it.read(head) }
        if (n < 20 || head[0] != 0x7f.toByte() || head[1] != 'E'.code.toByte() || head[2] != 'L'.code.toByte() || head[3] != 'F'.code.toByte()) {
            throw Refused(Refusal.NOT_ARM64, "files/bin/wine is not an ELF")
        }
        val machine = (head[18].toInt() and 0xff) or ((head[19].toInt() and 0xff) shl 8)
        when (machine) {
            EM_AARCH64 -> Unit
            EM_X86_64, EM_386 -> throw Refused(Refusal.X86_64, "machine $machine")
            else -> throw Refused(Refusal.NOT_ARM64, "machine $machine")
        }
        val name = INTERNAL_NAME.find(compat)?.groupValues?.get(1)
        if (name != null) {
            if (name.lowercase() in RESERVED_NAMES || name.startsWith(OWN_PREFIX, ignoreCase = true)) throw Refused(Refusal.RESERVED_NAME, name)
            val taken = toolsDir.guestFiles()?.filter { it.isDirectory && !it.name.startsWith(".") }?.any { internalName(it) == name } ?: false
            if (taken) throw Refused(Refusal.NAME_CLASH, name)
        }
        return name
    }
}
