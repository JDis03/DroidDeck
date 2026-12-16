package com.droiddeck.launcher.mblibrary

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import kotlin.math.abs
import kotlin.math.sin

class MbStarsTest {
    private fun sky(seed: Long, w: Float = 800f, h: Float = 300f) = MbStarSky(seed, MbStarSky.CARD).also { it.layout(w, h, 1f) }

    @Test fun everyOpenGetsANewSeedAndANewPattern() {
        val seeds = List(50) { MbStarSeed.next() }.toSet()
        assertEquals("50 opens, 50 different seeds", 50, seeds.size)
        val a = sky(MbStarSeed.next())
        val b = sky(MbStarSeed.next())
        var same = 0
        for (i in 0 until minOf(a.count, b.count)) if (abs(a.x(i) - b.x(i)) < 0.5f && abs(a.y(i) - b.y(i)) < 0.5f) same++
        assertTrue("two opens draw different fields ($same stars at the same place)", same < 3)
        // the same seed is the same field: the pattern comes only from the seed (so a test or a bug report can replay it)
        val c = sky(1234L)
        val d = sky(1234L)
        assertEquals(c.x(0), d.x(0), 0f)
    }

    @Test fun starsHeadEveryWayNotAllUpward() {
        val s = sky(MbStarSeed.next())
        var up = 0
        var down = 0
        for (i in 0 until s.count) { val v = sin(s.heading(i)); if (v < -0.2f) up++ else if (v > 0.2f) down++ }
        assertTrue("some go up ($up of ${s.count})", up >= s.count / 6)
        assertTrue("some go down ($down of ${s.count})", down >= s.count / 6)
    }

    @Test fun pathsCurveSlowlyAndTheFieldKeepsMoving() {
        val s = sky(42L)
        val h0 = FloatArray(s.count) { s.heading(it) }
        val x0 = FloatArray(s.count) { s.x(it) }
        repeat(15 * 4) { s.step(1f / 15f) } // 4 s at 15 fps
        var turned = 0
        for (i in 0 until s.count) {
            val d = abs(s.heading(i) - h0[i])
            if (d > 0.01f) turned++
            assertTrue("star $i turns slowly (${d} rad in 4 s)", d < 3.2f)
        }
        assertTrue("most stars curve ($turned of ${s.count})", turned > s.count * 2 / 3)
        repeat(15 * 60) { s.step(1f / 15f) } // a minute on: no timer stops the field
        var moved = 0
        val x1 = FloatArray(s.count) { s.x(it) }
        s.step(1f / 15f)
        for (i in 0 until s.count) if (s.x(i) != x1[i]) moved++
        assertTrue("still moving after a minute ($moved)", moved > s.count / 2)
        assertNotEquals(x0[0], s.x(0))
    }

    @Test fun eachStarTwinklesAtItsOwnSpeed() {
        val s = sky(7L)
        val speeds = (0 until s.count).map { s.twinkleSpeed(it) }.toSet()
        assertTrue("twinkle speeds differ (${speeds.size} distinct of ${s.count})", speeds.size > s.count * 3 / 4)
        assertTrue(speeds.all { it in 1.0f..4.0f })
    }

    @Test fun shootingStarsEvery3To10SecondsFromEveryEdge() {
        val edges = HashSet<Int>()
        var shots = 0
        for (seed in 1L..40L) {
            val s = sky(seed)
            var last = -1f
            var t = 0f
            while (t < 60f) {
                s.step(1f / 15f); t += 1f / 15f
                if (s.shotStarted) {
                    shots++
                    edges += s.shotEdge
                    if (last >= 0f) {
                        val gap = t - last
                        assertTrue("gap $gap s (seed $seed)", gap >= 3f - 0.1f && gap <= 10f + 2.5f) // + the shot's own flight
                    }
                    last = t
                }
            }
        }
        assertTrue("shots happen ($shots in 40 min)", shots > 40 * 60 / 10)
        assertEquals("from all four edges", setOf(0, 1, 2, 3), edges)
    }

    @Test fun linksAreWorkedOutAtMostOnceASecond() {
        val s = sky(9L)
        repeat(15 * 10) { s.step(1f / 15f); s.links() }
        assertTrue("link passes in 10 s: ${s.linkPasses}", s.linkPasses in 9..11)
    }

    @Test fun theFieldNeverGrowsPastItsCap() {
        val big = MbStarSky(1L, MbStarSky.CARD).also { it.layout(4000f, 3000f, 1f) }
        assertEquals(MbStarSky.CARD.max, big.count)
        val small = MbStarSky(1L, MbStarSky.POPUP).also { it.layout(300f, 100f, 1f) }
        assertTrue(small.count in 8..MbStarSky.POPUP.max)
    }
}

class MbStarPolicyTest {
    private fun mode(onScreen: Boolean = true, resumed: Boolean = true, session: Boolean = false, saver: Boolean = false, reduce: Boolean = false, weak: Boolean = false, braked: Boolean = false) =
        MbStarPolicy.mode(onScreen, resumed, session, saver, reduce, weak, braked)

    @Test fun movesOnlyWhenNothingSaysStop() {
        assertEquals(MbStarPolicy.Mode.MOVE, mode())
        assertEquals("card scrolled away", MbStarPolicy.Mode.PAUSED, mode(onScreen = false))
        assertEquals("app in the background", MbStarPolicy.Mode.PAUSED, mode(resumed = false))
        assertEquals("a game runs", MbStarPolicy.Mode.PAUSED, mode(session = true))
        assertEquals("battery saver", MbStarPolicy.Mode.STILL, mode(saver = true))
        assertEquals("reduce motion / animations off", MbStarPolicy.Mode.STILL, mode(reduce = true))
        assertEquals("weak device", MbStarPolicy.Mode.STILL, mode(weak = true))
        assertFalse(MbStarPolicy.Mode.STILL.moving)
        assertFalse(MbStarPolicy.Mode.PAUSED.moving)
        assertTrue(MbStarPolicy.Mode.MOVE.moving)
        assertEquals("missed frames: a slow drift for a while, never a frozen frame", MbStarPolicy.Mode.SLOW, mode(braked = true))
        assertTrue("SLOW still moves", MbStarPolicy.Mode.SLOW.moving)
        assertEquals("off screen wins over the slow drift", MbStarPolicy.Mode.PAUSED, mode(braked = true, onScreen = false))
        assertEquals("a light device stays still", MbStarPolicy.Mode.STILL, mode(braked = true, weak = true))
        assertTrue("fewer frames than full speed", MbStarPolicy.SLOW_FPS in 1 until MbStarSky.FPS)
        assertTrue("each slow frame moves a star less than a full-speed frame does: no visible stepping",
            MbStarPolicy.SLOW_SPEED / MbStarPolicy.SLOW_FPS < 1f / MbStarSky.FPS)
    }

    @Test fun everyModeSaysWhy() {
        assertEquals("moving", MbStarPolicy.why(true, true, false, false, false, false, false))
        assertEquals("off screen", MbStarPolicy.why(false, true, false, false, false, false, false))
        assertEquals("app not in front", MbStarPolicy.why(true, false, false, false, false, false, false))
        assertEquals("a game runs", MbStarPolicy.why(true, true, true, false, false, false, false))
        assertEquals("battery saver", MbStarPolicy.why(true, true, false, true, false, false, false))
        assertEquals("animations off", MbStarPolicy.why(true, true, false, false, true, false, false))
        assertEquals("light tab (RAM or GPU)", MbStarPolicy.why(true, true, false, false, false, true, false))
        assertEquals("missed frames, drifting slowly", MbStarPolicy.why(true, true, false, false, false, false, true))
    }
}

/** A freeze while moving through tabs: the old jank latch never came back until the app restarted. */
class MbStarBrakeTest {
    @Test fun missedFramesRestTheStarsForAWhileThenTheyMoveAgain() {
        val b = MbStarBrake()
        assertFalse(b.braked(0))
        b.jank(1_000)
        assertTrue(b.braked(1_000))
        assertTrue(b.braked(1_000 + MbStarBrake.BACKOFF_MS[0] - 1))
        assertFalse("back after the first rest", b.braked(1_000 + MbStarBrake.BACKOFF_MS[0]))
        assertEquals(1_000 + MbStarBrake.BACKOFF_MS[0], b.until)
    }

    @Test fun repeatedJankRestsLongerButNeverForGood() {
        val b = MbStarBrake()
        var t = 0L
        repeat(10) {
            b.jank(t)
            t = b.until
            assertFalse("always comes back (strike ${it + 1})", b.braked(t))
        }
        assertEquals("rest capped", MbStarBrake.BACKOFF_MS.last(), MbStarBrake.BACKOFF_MS.max())
        assertTrue(MbStarBrake.BACKOFF_MS.last() <= 5 * 60_000L)
    }

    @Test fun aQuietStretchForgetsEarlierStrikes() {
        val b = MbStarBrake()
        b.jank(0); b.jank(b.until)
        val calmFrom = b.until
        b.jank(calmFrom + MbStarBrake.FORGET_MS + 1)
        assertEquals("after a calm stretch the first rest again", calmFrom + MbStarBrake.FORGET_MS + 1 + MbStarBrake.BACKOFF_MS[0], b.until)
    }
}

class MbMeterGateTest {
    @Test fun onlySettledFramesOfMovingStarsInTheFocusedResumedAppCount() {
        val g = MbMeterGate()
        g.changed(0)  // stars start, a page opens
        assertFalse("first 2 s after any change", g.counts(1_999, moving = true, resumed = true, focused = true))
        assertTrue(g.counts(2_000, moving = true, resumed = true, focused = true))
        assertFalse("still stars", g.counts(5_000, moving = false, resumed = true, focused = true))
        assertFalse("app not resumed", g.counts(5_000, moving = true, resumed = false, focused = true))
        assertFalse("another window has focus (shade, dialog, Home)", g.counts(5_000, moving = true, resumed = true, focused = false))
        g.changed(6_000)  // a tab switch, a resume, a sheet opening: the meter's window starts over
        assertFalse(g.counts(7_000, moving = true, resumed = true, focused = true))
        assertTrue(g.counts(8_000, moving = true, resumed = true, focused = true))
    }

    @Test fun thirtyTabSwitchesNeverCount() {
        val g = MbMeterGate()
        val m = MbJankMeter()
        val budget = 8_333_333L
        var t = 0L
        var weak = false
        repeat(30) {
            g.changed(t)
            // each switch: 1.5 s of heavy frames (decode, layout) inside the settle time
            repeat(180) { i -> if (g.counts(t + i * 8, true, true, true)) weak = m.add(40_000_000L, budget) || weak }
            t += 1_500
        }
        assertFalse("tab switches are never 'missed frames of the stars'", weak)
    }
}

class MbTierTest {
    @Test fun sixGigabytePhonesAndOldMaliAreWeak() {
        assertTrue("6 GB phone (reports ~5.6e9)", MbTier.weak(5_600_000_000L, "Mali-G720"))
        assertFalse("8 GB phone (reports ~7.3e9)", MbTier.weak(7_300_000_000L, "Mali-G720"))
        assertFalse("12 GB tablet", MbTier.weak(11_200_000_000L, "Immortalis-G925"))
        for (g in listOf("Mali-G52 MC2", "Mali-G57 MC3", "Mali-G68 MC4", "Mali-G76 MP10", "Mali-T880 MP12", "mali-g52")) assertTrue(g, MbTier.weak(11_000_000_000L, g))
        for (g in listOf("Mali-G720 MC7", "Immortalis-G925", "Mali-G615 MC6", "Mali-G710 MC10", "Mali-G78 MP14", "Adreno (TM) 740", null)) assertFalse("$g", MbTier.weak(11_000_000_000L, g))
        assertFalse("unknown RAM is not weak by itself", MbTier.weak(0L, "Mali-G720"))
    }

    @Test fun jankMeterNeedsAQuarterOfMissedFramesOverAFullWindow() {
        val budget = 8_333_333L // 120 Hz
        val m = MbJankMeter()
        repeat(200) { assertFalse(m.add(5_000_000L, budget)) }
        val j = MbJankMeter()
        var verdict = false
        repeat(MbJankMeter.WINDOW * MbJankMeter.SUSTAIN) { i -> verdict = j.add(if (i % 3 == 0) 30_000_000L else 6_000_000L, budget) }
        assertTrue("a third of frames missed, sustained", verdict)
        val burst = MbJankMeter()
        var b = false
        repeat(MbJankMeter.WINDOW * 2) { b = burst.add(40_000_000L, budget) || b }
        repeat(MbJankMeter.WINDOW * 6) { i -> b = burst.add(if (i % 10 == 0) 30_000_000L else 6_000_000L, budget) || b }
        assertFalse("a 2-window burst (Recently tested opening) is not weak", b)
        val few = MbJankMeter()
        repeat(MbJankMeter.WINDOW - 1) { assertFalse("not before a full window", few.add(40_000_000L, budget)) }
        val rare = MbJankMeter()
        var r = false
        repeat(MbJankMeter.WINDOW * 3) { i -> r = rare.add(if (i % 10 == 0) 30_000_000L else 6_000_000L, budget) || r }
        assertFalse("one frame in ten is not weak", r)
    }
}

class MbJankRuleTest {
    private val ms = 1_000_000L

    @Test fun aHealthy120HzTabletsFramesAreNeverMissed() {
        // S10+ 11-15 framestats of the idle card: work 11 ms median, 19.7 ms p90, 22.8 ms max; both earlier rules called these missed
        for (total in listOf(11_600_000L, 19_700_000L, 22_800_000L)) assertFalse(MbJankMeter.missed(total, 1 * ms))
        assertTrue("old rule 1 (two 120 Hz frame times)", 21_500_000L > 2 * 8_333_333L)
    }

    @Test fun framesSlowerThanAStarFrameAreMissed() {
        assertEquals(66_666_666L, MbJankMeter.STAR_FRAME_NS)
        assertTrue(MbJankMeter.missed(80 * ms, 2 * ms))
        assertFalse("waiting to start is not the frame's work", MbJankMeter.missed(80 * ms, 30 * ms))
    }

    @Test fun aTabletSteadyStarFieldNeverSlowsDown() {
        val m = MbJankMeter()
        var slow = false
        repeat(600) { i -> slow = m.add(MbJankMeter.missed(if (i % 4 == 0) 22_800_000L else 11_000_000L, 1 * ms)) || slow }
        assertFalse(slow)
    }

    @Test fun anOverloadedPhoneSlowsTheStars() {
        val m = MbJankMeter()
        var slow = false
        repeat(MbJankMeter.WINDOW * MbJankMeter.SUSTAIN) { i -> slow = m.add(MbJankMeter.missed(if (i % 3 == 0) 90 * ms else 30 * ms, 1 * ms)) || slow }
        assertTrue(slow)
    }
}

class MbHeroTest {
    @Test fun artFillsTheTopAndTheCardStartsBelowIt() {
        // the prototype's stage: 960 x 600 with the 84 dp rail, one pane
        val h = MbHero.of(paneWidthDp = 876, paneHeightDp = 600, compact = false, weak = false)
        assertEquals(432, h.artDp)
        assertEquals("the results card starts at the art's foot", h.artDp, h.cardTopDp)
        assertTrue("the cue shows while the card starts below the middle", h.cue)
        val phone = MbHero.of(paneWidthDp = 596, paneHeightDp = 360, compact = true, weak = false)
        assertEquals(259, phone.artDp)
        assertEquals(phone.artDp, phone.cardTopDp)
        val portrait = MbHero.of(paneWidthDp = 412, paneHeightDp = 840, compact = false, weak = false)
        assertTrue("portrait art is held to the width (${portrait.artDp})", portrait.artDp <= 412 * 0.62f + 1)
        assertTrue(portrait.artDp >= 200)
    }

    @Test fun weakDevicesGetSmallerArt() {
        val full = MbHero.of(876, 600, compact = false, weak = false)
        val weak = MbHero.of(876, 600, compact = false, weak = true)
        assertTrue("${weak.artDp} < ${full.artDp}", weak.artDp < full.artDp)
        assertEquals(weak.artDp, weak.cardTopDp)
        assertTrue(weak.artDp >= 160)
        assertTrue("art is decoded at a lower size on weak devices", weak.decodeScale < full.decodeScale)
    }
}
