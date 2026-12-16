package com.droiddeck.launcher.core

import android.os.Build
import android.content.Context
import android.os.Process
import android.os.SystemClock
import android.util.Log
import java.io.BufferedWriter
import java.io.File
import java.io.FileOutputStream
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.util.concurrent.atomic.AtomicInteger

object SessionLogCapture {
    private const val TAG = "SessionLogCapture"

    private var pid = -1
    private var log: CappedLog? = null
    private var target: File? = null
    private var syncer: Thread? = null
    @Volatile private var startedAt = 0L
    private var generation = 0

    /**
     * The live logcat of this session (LOG-DESIGN G4, LOG-REVIEW P6.3): every process of the app's own UID, not only the
     * app's pid, so the bridge server's other liblog output (the GPU driver's own messages, debuggerd's lines for a server
     * crash) and any other child's come along. `--uid` with the app's own UID: an app is only handed its own UID's entries
     * anyway, and the filter keeps it so on a phone where the player granted READ_LOGS. The server's own lines (tag vkbridge)
     * are already in vkbridge-server.log, so they are silenced here. Buffers main, system and crash; never events.
     * Before Android 10 logcat may not know --uid: the old per-pid command ([command]). Both start at [sinceMillis] (wall
     * clock, ms; 0 = the newest line) so app.log keeps the driver loader lines from the start of the session (#2593).
     */
    internal fun logcatCommand(sdk: Int, uid: Int, pid: Int, sinceMillis: Long = 0L): String =
        if (sdk >= 29) "/system/bin/logcat -v threadtime -T ${since(sinceMillis)} -b main,system,crash --uid=$uid *:V vkbridge:S"
        else command(pid, sinceMillis)

    private fun since(sinceMillis: Long): String =
        if (sinceMillis > 0) "%d.%03d".format(java.util.Locale.US, sinceMillis / 1000, sinceMillis % 1000) else "1"

    @Synchronized
    fun start(target: File, sinceMillis: Long = 0L) {
        stop()
        try {
            val out = CappedLog(target, APP_LOG_HEAD, APP_LOG_TAIL)
            out.write("The app's own log for this session (logcat: the app's processes, the bridge server among them; the server's\n")
            out.write("own lines are in vkbridge-server.log). Lines the app wrote before the session folder existed are in logcat only.\n\n")
            log = out
            this.target = target
            startedAt = SystemClock.elapsedRealtime()
            pid = startLogcat(logcatCommand(Build.VERSION.SDK_INT, Process.myUid(), Process.myPid(), sinceMillis), target,
                fallback = Build.VERSION.SDK_INT >= 29, gen = generation, sinceMillis = sinceMillis)
            if (pid == -1) {
                out.write("logcat could not be started; this ROM may not hand an app its own entries.\n")
                Readability.refused("logcat", "logcat could not be started")
            } else Readability.ok("logcat")
            target.parentFile?.let { syncer = startSyncing(it) }
            Log.i(TAG, "app log -> $target (logcat pid $pid)")
        } catch (e: Exception) {
            Log.w(TAG, "could not start the app log", e)
        }
    }

    /** A line of the app's own into app.log (lines logged before the session folder existed reach logcat only). */
    fun note(text: String) {
        synchronized(this) { log?.write(text + "\n") }
    }

    /* A logcat that refuses the uid-wide command ends at once: within 3 s of the start it is started again the old way. */
    private fun startLogcat(command: String, target: File, fallback: Boolean, gen: Int, sinceMillis: Long): Int = HostProcess.start(
        command, null, target.parentFile,
        { status ->
            synchronized(this) {
                // only this start's logcat, not one a later stop() or start() ended
                if (fallback && gen == generation && SystemClock.elapsedRealtime() - startedAt < 3000) {
                    log?.write("logcat ended at once (status $status) with --uid; started again for this process only\n")
                    Readability.refused("logcat for all of the app's processes", "logcat --uid ended with status $status")
                    pid = startLogcat(command(Process.myPid(), sinceMillis), target, fallback = false, gen = gen, sinceMillis = sinceMillis)
                }
            }
        },
    ) { line ->
        synchronized(this) { log?.write(line + "\n") }
    }

    internal fun command(pid: Int, sinceMillis: Long): String =
        "/system/bin/logcat -v threadtime -T ${since(sinceMillis)} --pid=$pid"

    @Synchronized
    fun stopFor(dir: File) {
        val t = target ?: return
        if (t.parentFile?.absolutePath == dir.absolutePath) stop()
    }

    private fun startSyncing(dir: File): Thread = Thread({
        while (true) {
            try { Thread.sleep(2000) } catch (e: InterruptedException) { break }
            dir.listFiles()?.forEach { runCatching { FileOutputStream(it, true).use { s -> s.fd.sync() } } }
        }
    }, "session-log-sync").apply { isDaemon = true; start() }

    @Synchronized
    fun stop() {
        generation++
        syncer?.interrupt()
        syncer = null
        target = null
        if (pid != -1) {
            try {
                Process.killProcess(pid)
            } catch (e: Exception) {
                Log.w(TAG, "logcat would not stop", e)
            }
            pid = -1
        }
        log?.close()
        log = null
    }

    fun dumpCrashBuffer(target: File) = dump(
        target,
        "/system/bin/logcat -b crash -d -v threadtime -t 400",
        "Android's crash buffer, as this app may read it when the session ended: the crashes of the app's own\n" +
            "processes (the bridge server and the Linux side among them). Android hands an app only its own entries,\n" +
            "so another app's crash is never in here. A session killed by the system leaves its trace here or nowhere.\n\n",
        "(the crash buffer holds nothing of this app's: none of its processes crashed recently)\n",
        400L * 1024,
    )

    /**
     * After a session that ended without its teardown (LOG-DESIGN G4): what logd still holds of the app's processes, as
     * the app next starts. The dead process's last lines may never have reached app.log (the live logcat died with it);
     * logd keeps them until the phone restarts or the buffer wraps. The newest 5000 lines, at most [LOGCAT_AFTER_MAX].
     */
    fun dumpAfterDeath(target: File) = dump(
        target,
        if (Build.VERSION.SDK_INT >= 29) "/system/bin/logcat -d -v threadtime -b main,system,crash -t 5000 --uid=${Process.myUid()}"
        else "/system/bin/logcat -d -v threadtime -b main,system,crash -t 5000",
        "Android's log of this app's processes as it stood when the app next started, after this session ended\n" +
            "without its teardown. The lines from just before the end are here unless the phone restarted since.\n\n",
        "(logd holds nothing of this app's: the phone restarted, or the buffer has moved on)\n",
        LOGCAT_AFTER_MAX,
    )

    private fun dump(target: File, command: String, header: String, empty: String, max: Long) {
        try {
            val lines = StringBuilder()
            val done = java.util.concurrent.CountDownLatch(1)
            val pid = HostProcess.start(command, null, target.parentFile, { done.countDown() }) { line ->
                synchronized(lines) { if (lines.length < max) lines.append(line).append('\n') }
            }
            val finished = pid != -1 && done.await(10, java.util.concurrent.TimeUnit.SECONDS)
            val body = synchronized(lines) { lines.toString() }
            target.writeText(
                header + when {
                    body.isNotEmpty() -> body + if (body.length >= max) "[cut at ${max / 1024} KB]\n" else ""
                    pid == -1 -> "(logcat could not be started at all)\n"
                    !finished -> "(logcat did not finish within 10 s; nothing captured)\n"
                    else -> empty
                }
            )
        } catch (e: Exception) {
            Log.w(TAG, "could not write ${target.name}", e)
        }
    }

    private const val APP_LOG_HEAD = 2L shl 20
    private const val APP_LOG_TAIL = 3L shl 20
    private const val LOGCAT_AFTER_MAX = 4L shl 20
    internal const val LMKD_COMMAND = "logcat -d -b main,events -v threadtime -s lowmemorykiller:D killinfo:I" +
        " | grep -v -E 'pgskip|zoneinfo_parse|polling check|thrashing:' | tail -n 120"

    private fun lowMemoryKiller(context: Context?): String = when {
        context == null -> "(not captured)\n"
        !WirelessAdbFix.hasSavedPairing(context) -> "(not captured: pair DroidDeck with Wireless debugging in Settings > Diagnostics)\n"
        else -> runCatching { WirelessAdbFix.shell(context, LMKD_COMMAND) }
            .fold({ it.ifBlank { "(no lmkd lines in the log)\n" } }, { "(not captured: ${it.message})\n" })
    }

    fun dumpMemoryPressure(target: File, context: Context? = null) {
        var temporary: File? = null
        try {
            val staged = File.createTempFile(target.name, ".part", target.parentFile).also { temporary = it }
            val lines = StringBuilder()
            val done = java.util.concurrent.CountDownLatch(1)
            val outputDone = java.util.concurrent.CountDownLatch(1)
            val exitStatus = AtomicInteger(Int.MIN_VALUE)
            val pid = HostProcess.start(
                "/system/bin/logcat -b events -d -v threadtime -t 800", null, target.parentFile,
                { status -> exitStatus.set(status); done.countDown() },
                { line -> synchronized(lines) { lines.append(line).append('\n') } },
                null,
                outputDone::countDown,
            )
            val deadline = System.nanoTime() + java.util.concurrent.TimeUnit.SECONDS.toNanos(10)
            val finished = if (pid == -1) false else {
                val exitTime = deadline - System.nanoTime()
                exitTime > 0 && done.await(exitTime, java.util.concurrent.TimeUnit.NANOSECONDS) &&
                    (deadline - System.nanoTime()).let { it > 0 && outputDone.await(it, java.util.concurrent.TimeUnit.NANOSECONDS) }
            }
            val body = synchronized(lines) { lines.toString() }
            val status = exitStatus.get()
            val pressure = runCatching { File("/proc/pressure/memory").readText() }.getOrDefault("unavailable\n")
            val meminfo = runCatching { File("/proc/meminfo").readText() }.getOrDefault("unavailable\n")
            val gpu = runCatching { File("/sys/class/kgsl/kgsl/page_alloc").readText() }.getOrDefault("unavailable\n")
            staged.writeText(
                "Android memory events:\n" +
                    when {
                        pid == -1 -> "(logcat could not be started at all)\n"
                        status != Int.MIN_VALUE && status != 0 -> "(logcat failed with exit status $status; no Android memory events were captured)\n" +
                            if (body.isEmpty()) "" else "\nlogcat command output:\n$body"
                        !finished -> if (body.isEmpty()) "(logcat did not finish within 10 s; nothing captured)\n"
                        else body + "(logcat did not finish within 10 s; later events may be missing)\n"
                        body.isNotEmpty() -> body
                        else -> "(no readable events were returned)\n"
                    } +
                    "\n/proc/pressure/memory:\n$pressure\n/proc/meminfo:\n$meminfo\n/sys/class/kgsl/kgsl/page_alloc:\n$gpu" +
                    "\nAndroid's low memory killer (lmkd), read over Wireless debugging:\n${lowMemoryKiller(context)}"
            )
            Files.move(
                staged.toPath(), target.toPath(),
                StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE,
            )
        } catch (e: Exception) {
            temporary?.delete()
            Log.w(TAG, "could not dump memory pressure diagnostics", e)
        }
    }
}
