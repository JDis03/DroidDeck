package com.droiddeck.launcher.mblibrary

import org.junit.Assert.assertEquals
import org.junit.Test

/**
 * A log (a G925 tablet, The Witcher 3 292030, session 2026-11-13-12-steam): the after-play sheet said 247 big stutters.
 * The lines are that upload's vkbridge-frames-3041.txt (the game, comm MainThread), -32635.txt (mangoapp, the HUD) and -32257.txt.
 * mangoapp presented more frames than the game, so it was taken as the game; and hitch100 already counts the frames over 1 s
 * (MaliBridge client/frames.c:121-122, ms >= 100 and ms >= 1000 both), so adding hitch1000 counted each of those twice.
 */
class MbAfterPlayHudTest {
    private val game = "pid=3041 comm=MainThread presents=88350 t_first=1202483.912 t_last=1205559.663 fps_avg=28.7 fps_p50=29.4 ft_p50=34 ft_p90=40 ft_p99=53 ft_max=37511 hitch100=153 hitch1000=21 fps_seconds=<10:25,10-20:37,20-30:1984,30-45:804,45-60:39,60+:19 swapchains=1 external=4"
    private val hud = "pid=32635 comm=mangoapp presents=91725 t_first=1202365.914 t_last=1205560.806 fps_avg=28.7 fps_p50=29.4 ft_p50=34 ft_p90=41 ft_p99=54 ft_max=37499 hitch100=208 hitch1000=40 fps_seconds=<10:41,10-20:38,20-30:2000,30-45:805,45-60:47,60+:46 swapchains=2 external=6"
    private val steam = "pid=32257 comm=steam presents=1 t_first=1202364.848 t_last=1202364.848 fps_avg=0.0 fps_p50=0.0 ft_p50=0 ft_p90=0 ft_p99=0 ft_max=0 hitch100=0 hitch1000=0 fps_seconds=<10:0,10-20:0,20-30:0,30-45:0,45-60:0,60+:0 swapchains=5 external=12"

    @Test fun theHudIsNotTheGame() {
        val m = MbAfterPlay.bestGame(listOf(steam, hud, game))!!
        assertEquals("MainThread", m.comm)
        assertEquals(88350, m.presents)
    }

    @Test fun bigStuttersAreTheFramesOver100MsCountedOnce() {
        assertEquals(153, MbAfterPlay.bestGame(listOf(hud, game))!!.hitches)
    }

    @Test fun otherOverlaysAreNotGamesEither() {
        for (name in listOf("mangohud", "Xwayland", "gldriverquery")) {
            assertEquals(null, MbAfterPlay.bestGame(listOf(hud.replace("comm=mangoapp", "comm=$name"))))
        }
    }
}
