package com.droiddeck.launcher.core

import android.util.Log
import java.io.File
import java.io.FileOutputStream
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.Executors

/** flush() only reaches the page cache, so a kernel panic or a hard reset loses the last seconds of a
 *  log, which is exactly the part that says what happened. These force the bytes to storage.
 *  fsync can take 10-100+ ms on slow flash, so callers never wait for it: syncAsync hands it to one
 *  background thread, and a sync already waiting for the same file covers a second request. */
object LogDurability {
    private const val TAG = "LogDurability"
    /** The start of a session is where hard resets and panics are caught. */
    const val EARLY_MS = 120_000L
    /** After that the clocks log is synced this often. */
    const val LATE_CLOCK_SYNC_MS = 10_000L

    private val STEP_PREFIXES = listOf(
        "runtime.", "proton.", "compositor.", "guest.", "steam.", "steamvr.", "session.", "package.",
        "desktop.", "service.", "frame.first",
    )

    /** Tests watch what was synced (called on the sync thread). */
    @Volatile internal var onSync: ((File) -> Unit)? = null
    /** The real fsync; a test swaps in a slow one. */
    @Volatile internal var syncer: (File) -> Unit = ::syncNow

    private val pending = ConcurrentHashMap.newKeySet<String>()
    private val executor = Executors.newSingleThreadExecutor { r -> Thread(r, "log-durability").apply { isDaemon = true } }

    /** A session's first 2 minutes, and its step/phase events afterwards; not focus/keyboard/hud chatter. */
    fun shouldSyncEvent(event: String, sessionAgeMs: Long): Boolean =
        sessionAgeMs < EARLY_MS || STEP_PREFIXES.any { event.startsWith(it) }

    /** The clocks log: every tick in the first 2 minutes, then every 10 s. */
    fun clockSyncDue(sinceStartMs: Long, sinceLastSyncMs: Long): Boolean =
        sinceStartMs < EARLY_MS || sinceLastSyncMs >= LATE_CLOCK_SYNC_MS

    /** Queue an fsync of f and return at once. */
    fun syncAsync(f: File) {
        if (!pending.add(f.path)) return
        try {
            executor.execute {
                pending.remove(f.path)
                try { syncer(f) } catch (e: Throwable) { Log.w(TAG, "could not sync ${f.name}: $e") }
                onSync?.invoke(f)
            }
        } catch (e: Exception) {
            pending.remove(f.path)
        }
    }

    /** Waits until everything queued so far has run (tests). */
    internal fun awaitIdle() { executor.submit {}.get() }

    private fun syncNow(f: File) {
        if (!f.isFile) return
        runCatching { FileOutputStream(f, true).use { it.fd.sync() } }
            .onFailure { Log.w(TAG, "could not sync ${f.name}: $it") }
    }

    /** One append, then fsync, on the caller's thread. */
    fun appendAndSync(f: File, text: String) {
        runCatching {
            FileOutputStream(f, true).use { it.write(text.toByteArray(Charsets.UTF_8)); it.flush(); it.fd.sync() }
        }.onFailure { Log.w(TAG, "could not append to ${f.name}: $it") }
        onSync?.invoke(f)
    }
}
