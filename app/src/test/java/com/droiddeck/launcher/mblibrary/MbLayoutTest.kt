package com.droiddeck.launcher.mblibrary

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class MbLayoutTest {
    private fun check(w: Int, h: Int, short: Boolean, bottom: Boolean, iconRail: Boolean, two: Boolean, list: Int, tier: Int, small: Boolean = false) {
        val l = MbLayout.of(w, h)
        assertEquals("$w x $h small", small, l.small)
        assertEquals("$w x $h compact", small && short, l.compact)
        assertEquals("$w x $h short", short, l.short)
        assertEquals("$w x $h bottom bar", bottom, l.bottom)
        assertEquals("$w x $h icon rail", iconRail, l.iconRail)
        assertEquals("$w x $h two panes", two, l.twoPane)
        assertEquals("$w x $h list width", list, l.listWidthDp)
        assertEquals("$w x $h tier", tier, l.tier)
    }

    @Test fun landscapeSizes() {
        check(800, 360, short = true, bottom = false, iconRail = false, two = true, list = 204, tier = 1, small = true)
        check(915, 412, short = true, bottom = false, iconRail = false, two = true, list = 204, tier = 1, small = true)
        check(720, 340, short = true, bottom = false, iconRail = false, two = true, list = 204, tier = 2, small = true)
        check(640, 480, short = false, bottom = false, iconRail = false, two = false, list = 224, tier = 1, small = true)
        check(480, 360, short = true, bottom = false, iconRail = true, two = false, list = 204, tier = 2, small = true)
        check(480, 480, short = false, bottom = false, iconRail = true, two = false, list = 224, tier = 2, small = true)
        check(960, 600, short = false, bottom = false, iconRail = false, two = true, list = 250, tier = 1)
        check(1180, 738, short = false, bottom = false, iconRail = false, two = true, list = 286, tier = 0)
    }

    @Test fun portraitIsOnePaneWithTheBottomBar() {
        check(360, 800, short = false, bottom = true, iconRail = false, two = false, list = 224, tier = 2, small = true)
        check(412, 915, short = false, bottom = true, iconRail = false, two = false, list = 224, tier = 2, small = true)
        check(738, 1180, short = false, bottom = true, iconRail = false, two = false, list = 250, tier = 1)
        check(800, 1280, short = false, bottom = true, iconRail = false, two = false, list = 250, tier = 0)
    }

    @Test fun appScaleChangesTheModes() {
        val w = MbLayout.scaled(800, 125)
        val h = MbLayout.scaled(360, 125)
        assertEquals(640, w)
        assertEquals(288, h)
        val big = MbLayout.of(w, h)
        assertTrue(big.short)
        assertFalse("640 wide leaves 548 after the rail: one pane", big.twoPane)
        val roomy = MbLayout.of(MbLayout.scaled(1180, 85), MbLayout.scaled(738, 85))
        assertFalse(roomy.short)
        assertTrue(roomy.twoPane)
        assertEquals(286, roomy.listWidthDp)
    }
}

class MbAfterPlayTest {
    private val sample = listOf(
        "pid=1 comm=steam presents=9000 t_first=10.0 t_last=900.0 fps_avg=10 fps_p50=10 ft_p50=35 ft_p90=88 ft_p99=118 ft_max=118 hitch100=1 hitch1000=0 fps_seconds=<10:0,10-20:0,20-30:1,30-45:0,45-60:0,60+:0 swapchains=1 external=3",
        "pid=2 comm=hl2.exe presents=20000 t_first=100.0 t_last=640.0 fps_avg=58 fps_p50=60.0 ft_p50=16 ft_p90=20 ft_p99=33 ft_max=240 hitch100=3 hitch1000=1 fps_seconds=<10:1,10-20:2,20-30:3,30-45:4,45-60:100,60+:430 swapchains=1 external=3",
    )

    @Test fun picksTheGameNotTheClient() {
        val m = MbAfterPlay.bestGame(sample)!!
        assertEquals("hl2.exe", m.comm)
        assertEquals(60.0, m.fpsP50, 0.01)
        assertEquals(540.0, m.seconds, 0.01)
        assertEquals(3, m.hitches) // hitch100 already holds the hitch1000 one (frames.c:121-122)
        assertEquals(430, m.buckets[5])
    }

    @Test fun shortSessionsDoNotCount() {
        assertEquals(null, MbAfterPlay.bestGame(listOf("pid=2 comm=hl2.exe presents=100 t_first=1 t_last=20 fps_p50=30 hitch100=0 hitch1000=0 fps_seconds=<10:0")))
    }

    @Test fun lastFocusedGameIsNotTheClient() {
        assertEquals(55150, MbAfterPlay.focusedGame("""{"focusedApp":769}""" + "\n" + """{"focusedApp":55150}""" + "\n" + """{"focusedApp":769}"""))
        assertEquals(null, MbAfterPlay.focusedGame("""{"focusedApp":769}"""))
    }
}

