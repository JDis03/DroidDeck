package com.droiddeck.launcher.session

import com.droiddeck.launcher.session.GuestLeftovers.Proc
import org.junit.Assert.assertEquals
import org.junit.Test

/**
 * a player log 2026-11-09-09 (Steam session cancelled 1 s in): proot sets no PTRACE_O_EXITKILL, so the guest programs it
 * traced went on UNTRACED after the teardown killed it ('/usr/local/bin/droiddeck-steam-games: /usr/bin/env: bad interpreter',
 * session.log:144, after proot's SIGKILL; six of them were still there for the next session's start, events.jsonl of
 * 2026-11-09-10). Reproduced on the S10+ (start steam --url steam://rungameid/400, stop after 3 s): pipewire, wireplumber,
 * droiddeck-steam-compat and droiddeck-session alive after IDLE, parent 1, /proc/<pid>/exe = the proot pack's loader, TracerPid 0.
 * Their exe is the loader, not a rootfs file, so the rootfs rule never saw them.
 */
class GuestLeftoversTest {
    private val files = "/data/user/0/com.droiddeck.launcher.mali/files"
    private val rootfs = "$files/linuxfs"
    private val loader = "$files/addons/proot/172bb48b00150b4292ba171089abecdf7243c06edddd68bf42dddb8c5bb24e4e/libproot-loader.so"
    private val proot = "$files/addons/proot/172bb48b00150b4292ba171089abecdf7243c06edddd68bf42dddb8c5bb24e4e/libproot.so"
    private val me = 24335

    private fun pids(procs: List<Proc>) = GuestLeftovers.pick(procs, rootfs, loader, me).map { it.pid }.sorted()

    @Test fun guestProgramsLeftUntracedAfterProotEndedAreEnded() {
        val table = listOf(
            Proc(me, 600, "/system/bin/app_process64", "com.droiddeck.launcher.mali"),
            Proc(29191, 1, loader, "pipewire"),
            Proc(29194, 1, loader, "wireplumber"),
            Proc(29529, 1, loader, "python3"),
            Proc(29554, 1, loader, "bash"),
        )
        assertEquals(listOf(29191, 29194, 29529, 29554), pids(table))
    }

    @Test fun theChildrenOfAnUntracedProgramAreEndedToo() {
        // a player's 262xx were started after the teardown's snapshot: children of an untraced guest program
        val table = listOf(
            Proc(25969, 1, loader, "bash"),
            Proc(26236, 25969, loader, "python3"),
            Proc(26261, 26236, loader, "steam"),
        )
        assertEquals(listOf(25969, 26236, 26261), pids(table))
    }

    @Test fun aGuestProgramUnderALiveProotIsLeftAlone() {
        // another proot of the app (a library scan, GOG Comet) runs at the same time: its programs have a live proot above them
        val table = listOf(
            Proc(31000, me, proot, "libproot.so"),
            Proc(31010, 31000, loader, "bash"),
            Proc(31011, 31010, loader, "python3"),
        )
        assertEquals(emptyList<Int>(), pids(table))
    }

    @Test fun theAppsOwnHostProcessesAreLeftAlone() {
        val table = listOf(
            Proc(me, 600, "/system/bin/app_process64"),
            Proc(25816, 1, "/data/app/~~x==/com.droiddeck.launcher.mali-y==/lib/arm64/libvkbridge_server.so", "libvkbridge_ser"),
            Proc(25810, 1, "$files/pulseaudio/libpulseaudio.so", "libpulseaudio.s"),
            Proc(25900, 1, null, "unreadable"),
        )
        assertEquals(emptyList<Int>(), pids(table))
    }

    @Test fun aProgramRunStraightFromTheRootfsIsStillEnded() {
        // the rule before this fix (rootfs-fallback proot): unchanged
        val table = listOf(Proc(32000, 31999, "$rootfs/usr/bin/python3.12", "python3"))
        assertEquals(listOf(32000), pids(table))
    }

    @Test fun aLoopInTheParentTableEndsTheWalk() {
        val table = listOf(Proc(40001, 40002, loader), Proc(40002, 40001, loader))
        assertEquals(emptyList<Int>(), pids(table))
    }
}
