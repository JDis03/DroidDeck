package com.droiddeck.launcher.files

import android.util.Log
import java.io.File
import java.io.IOException
import java.nio.file.DirectoryStream
import java.nio.file.FileVisitResult
import java.nio.file.Files
import java.nio.file.LinkOption
import java.nio.file.Path
import java.nio.file.SimpleFileVisitor
import java.nio.file.attribute.BasicFileAttributes
import java.util.concurrent.CancellationException

/**
 * Directory listings for guest trees (the Linux userland, Steam libraries, prefixes) that never pass a name through java.io.
 *
 * java.io.File.list() makes each name with JNI NewStringUTF. A name that is not valid Modified UTF-8, such as the empty junk
 * folders with binary names found in the guest's Steam root (bytes 9d 85 1d 07), aborts a debuggable build (CheckJNI:
 * "input is not valid Modified UTF-8"); a player build gets a String with '?' or a wrongly joined character in its place
 * (ART's NewStringUTF only validates as far as the terminating NUL), which names no file, so its size is lost and a delete
 * leaves it and its folder.
 *
 * java.nio reads names as bytes (libcore UnixNativeDispatcher.readdir returns a byte[]) and keeps them in its Path, so a
 * listing here reads every entry: a name a java.io File can carry comes back as a File, any other as the nio Path, whose
 * bytes still reach lstat, unlink and rmdir unchanged. nio decodes a malformed byte to U+FFFD, which tells the two apart.
 */
object GuestFiles {
    private const val TAG = "GuestFiles"
    private const val BLOCK = 4096L

    class Listing(val files: List<File>, val unnamed: List<Path>)

    /** Whether nio's decoding of a name is the name itself (no malformed byte became U+FFFD). */
    fun nameable(name: String): Boolean = '\uFFFD' !in name

    /** Every entry of [dir], or null when it cannot be read as a folder (as File.listFiles gives null). */
    fun list(dir: File): Listing? {
        val path = dir.toPathOrNull() ?: return null
        return list(dir, path)
    }

    private fun list(dir: File?, path: Path): Listing? {
        val files = ArrayList<File>()
        val unnamed = ArrayList<Path>()
        try {
            Files.newDirectoryStream(path).use { stream: DirectoryStream<Path> ->
                for (p in stream) {
                    val name = p.fileName?.toString() ?: continue
                    if (dir != null && nameable(name)) files.add(File(dir, name)) else unnamed.add(p)
                }
            }
        } catch (e: Exception) {
            return null
        }
        return Listing(files, unnamed)
    }

    private fun note(dir: File, unnamed: List<Path>) {
        if (unnamed.isNotEmpty()) runCatching { Log.w(TAG, "${unnamed.size} entries in $dir have names that are not text; left out of this listing") }
    }

    /** Like File.listFiles(): the entries a File can name, the others left out with one log line. */
    fun listFiles(dir: File, filter: ((File) -> Boolean)? = null): Array<File>? {
        val listing = list(dir) ?: return null
        note(dir, listing.unnamed)
        return (if (filter == null) listing.files else listing.files.filter(filter)).toTypedArray()
    }

    fun names(dir: File): Array<String>? = listFiles(dir)?.map { it.name }?.toTypedArray()

    /**
     * Like File.walkTopDown().maxDepth(maxDepth).onEnter(enter): [root] first, then each folder before its entries; a folder
     * (links followed, as File.isDirectory does) is entered only when [enter] says so. Entries no File can name, and so
     * everything below them, go to [onUnnamed] instead.
     */
    fun walk(root: File, maxDepth: Int = Int.MAX_VALUE, enter: (File) -> Boolean = { true }, onUnnamed: (Path) -> Unit = {}): Sequence<File> = sequence {
        if (!root.isDirectory) { yield(root); return@sequence }
        if (!enter(root)) return@sequence
        yield(root)
        yieldAll(walkBelow(root, 0, maxDepth, enter, onUnnamed))
    }

    private fun walkBelow(dir: File, depth: Int, maxDepth: Int, enter: (File) -> Boolean, onUnnamed: (Path) -> Unit): Sequence<File> = sequence {
        if (depth >= maxDepth) return@sequence
        val listing = list(dir) ?: return@sequence
        listing.unnamed.forEach(onUnnamed)
        note(dir, listing.unnamed)
        for (f in listing.files) {
            if (f.isDirectory) {
                if (!enter(f)) continue
                yield(f)
                yieldAll(walkBelow(f, depth + 1, maxDepth, enter, onUnnamed))
            } else yield(f)
        }
    }

    /** Deletes [path] and, for a real folder, everything in it, by the bytes of each name; links are removed, never followed. */
    fun deleteTree(path: Path, isCancelled: () -> Boolean = { false }): Boolean {
        var ok = true
        try {
            Files.walkFileTree(path, object : SimpleFileVisitor<Path>() {
                override fun visitFile(file: Path, attrs: BasicFileAttributes): FileVisitResult {
                    if (isCancelled()) throw CancellationException("Delete cancelled")
                    try { Files.delete(file) } catch (e: java.nio.file.NoSuchFileException) { } catch (e: IOException) { ok = false }
                    return FileVisitResult.CONTINUE
                }
                override fun visitFileFailed(file: Path, exc: IOException): FileVisitResult {
                    try { Files.delete(file) } catch (e: java.nio.file.NoSuchFileException) { } catch (e: IOException) { ok = false }
                    return FileVisitResult.CONTINUE
                }
                override fun postVisitDirectory(dir: Path, exc: IOException?): FileVisitResult {
                    if (isCancelled()) throw CancellationException("Delete cancelled")
                    try { Files.delete(dir) } catch (e: java.nio.file.NoSuchFileException) { } catch (e: IOException) { ok = false }
                    return FileVisitResult.CONTINUE
                }
            })
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            return false
        }
        return ok && !Files.exists(path, LinkOption.NOFOLLOW_LINKS)
    }

    /** Copies [src] (a file, link or folder, by the bytes of each name) to [dst], which must not exist; links are copied as links. */
    fun copyTree(src: Path, dst: Path): Boolean = try {
        Files.walkFileTree(src, object : SimpleFileVisitor<Path>() {
            override fun preVisitDirectory(dir: Path, attrs: BasicFileAttributes): FileVisitResult {
                Files.createDirectories(dst.resolve(src.relativize(dir)))
                return FileVisitResult.CONTINUE
            }
            override fun visitFile(file: Path, attrs: BasicFileAttributes): FileVisitResult {
                val to = dst.resolve(src.relativize(file))
                if (attrs.isSymbolicLink) Files.createSymbolicLink(to, Files.readSymbolicLink(file))
                else Files.copy(file, to, LinkOption.NOFOLLOW_LINKS)
                return FileVisitResult.CONTINUE
            }
        })
        true
    } catch (e: Exception) {
        runCatching { Log.w(TAG, "could not copy an entry whose name is not text", e) }
        false
    }

    /** The bytes of the regular files in [path] (links not followed), as FileOps.totalSize counts them. */
    fun treeBytes(path: Path): Long {
        var total = 0L
        runCatching {
            Files.walkFileTree(path, object : SimpleFileVisitor<Path>() {
                override fun visitFile(file: Path, attrs: BasicFileAttributes): FileVisitResult {
                    if (attrs.isRegularFile) total += attrs.size()
                    return FileVisitResult.CONTINUE
                }
                override fun visitFileFailed(file: Path, exc: IOException) = FileVisitResult.CONTINUE
            })
        }
        return total
    }

    /**
     * What [path] takes on disk, links not followed, for the Storage scan's entries no File can name. nio has no st_blocks, so a
     * file counts its size rounded up to 4 KiB and a folder its own size. [seen] is the scan's set of hard-linked inodes
     * (ino xor dev shl 40), so a file linked elsewhere counts once; [unnamed] collects each path whose own name is not text.
     */
    fun diskBytes(path: Path, seen: MutableSet<Long>, unnamed: MutableSet<Path>): Long {
        var total = 0L
        fun add(p: Path, attrs: BasicFileAttributes) {
            if (p.fileName?.toString()?.let(::nameable) == false) unnamed.add(p)
            if (attrs.isSymbolicLink || attrs.isOther) return
            if (attrs.isRegularFile) {
                val unix = runCatching { Files.readAttributes(p, "unix:nlink,ino,dev", LinkOption.NOFOLLOW_LINKS) }.getOrNull()
                val nlink = (unix?.get("nlink") as? Number)?.toInt() ?: 1
                if (nlink > 1) {
                    val ino = (unix?.get("ino") as? Number)?.toLong() ?: 0L
                    val dev = (unix?.get("dev") as? Number)?.toLong() ?: 0L
                    if (!seen.add(ino xor (dev shl 40))) return
                }
                total += (attrs.size() + BLOCK - 1) / BLOCK * BLOCK
            } else total += attrs.size()
        }
        runCatching {
            Files.walkFileTree(path, object : SimpleFileVisitor<Path>() {
                override fun preVisitDirectory(dir: Path, attrs: BasicFileAttributes): FileVisitResult {
                    add(dir, attrs)
                    return FileVisitResult.CONTINUE
                }
                override fun visitFile(file: Path, attrs: BasicFileAttributes): FileVisitResult {
                    add(file, attrs)
                    return FileVisitResult.CONTINUE
                }
                override fun visitFileFailed(file: Path, exc: IOException) = FileVisitResult.CONTINUE
            })
        }
        return total
    }

    private fun File.toPathOrNull(): Path? = try { toPath() } catch (e: Exception) { null }
}

fun File.guestFiles(): Array<File>? = GuestFiles.listFiles(this)
fun File.guestFiles(filter: (File) -> Boolean): Array<File>? = GuestFiles.listFiles(this, filter)
fun File.guestNames(): Array<String>? = GuestFiles.names(this)
fun File.guestWalk(maxDepth: Int = Int.MAX_VALUE, enter: (File) -> Boolean = { true }): Sequence<File> = GuestFiles.walk(this, maxDepth, enter)

/** Like File.deleteRecursively() (true when nothing is left, also when nothing was there), by the bytes of each name; a link is
 *  removed, never followed into. */
fun File.guestDeleteRecursively(): Boolean {
    val path = try { toPath() } catch (e: Exception) { return false }
    if (!Files.exists(path, LinkOption.NOFOLLOW_LINKS)) return true
    return GuestFiles.deleteTree(path)
}
