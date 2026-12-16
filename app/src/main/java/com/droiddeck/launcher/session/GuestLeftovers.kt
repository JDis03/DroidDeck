package com.droiddeck.launcher.session

/**
 * Which processes the session's teardown ends after proot itself is gone (SessionService.killGuestLeftovers).
 * Pure: the caller reads /proc; tests give it the table.
 *
 * proot sets no PTRACE_O_EXITKILL (proot event.c's ptrace options), so when the teardown kills it the programs it traced go on
 * UNTRACED: they see Android's file system ('/usr/bin/env: bad interpreter', a player log 2026-11-09-09) and stay until the next
 * session's start reaps them. Their /proc/<pid>/exe is proot's loader (the add-on pack's libproot-loader.so), not a rootfs file,
 * so the rootfs rule never matched them (S10+: pipewire, wireplumber, droiddeck-steam-compat, droiddeck-session after IDLE).
 */
object GuestLeftovers {
    /** One /proc entry: [exe] is the canonical /proc/<pid>/exe target, null when it cannot be read. */
    data class Proc(val pid: Int, val ppid: Int, val exe: String?, val name: String = "")

    private const val MAX_DEPTH = 64

    /**
     * A program run straight from the rootfs (the rootfs-fallback proot's loader lives there too), as before; and a guest program
     * (exe = [loader]) whose parents up to init are all guest programs: no live proot above it, so nothing traces it. A guest
     * program under a live proot (another of the app's proots: a library scan, GOG Comet) has proot's own binary above it and
     * is left alone.
     */
    fun pick(procs: List<Proc>, rootfs: String, loader: String?, me: Int): List<Proc> {
        val prefix = rootfs.trimEnd('/') + "/"
        val byPid = procs.associateBy { it.pid }
        fun guest(p: Proc) = p.exe != null && (p.exe.startsWith(prefix) || (loader != null && p.exe == loader))
        fun untraced(p: Proc): Boolean {
            var cur = p
            val seen = HashSet<Int>()
            while (seen.add(cur.pid) && seen.size <= MAX_DEPTH) {
                if (cur.pid == me || !guest(cur)) return false
                if (cur.ppid <= 1) return true
                cur = byPid[cur.ppid] ?: return false // its parent ended between the reads: the next pass sees it under init
            }
            return false
        }
        return procs.filter { p ->
            p.pid != me && p.exe != null && (p.exe.startsWith(prefix) || (loader != null && p.exe == loader && untraced(p)))
        }
    }
}
