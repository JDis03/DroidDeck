package com.droiddeck.launcher.session

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

/** OUTLASTFIX B: the Easy Anti-Cheat notice follows the session's last launch and shows once per launch. */
class AntiCheatNoticeTest {
    @get:Rule val temporary = TemporaryFolder()

    private val cannot = "droiddeck-game-env: Easy Anti-Cheat cannot run on this ARM64 Proton; its launcher will show an error box"
    private fun header(app: String, exe: String) = "droiddeck-game-env: launch header: app $app Proton x | exe $exe | y"

    @Test
    fun theLastLaunchDecides() {
        assertTrue(AntiCheatNotice.lastLaunchCannotRun(sequenceOf("a", cannot, header("1304930", "start_protected_game.exe"), "b")))
        // an earlier EAC launch, then a game that started normally: nothing to say at the end
        assertFalse(AntiCheatNotice.lastLaunchCannotRun(sequenceOf(cannot, header("1304930", "start_protected_game.exe"),
            "droiddeck-game-env: started without Easy Anti-Cheat (offline only)", header("1245620", "eldenring.exe"))))
        assertTrue(AntiCheatNotice.lastLaunchCannotRun(sequenceOf(header("1245620", "eldenring.exe"), cannot, header("1304930", "start_protected_game.exe"))))
        assertFalse(AntiCheatNotice.lastLaunchCannotRun(sequenceOf(header("1245620", "eldenring.exe"))))
        assertFalse(AntiCheatNotice.lastLaunchCannotRun(emptySequence()))
    }

    @Test
    fun theMarkerShowsOncePerLaunch() {
        val dir = temporary.newFolder("session")
        assertNull(AntiCheatNotice.newLaunch(dir, 0L))
        assertNull(AntiCheatNotice.newLaunch(null, 0L))
        val marker = java.io.File(dir, AntiCheatNotice.MARKER)
        marker.writeText("1304930 1\n")
        marker.setLastModified(1_000_000L)
        assertEquals(1_000_000L, AntiCheatNotice.newLaunch(dir, 0L))
        assertNull(AntiCheatNotice.newLaunch(dir, 1_000_000L))
        marker.setLastModified(2_000_000L)
        assertEquals(2_000_000L, AntiCheatNotice.newLaunch(dir, 1_000_000L))
    }
    // OUTLASTFIX B2: The Outlast Trials (a G925 tablet, 11-19) starts its exe without EAC, then the game itself relaunches
    // start_protected_game.exe inside Wine; game-env never sees that, but the compositor logs the box's window title.
    private val waylandBox = listOf(
        "12:02:10.001  window    mapped \"Steam Big Picture Mode\" (gamescope)",
        "12:02:18.368  window    renamed \"Steam Big Picture Mode\" (gamescope) -> \"Easy Anti-Cheat Launch Error\" (gamescope)",
        "12:02:18.375  vulkan    \"Easy Anti-Cheat Launch Error\" (gamescope) changed its frame size: 1280x720 -> 260x114",
        "12:05:11.047  touch     \"Easy Anti-Cheat Launch Error\" (gamescope) gets touch",
        "12:05:11.102  window    renamed \"Easy Anti-Cheat Launch Error\" (gamescope) -> \"Steam Big Picture Mode\" (gamescope)",
    )
    private val waylandPlain = listOf(
        "12:02:10.001  window    mapped \"Steam Big Picture Mode\" (gamescope)",
        "12:02:18.368  window    renamed \"Steam Big Picture Mode\" (gamescope) -> \"ELDEN RING\" (gamescope)",
    )
    private val sessionNoLine = sequenceOf("droiddeck-game-env: started without Easy Anti-Cheat (offline only)", header("1304930", "TOTClient-Win64-Shipping.exe"))

    @Test
    fun theBoxTitleGivesTheEndHint() {
        assertTrue(AntiCheatNotice.endHintDue(sessionNoLine, waylandBox.asSequence()))
        assertFalse(AntiCheatNotice.endHintDue(sessionNoLine, waylandPlain.asSequence()))
        assertFalse(AntiCheatNotice.endHintDue(emptySequence(), emptySequence()))
        // game-env's own line stays a trigger
        assertTrue(AntiCheatNotice.endHintDue(sequenceOf(cannot, header("1304930", "start_protected_game.exe")), waylandPlain.asSequence()))
    }

    @Test
    fun theBoxTitleShowsTheNoticeOncePerBox() {
        val dir = temporary.newFolder("live")
        val log = java.io.File(dir, "wayland.log")
        val watch = AntiCheatNotice.Watch(dir, 0L)
        assertFalse(watch.poll(1_000L))
        log.writeText(waylandPlain.joinToString("\n", postfix = "\n"))
        assertFalse(watch.poll(3_000L))
        log.appendText(waylandBox.drop(1).joinToString("\n", postfix = "\n"))
        assertTrue(watch.poll(5_000L))
        assertFalse(watch.poll(7_000L))  // the same box: once
        // a second launch's box, later: shown again
        log.appendText("12:05:37.405  window    renamed \"Steam Big Picture Mode\" (gamescope) -> \"Easy Anti-Cheat Launch Error\" (gamescope)\n")
        assertTrue(watch.poll(60_000L))
        // half a line written so far: not read until its end arrives
        log.appendText("12:07:00.000  window    renamed \"Steam Big Picture Mode\" (gamescope) -> \"Easy Anti-Ch")
        assertFalse(watch.poll(120_000L))
        log.appendText("eat Launch Error\" (gamescope)\n")
        assertTrue(watch.poll(122_000L))
    }

    @Test
    fun gameEnvMarkerAndBoxTitleOfOneLaunchShowOnce() {
        val dir = temporary.newFolder("both")
        val watch = AntiCheatNotice.Watch(dir, 0L)
        val marker = java.io.File(dir, AntiCheatNotice.MARKER)
        marker.writeText("1304930 1\n")
        marker.setLastModified(10_000L)
        assertTrue(watch.poll(10_500L))
        java.io.File(dir, "wayland.log").writeText(waylandBox.joinToString("\n", postfix = "\n"))
        assertFalse(watch.poll(14_000L))  // the box of the same launch, seconds later: no second notice
    }
    @Test
    fun theEndHintOnlyWhenTheBoxWasTheLastGameWindow() {
        val opened = "12:00:01.000  window    opened \"Steam Big Picture Mode\" (gamescope) 1280x720 at 0,0 (no desktop position yet)"
        val back = "12:05:11.102  window    renamed \"Easy Anti-Cheat Launch Error\" (gamescope) -> \"Steam Big Picture Mode\" (gamescope)"
        val box = "12:02:18.368  window    renamed \"Steam Big Picture Mode\" (gamescope) -> \"Easy Anti-Cheat Launch Error\" (gamescope)"
        val game = "12:10:00.000  window    renamed \"Steam Big Picture Mode\" (gamescope) -> \"ELDEN RING\u2122\" (gamescope)"
        val gameBack = "12:40:00.000  window    renamed \"ELDEN RING\u2122\" (gamescope) -> \"Steam Big Picture Mode\" (gamescope)"
        // the box, then another game played: that game's end must not get the Easy Anti-Cheat text
        assertFalse(AntiCheatNotice.endHintDue(sessionNoLine, sequenceOf(opened, box, back, game, gameBack)))
        // the box last (closed back to Big Picture, or still open): hint
        assertTrue(AntiCheatNotice.endHintDue(sessionNoLine, sequenceOf(opened, box, back)))
        assertTrue(AntiCheatNotice.endHintDue(sessionNoLine, sequenceOf(opened, game, gameBack, box)))
        // Big Picture in another language, and gamescope's own title, are not games
        val zhOpened = "12:00:01.000  window    opened \"Steam \u5927\u5c4f\u5e55\u6a21\u5f0f\" (gamescope) 1280x720 at 0,0 (no desktop position yet)"
        val zhBox = "12:02:18.368  window    renamed \"Steam \u5927\u5c4f\u5e55\u6a21\u5f0f\" (gamescope) -> \"Easy Anti-Cheat Launch Error\" (gamescope)"
        val zhBack = "12:05:11.102  window    renamed \"Easy Anti-Cheat Launch Error\" (gamescope) -> \"Steam \u5927\u5c4f\u5e55\u6a21\u5f0f\" (gamescope)"
        val toGamescope = "12:06:00.000  window    renamed \"Steam \u5927\u5c4f\u5e55\u6a21\u5f0f\" (gamescope) -> \"gamescope\" (gamescope)"
        assertTrue(AntiCheatNotice.endHintDue(sessionNoLine, sequenceOf(zhOpened, zhBox, zhBack, toGamescope)))
    }
}

