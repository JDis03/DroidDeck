package com.droiddeck.launcher.session

import org.junit.Assert.*
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

/* a player log (G610 2400x1080, Resolution (Steam) follow/3 = an 800x360 X screen): TF2's D3D9 fullscreen asked 640x480, Wine listed no
 * mode taller than the X screen and answered NtUserChangeDisplaySettings -2 (DISP_CHANGE_BADMODE), DXVK said 'Failed to create D3D
 * device'. The app learns the refused mode per game from that launch's logs and the next start of that game only gets enough lines. */
class DisplayModeFloorTest {
    @get:Rule val tmp = TemporaryFolder()

    private val panel = 2400 to 1080
    private val explorerLines = listOf(
        "57492.949:00e0:00e4:err:system:NtUserChangeDisplaySettings Changing L\"\\\\\\\\.\\\\DISPLAY1\" display settings returned -2.",
        "57492.949:00e0:00e4:err:explorer:initialize_display_settings Failed to initialize registry display settings for L\"\\\\\\\\.\\\\DISPLAY1\".",
    )
    private val gameLine = "57498.511:0134:0138:err:system:NtUserChangeDisplaySettings Changing L\"\\\\\\\\.\\\\DISPLAY1\" display settings returned -2."

    private fun session(): File = tmp.newFolder()
    private fun gameFolder(dir: File, app: String): File = File(dir, "games/20261117-105504-fsz_8498-$app").apply { mkdirs() }

    private fun zeewLike(dir: File, app: String = "440", withGame: Boolean = true, dxvkMode: String? = "640x480") {
        val g = gameFolder(dir, app)
        File(g, "steam-$app.log").writeText((listOf("======================", "Proton: 1794497176 experimental-11.0-20261112-arm64") +
            explorerLines + List(20) { "57495.000:0134:0138:fixme:d3d:something $it" } +
            (if (withGame) listOf(gameLine, gameLine) else emptyList())).joinToString("\n") + "\n")
        if (dxvkMode != null) File(g, "tf_win64_d3d9.log").writeText(listOf(
            "info:  Presenter: Actual swap chain properties:", "info:    Buffer size:  $dxvkMode",
            "info:  Setting display mode: $dxvkMode@0", "err:   D3D9: EnterFullscreenMode: Failed to change display mode",
            "err:   D3D9: Failed to set initial fullscreen state").joinToString("\n") + "\n")
    }

    @Test fun aBadModeLineInTheGameLogGivesTheNextStartOfThatGameOnlyAFloor() {
        val dir = session()
        val store = File(tmp.newFolder(), DisplayModeFloor.FILE)
        zeewLike(dir)
        val learned = DisplayModeFloor.learn(store, dir, "440", 800 to 360, panel)
        assertNotNull("a -2 line of the game's own process (0134) and DXVK's 'Setting display mode: 640x480' must be learned", learned)
        assertEquals(640 to 480, learned!!.mode)
        assertTrue("the mode was read from DXVK's log", learned.seen)
        assertEquals("aspect kept, just enough lines: 800x360 -> 1068x480", 1068 to 480, learned.next)
        assertEquals("next start of app 440: its floor", 640 to 480, DisplayModeFloor.floorFor(store, "440"))
        assertNull("another app id: unchanged", DisplayModeFloor.floorFor(store, "220"))
        assertEquals(1068 to 480, DisplayModeFloor.lift(800 to 360, DisplayModeFloor.floorFor(store, "440")))
        assertEquals("no floor: the size as chosen", 800 to 360, DisplayModeFloor.lift(800 to 360, DisplayModeFloor.floorFor(store, "220")))
        val note = File(dir, DisplayModeFloor.SESSION_NOTE).readText()
        assertTrue("the session note says it in plain words: $note", note.contains("app 440 asked for a 640x480 fullscreen mode") &&
            note.contains("the game screen was 800x360") && note.contains("its next start uses 1068x480 (this game only)"))
    }

    @Test fun theS10PlusFollowFourCaseGetsJustEnoughLines() {
        assertEquals("700x438 (2800x1752 follow/4) lifted for 640x480", 768 to 480, DisplayModeFloor.lift(700 to 438, 640 to 480))
        assertEquals("a portrait screen keeps its shape", 480 to 854, DisplayModeFloor.lift(360 to 640, 480 to 640))
        assertEquals("a screen with room is left alone", 1600 to 720, DisplayModeFloor.lift(1600 to 720, 640 to 480))
    }

    @Test fun aTitleWithoutTheLineOrOnlyExplorersLineIsUnchanged() {
        val store = File(tmp.newFolder(), DisplayModeFloor.FILE)
        val clean = session()
        File(gameFolder(clean, "400"), "steam-400.log").writeText("57495.000:0134:0138:fixme:d3d:nothing\n")
        assertNull("no -2 line: nothing learned", DisplayModeFloor.learn(store, clean, "400", 800 to 360, panel))
        val explorerOnly = session()
        zeewLike(explorerOnly, "220", withGame = false)
        assertNull("explorer.exe's own -2 at desktop start is not the game's", DisplayModeFloor.learn(store, explorerOnly, "220", 800 to 360, panel))
        assertNull(DisplayModeFloor.floorFor(store, "400"))
        assertNull(DisplayModeFloor.floorFor(store, "220"))
        assertFalse("nothing to say", File(explorerOnly, DisplayModeFloor.SESSION_NOTE).exists())
    }

    @Test fun aScreenThatHadRoomOrAModeBiggerThanThePanelIsNotOurCause() {
        val store = File(tmp.newFolder(), DisplayModeFloor.FILE)
        val roomy = session()
        zeewLike(roomy)
        assertNull("1600x720 already lists 640x480: -2 had another cause", DisplayModeFloor.learn(store, roomy, "440", 1600 to 720, panel))
        val huge = session()
        zeewLike(huge, "500", dxvkMode = "3840x2160")
        assertNull("a mode the panel cannot give is not floored", DisplayModeFloor.learn(store, huge, "500", 800 to 360, panel))
        assertNull(DisplayModeFloor.floorFor(store, "440"))
        assertNull(DisplayModeFloor.floorFor(store, "500"))
    }

    @Test fun aModeNotInTheLogsIsTakenAs640x480AndSteppedUpWhenRefusedAgain() {
        val store = File(tmp.newFolder(), DisplayModeFloor.FILE)
        val first = session()
        File(first, "session.log").writeText(listOf(
            "droiddeck-game-env: launch header: app 7000 | Proton Proton Experimental (ARM64) | exe old.exe | launch options: none",
            gameLine,
            "droiddeck-game-env: launch header: app 7001 | Proton Proton Experimental (ARM64) | exe other.exe | launch options: none",
        ).joinToString("\n") + "\n")
        val l = DisplayModeFloor.learn(store, first, "7000", 800 to 360, panel)
        assertEquals("session.log under app 7000's launch header, no DXVK log: 640x480 assumed", 640 to 480, l?.mode)
        assertEquals(false, l?.seen)
        assertNull("the line belongs to 7000's launch, not 7001's", DisplayModeFloor.learn(store, first, "7001", 800 to 360, panel))
        val second = session()
        File(second, "session.log").writeText("droiddeck-game-env: launch header: app 7000 | exe old.exe\n$gameLine\n")
        assertEquals("refused again at 1068x480: next standard mode", 800 to 600, DisplayModeFloor.learn(store, second, "7000", 1068 to 480, panel)?.mode)
        assertEquals(800 to 600, DisplayModeFloor.floorFor(store, "7000"))
    }

    @Test fun theSendLogsReportCarriesTheNoteAsASummaryItem() {
        val dir = session()
        File(dir, DisplayModeFloor.SESSION_NOTE).writeText("app 440 asked for a 640x480 fullscreen mode; its next start uses 1068x480 (this game only)\n")
        val report = "# MaliBridge session report\n\n## Summary: 1 issue\n\n1. tf_win64.exe: something\n\n## Device\n"
        val out = SessionLogShare.reportWithFloor(report, dir)
        assertTrue("Summary count and item: $out", out.contains("## Summary: 2 issues") &&
            out.contains("2. app 440 asked for a 640x480 fullscreen mode; its next start uses 1068x480 (this game only)"))
        assertEquals("no note: the report as it is", report, SessionLogShare.reportWithFloor(report, session()))
    }

    /* The S10+ after-arm (follow/4 = 700x438, Portal 640x480 fullscreen): the app lifted the output ~0.6 s after Wine's explorer.exe had
     * taken its mode list, so the game was refused again. The guest launch path now holds Proton until the screen has the floor; it
     * reads the floors from a copy in the guest that follows the app's store. */
    @Test fun theGuestLaunchPathGetsACopyOfTheFloorsThatFollowsTheStore() {
        val store = File(tmp.newFolder(), DisplayModeFloor.FILE)
        val guest = File(tmp.newFolder(), DisplayModeFloor.GUEST_FILE)
        val dir = session()
        zeewLike(dir)
        assertNotNull(DisplayModeFloor.learn(store, dir, "440", 800 to 360, panel, guest = guest))
        assertTrue("learning writes the guest's copy", guest.isFile)
        assertEquals(store.readText(), guest.readText())
        guest.writeText("stale\n")
        DisplayModeFloor.mirror(store, guest)
        assertEquals("at session start the copy is the store", store.readText(), guest.readText())
        store.delete()
        DisplayModeFloor.mirror(store, guest)
        assertFalse("no store (floors removed): no copy, so no launch waits", guest.exists())
        DisplayModeFloor.mirror(store, guest)
        assertFalse(guest.exists())
    }

    @Test fun aStartTheFloorWasNotInPlaceForTeachesNothing() {
        val store = File(tmp.newFolder(), DisplayModeFloor.FILE)
        val first = session()
        File(first, "session.log").writeText("droiddeck-game-env: launch header: app 7000 | exe old.exe\n$gameLine\n")
        assertEquals(640 to 480, DisplayModeFloor.learn(store, first, "7000", 800 to 360, panel)?.mode)
        val second = session()
        File(second, "session.log").writeText(listOf(
            "droiddeck-proton: display floor: app 7000 needs 640x480; the screen is still 800x360 after 3000 ms - not in place, Proton starts as before",
            "droiddeck-game-env: launch header: app 7000 | exe old.exe",
            gameLine,
        ).joinToString("\n") + "\n")
        assertNull("the floor was not there when Wine started: the refusal says nothing about 640x480, no step up",
            DisplayModeFloor.learn(store, second, "7000", 1068 to 480, panel))
        assertEquals(640 to 480, DisplayModeFloor.floorFor(store, "7000"))
    }

    /* Take 3 (S10+ 11-18, arm D): the launcher asks gamescope for the game's own Xwayland server size and the game draws without any
     * output lift; the app's lift only ever resized Steam's own screen (server #0) during the game. So the app keeps the output as the
     * Resolution setting chose it, and the watch only learns at game end (no fast look needed). */
    @Test fun theAppNoLongerResizesTheOutputForAFloor() {
        val store = File(tmp.newFolder(), DisplayModeFloor.FILE)
        val dir = session()
        zeewLike(dir)
        assertNotNull(DisplayModeFloor.learn(store, dir, "440", 800 to 360, panel))
        assertEquals("the floor is still learned and kept (the launcher reads it)", 640 to 480, DisplayModeFloor.floorFor(store, "440"))
        assertNull("no output floor while that game runs", DisplayFloorWatch.outputFloor(store, "440"))
        assertNull(DisplayFloorWatch.outputFloor(store, "220"))
    }

    @Test fun theWatchLooksOnceASecondAsBefore() {
        for (floors in listOf(true, false)) for (game in listOf(true, false))
            assertEquals("floors=$floors game=$game", 1_000L, DisplayFloorWatch.pollMs(floors = floors, game = game))
    }
}
