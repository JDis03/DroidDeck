package com.droiddeck.launcher.session

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/* Two players left Slay the Spire during its 60-73 s Java start on black (a player log: focus 06:49:26, first GPU frames
 * 06:50:38, the app sent to the background at that second). After 20 s with a game in front and none of its frames, the
 * session says the game is still starting; never once the game has drawn, never for a game that draws within 20 s. */
class GameStartCueTest {
    private val game = 646570L

    @Test fun aGameWithNoFrameAfterTwentySecondsShowsTheCueUntilItsFirstFrame() {
        val cue = GameStartCue()
        assertFalse(cue.feed(0, game, 10, layer = false))
        assertFalse(cue.feed(19_000, game, 10, layer = false))
        assertTrue(cue.feed(20_000, game, 10, layer = false))
        assertTrue(cue.feed(60_000, game, 10, layer = false))
        assertFalse(cue.feed(62_000, game, 13, layer = false))
        // drawn once: a later black stretch (a loading screen) never brings it back
        assertFalse(cue.feed(120_000, game, 13, layer = false))
    }

    @Test fun aGameThatDrawsWithinTwentySecondsNeverShowsIt() {
        val cue = GameStartCue()
        assertFalse(cue.feed(0, game, 10, layer = false))
        assertFalse(cue.feed(5_000, game, 11, layer = false))
        for (t in 6_000L..90_000L step 2_000) assertFalse(cue.feed(t, game, 11, layer = false))
    }

    @Test fun framesOnTheDisplayLayerCountAsDrawn() {
        val cue = GameStartCue()
        assertFalse(cue.feed(0, game, 10, layer = false))
        assertFalse(cue.feed(4_000, game, 10, layer = true))
        assertFalse(cue.feed(30_000, game, 10, layer = false))
    }

    @Test fun noGameOrUnknownCountersNeverShowIt() {
        val cue = GameStartCue()
        for (t in 0L..60_000L step 2_000) assertFalse(cue.feed(t, null, 10, layer = false))
        val blind = GameStartCue()
        for (t in 0L..60_000L step 2_000) assertFalse(blind.feed(t, game, null, layer = false))
    }

    @Test fun theClientInFrontAgainEndsItAndANewGameStartsItsOwnClock() {
        val cue = GameStartCue()
        assertFalse(cue.feed(0, game, 10, layer = false))
        assertTrue(cue.feed(25_000, game, 10, layer = false))
        assertFalse(cue.feed(27_000, null, 10, layer = false))  // quit, or the Steam client back in front
        assertFalse(cue.feed(29_000, 413150L, 10, layer = false))
        assertFalse(cue.feed(48_000, 413150L, 10, layer = false))
        assertTrue(cue.feed(49_000, 413150L, 10, layer = false))
    }
}
