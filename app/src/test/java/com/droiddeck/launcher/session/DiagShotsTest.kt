package com.droiddeck.launcher.session

import java.io.File
import java.nio.file.Files
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/** DIAG-EVERYTHING R3/R4: when a game screenshot is taken, which are kept, and when an in-game hang snapshot is due. */
class DiagShotsTest {
    @Test fun aShotOnlyWhileAGameRunsItsFramesMoveAndTheSessionIsShown() {
        assertTrue(DiagShots.shouldShoot(enabled = true, gameRunning = true, framesNow = 120, framesBefore = 60, suspended = false, surfaceValid = true))
        assertFalse(DiagShots.shouldShoot(false, true, 120, 60, false, true)) // switch off
        assertFalse(DiagShots.shouldShoot(true, false, 120, 60, false, true)) // Steam's UI or desktop: no game process
        assertFalse(DiagShots.shouldShoot(true, true, 60, 60, false, true)) // no game frame since the last look
        assertFalse(DiagShots.shouldShoot(true, true, 120, null, false, true)) // first look
        assertFalse(DiagShots.shouldShoot(true, true, 120, 60, true, true)) // paused
        assertFalse(DiagShots.shouldShoot(true, true, 120, 60, false, false)) // app in the background
    }

    @Test fun theNewestTenPeriodicShotsAreKeptAndExitShotsAreLeftAlone() {
        val dir = Files.createTempDirectory("shots").toFile()
        try {
            (0 until 14).forEach { File(dir, "shot-10%02d00.jpg".format(it)).writeText("x") }
            File(dir, "exit-095900.jpg").writeText("x")
            DiagShots.keepNewest(dir)
            val left = dir.list()!!.sorted()
            assertEquals(11, left.size)
            assertTrue("exit-095900.jpg" in left)
            assertFalse("shot-100000.jpg" in left)
            assertTrue("shot-101300.jpg" in left)
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test fun aHangIsDueAfterTwentySecondsWithoutAFrameOnceTheGameHadFramesThenEveryMinuteAtMostFive() {
        val c = HangClock()
        assertFalse(c.feed(0, 0, gameRunning = true, watching = true))
        assertFalse(c.feed(30_000, 0, true, true)) // never moved: loading, the first-frame watch's job
        assertFalse(c.feed(35_000, 10, true, true))
        assertFalse(c.feed(50_000, 10, true, true)) // 15 s
        assertTrue(c.feed(55_000, 10, true, true)) // 20 s
        assertFalse(c.feed(60_000, 10, true, true))
        assertTrue(c.feed(115_000, 10, true, true)) // 60 s later
        assertTrue(c.feed(175_000, 10, true, true))
        assertTrue(c.feed(235_000, 10, true, true))
        assertTrue(c.feed(295_000, 10, true, true)) // fifth
        assertFalse(c.feed(355_000, 10, true, true)) // capped
    }

    @Test fun noHangWhileTheAppIsHiddenOrNoGameRuns() {
        val c = HangClock()
        c.feed(0, 1, true, true)
        c.feed(1_000, 2, true, true)
        assertFalse(c.feed(30_000, 2, true, watching = false))
        assertFalse(c.feed(45_000, 2, true, true)) // the clock started again when it was shown
        assertTrue(c.feed(65_000, 2, true, true))
        val d = HangClock()
        d.feed(0, 1, true, true)
        d.feed(1_000, 2, true, true)
        assertFalse(d.feed(60_000, 2, gameRunning = false, watching = true))
        assertFalse(d.feed(70_000, 2, true, true))
    }

    // LOGS-056 item 3 (SENDLOGS A7, "wait a minute, then Send logs"): a game that runs and is shown but has drawn nothing for
    // PRE_FRAME_MS gets a snapshot before its first frame; then (a player log, Slay the Spire black for 7 min with one look at
    // +60 s) one every PRE_FRAME_REPEAT_MS while it still draws nothing, at most PRE_FRAME_CAP, apart from the in-game snapshots' cap.
    @Test fun aGameWithNoFrameGetsSnapshotsEveryTwoMinutesBeforeItsFirstFrame() {
        val c = HangClock()
        assertFalse(c.feed(0, 7, gameRunning = true, watching = true))
        assertFalse(c.feed(55_000, 7, true, true))
        assertTrue(c.feed(60_000, 7, true, true))
        assertTrue(c.beforeFirstFrame)
        assertEquals(60, c.stalledSeconds(60_000))
        assertFalse(c.feed(120_000, 7, true, true))
        assertTrue(c.feed(180_000, 7, true, true))
        assertTrue(c.feed(300_000, 7, true, true))
        assertTrue(c.feed(420_000, 7, true, true))
        assertEquals(420, c.stalledSeconds(420_000))
        assertFalse(c.feed(540_000, 7, true, true)) // PRE_FRAME_CAP (4) reached
        // its frames then come and stop: the in-game clock as before, with its own cap
        assertFalse(c.feed(605_000, 8, true, true))
        assertTrue(c.feed(625_000, 8, true, true))
        assertFalse(c.beforeFirstFrame)
    }

    @Test fun hiddenOrNoGameStartsThePreFrameClockAgain() {
        val c = HangClock()
        assertFalse(c.feed(0, 7, true, true))
        assertFalse(c.feed(40_000, 7, true, watching = false))
        assertFalse(c.feed(90_000, 7, true, true))
        assertTrue(c.feed(100_000, 7, true, true))
        val d = HangClock()
        assertFalse(d.feed(0, 7, gameRunning = false, watching = true))
        assertFalse(d.feed(59_000, 7, false, true))
        assertFalse(d.feed(65_000, 7, true, true)) // the game only started now
        assertTrue(d.feed(125_000, 7, true, true))
    }

    // HL-OPENGL-2 (a player log, Half-Life ran 20 s: shot-103424 and exit-103444 byte-identical and black): the first copy came in the game's
    // first second and the exit picture re-saved that held copy.
    @Test fun theFirstShotComesFiveSecondsAfterTheGamesFirstFrameThenEveryTwoMinutes() {
        val c = ShotClock()
        assertEquals(ShotClock.Shot.NONE, c.tick(0, gameRunning = false, moved = true, shootable = true)) // Steam's UI drawing, no game
        assertEquals(ShotClock.Shot.NONE, c.tick(5_000, gameRunning = true, moved = false, shootable = false)) // game process, no frame yet
        assertEquals(ShotClock.Shot.NONE, c.tick(10_000, true, moved = true, shootable = true)) // its first frame: too early (black, loading)
        assertEquals(ShotClock.Shot.WRITE, c.tick(15_000, true, true, true)) // 5 s after it
        assertEquals(ShotClock.Shot.NONE, c.tick(20_000, true, true, true))
        assertEquals(ShotClock.Shot.HOLD, c.tick(45_000, true, true, true)) // 30 s copies kept for nothing but the cadence
        assertEquals(ShotClock.Shot.HOLD, c.tick(75_000, true, true, true))
        assertEquals(ShotClock.Shot.HOLD, c.tick(105_000, true, true, true))
        assertEquals(ShotClock.Shot.WRITE, c.tick(135_000, true, true, true)) // 2 min after the first shot
        assertEquals(ShotClock.Shot.NONE, c.tick(165_000, true, moved = false, shootable = false)) // still picture: no copy
        assertTrue(c.hadGame())
        assertEquals(ShotClock.Shot.NONE, c.tick(170_000, gameRunning = false, moved = true, shootable = true)) // gone: the clock starts again
        assertFalse(c.hadGame())
        assertEquals(ShotClock.Shot.NONE, c.tick(175_000, true, true, true)) // the next game's first frame
        assertEquals(ShotClock.Shot.WRITE, c.tick(180_000, true, true, true))
    }

    @Test fun aGameThatNeverDrewHasNoExitPicture() {
        val c = ShotClock()
        c.tick(0, gameRunning = true, moved = false, shootable = false)
        c.tick(5_000, true, false, false)
        assertFalse(c.hadGame())
    }

    // a player log shots/exit-110559.jpg, a player log shots/exit-102922.jpg: the game had exited, the fresh "exit" copy was Steam's library page
    // (avatar, clock, battery). Pictures show the game window only: a fresh copy only while the game's process runs and its frames move.
    @Test fun anExitCopyIsFreshOnlyWhileTheGameStillRunsNeverAfterItIsGone() {
        // the game exited (the tick path, and stop() after it): Steam's library still draws frames -> no fresh copy
        assertFalse(DiagShots.exitFresh(gameRunning = false, framesMoved = true, shown = true))
        assertFalse(DiagShots.exitFresh(gameRunning = false, framesMoved = false, shown = true))
        // the session stops while the game plays and draws: a fresh copy of the game
        assertTrue(DiagShots.exitFresh(gameRunning = true, framesMoved = true, shown = true))
        // running but nothing drawn since the last look (loading, a menu over it, paused), or the session hidden: no fresh copy
        assertFalse(DiagShots.exitFresh(gameRunning = true, framesMoved = false, shown = true))
        assertFalse(DiagShots.exitFresh(gameRunning = true, framesMoved = true, shown = false))
        // what is saved then: the held game picture only when it was never written, else nothing
        val fresh = DiagShots.exitFresh(gameRunning = false, framesMoved = true, shown = true)
        assertEquals(DiagShots.ExitSource.HELD, DiagShots.exitSource(freshCopied = fresh, held = true, heldWritten = false))
        assertEquals(DiagShots.ExitSource.NONE, DiagShots.exitSource(freshCopied = fresh, held = true, heldWritten = true))
    }

    @Test fun theExitPictureIsAFreshCopyOrAHeldCopyNeverSavedBeforeNeverADuplicate() {
        assertEquals(DiagShots.ExitSource.FRESH, DiagShots.exitSource(freshCopied = true, held = true, heldWritten = true))
        assertEquals(DiagShots.ExitSource.FRESH, DiagShots.exitSource(freshCopied = true, held = false, heldWritten = false))
        assertEquals(DiagShots.ExitSource.HELD, DiagShots.exitSource(freshCopied = false, held = true, heldWritten = false)) // surface already gone
        assertEquals(DiagShots.ExitSource.NONE, DiagShots.exitSource(freshCopied = false, held = true, heldWritten = true)) // log T002's duplicate
        assertEquals(DiagShots.ExitSource.NONE, DiagShots.exitSource(freshCopied = false, held = false, heldWritten = false))
    }
}
