package com.droiddeck.launcher.core

import android.os.SystemClock
import java.io.File
import java.util.Locale

/**
 * Every signal the app itself sends to one of its processes, noted before it is sent (LOG-DESIGN G5/G16; a player log: the app's own
 * SIGKILL to the bridge server after the guest died was logged as "killed by the system"). A child that dies of SIGKILL is
 * "killed by the system" only when no signal from the app to that pid is noted here. Android keeps no exit record for an app's
 * forked children (only for its own app processes), so this ledger is the only way to tell the two apart.
 * A bounded map (the newest [MAX] pids) and one events.jsonl line per signal; nothing on a frame path (teardown and stops only).
 */
object SignalLedger {
    data class Sent(val pid: Int, val signal: Int, val why: String, val atMs: Long)

    private const val MAX = 512
    private val sent = object : LinkedHashMap<Int, Sent>(64, 0.75f, false) {
        override fun removeEldestEntry(eldest: MutableMap.MutableEntry<Int, Sent>?): Boolean = size > MAX
    }

    /** Tests replace it: the real one writes events.jsonl. */
    @Volatile
    var event: (Sent) -> Unit = { s ->
        runCatching {
            com.droiddeck.launcher.session.SessionEvents.record(
                "proc.signal_sent", mapOf("pid" to s.pid, "sig" to s.signal, "why" to s.why),
            )
        }
    }

    fun note(pid: Int, signal: Int, why: String): Sent? {
        if (pid <= 0) return null
        val s = Sent(pid, signal, why, SystemClock.elapsedRealtime())
        synchronized(sent) { sent.remove(pid); sent[pid] = s }
        event(s)
        return s
    }

    fun kill(pid: Int, why: String) {
        note(pid, 9, why)
        android.os.Process.killProcess(pid)
    }

    fun signal(pid: Int, signal: Int, why: String) {
        note(pid, signal, why)
        android.os.Process.sendSignal(pid, signal)
    }

    fun sentTo(pid: Int): Sent? = synchronized(sent) { sent[pid] }

    fun clear() = synchronized(sent) { sent.clear() }

    /**
     * Why a child the app did not signal died of SIGKILL, from what the app can see (LOG-DESIGN G5): Android's own low-memory
     * killer would have ended the app with it, so an app that lived means the kernel's OOM killer, a vendor killer or Android's
     * phantom-process limit. [oomBefore]/[oomAfter]: /proc/vmstat oom_kill at the child's start and at its end (null: not
     * readable, kernels before 4.13); [processes]: the app's processes at that moment (Android's phantom limit is 32 by default).
     */
    fun classify(availableMb: Long?, lowAtEnd: Boolean, oomBefore: Long?, oomAfter: Long?, processes: Int?): String {
        val oom = if (oomBefore != null && oomAfter != null) oomAfter - oomBefore else null
        val facts = buildList {
            add(availableMb?.let { "$it MB available" } ?: "available memory not readable")
            add(when (oom) {
                null -> "the kernel's OOM count is not readable here"
                0L -> "the kernel's OOM killer did not run (oom_kill unchanged)"
                else -> "the kernel's OOM killer ran $oom time(s) meanwhile (oom_kill +$oom)"
            })
            processes?.let { add("$it processes of the app (Android's phantom-process limit is 32 unless turned off)") }
        }.joinToString("; ")
        val verdict = when {
            oom != null && oom > 0 -> "the kernel's OOM killer"
            lowAtEnd || (availableMb != null && availableMb < LOW_MB) ->
                "memory was low: the kernel's OOM killer or a vendor's memory killer (Android's own would have ended the app too)"
            else -> "not memory: Android's phantom-process limit or a vendor's background killer"
        }
        return String.format(Locale.US, "== not sent by the app; most likely %s (%s)\n", verdict, facts)
    }

    private const val LOW_MB = 600L

    fun oomKills(vmstat: File = File("/proc/vmstat")): Long? = runCatching {
        vmstat.useLines { lines -> lines.firstOrNull { it.startsWith("oom_kill ") }?.substringAfter(' ')?.trim()?.toLong() }
    }.getOrNull()

    fun processesOfUid(uid: Int = android.os.Process.myUid(), proc: File = File("/proc")): Int? {
        val dirs = proc.listFiles { f -> f.name.all(Char::isDigit) } ?: return null
        return dirs.count { d ->
            runCatching { File(d, "status").useLines { l -> l.firstOrNull { it.startsWith("Uid:") } } }.getOrNull()
                ?.split(Regex("\\s+"))?.getOrNull(1)?.toIntOrNull() == uid
        }
    }
}
