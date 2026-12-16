package com.droiddeck.launcher.mblibrary

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner

/** Results record the launch options the player used (in-game settings can't be read in general). */
@RunWith(RobolectricTestRunner::class)
class MbLaunchOptionsTest {
    private val measured = MbAfterPlay.Measured("game.exe", 9000, 47.6, 615.0, 3, intArrayOf(0, 1, 5, 40, 500, 60))
    private val device = ReportDevice("samsung-galaxy-tab-s10-plus", "samsung SM-X820", "Immortalis-G720", "r44p1")
    private fun payload(lo: String?) = MbReportPayload.build("id-1", ReportGame("hades", 1145360, "Hades", "steam"), device, "v0.5.6", measured, 8, "fine", "Proton 9.0", "performance", null, lo)

    @Test fun theReportCarriesTheGamesLaunchOptionsAsTheyAre() {
        val lo = "PROTON_LOG=1 DXVK_HUD=fps WINEDLLOVERRIDES=\"d3d11=n,b\" %command% -dx11 -skip_intro"
        assertEquals("env words, quotes and underscores kept: they are meant to be copied back", lo, payload(lo).getJSONObject("settings").getString("launchOptions"))
    }

    @Test fun noLaunchOptionsIsNull() {
        for (lo in listOf(null, "", "   ", "\n")) assertTrue("'$lo'", payload(lo).getJSONObject("settings").isNull("launchOptions"))
    }

    @Test fun launchOptionsAreOneLineAndCappedLikeTheSiteField() {
        assertEquals("A=1 %command% -x", MbReportPayload.launchOptions(" A=1\n%command%\t-x "))
        assertEquals(200, MbReportPayload.launchOptions("A=1 %command% " + "x".repeat(300))!!.length)
        assertNull(MbReportPayload.launchOptions(" \t "))
    }

    @Test fun personalPathsAreHidden() {
        assertEquals("%command% -savedir (path)", MbReportPayload.launchOptions("%command% -savedir /storage/emulated/0/player1/saves"))
        assertEquals("DXVK_LOG_PATH=(path) %command%", MbReportPayload.launchOptions("DXVK_LOG_PATH=/sdcard/Download/logs %command%"))
        assertEquals("%command% -cfg (path)", MbReportPayload.launchOptions("%command% -cfg /home/player1/game.cfg"))
        assertEquals("%command% -cfg (path)", MbReportPayload.launchOptions("%command% -cfg C:\\Users\\player1\\game.cfg"))
        assertEquals("paths that name nobody stay", "PROTON_LOG_DIR=/tmp %command%", MbReportPayload.launchOptions("PROTON_LOG_DIR=/tmp %command%"))
    }

    @Test fun aSnapshotResultCarriesItsLaunchOptions() {
        val text = """{"v":"1","d":"2026-11-13","base":"","fam":[],"dev":[],"games":[{"i":"hades","n":"Hades","a":1145360,
            "r":[{"d":"s10","r":"playable","e":"own_test","s":"owner","t":"2026-11-13","S":{"proton":"P","lo":"A=1 %command%"}},
                 {"d":"s11","r":"playable","e":"own_test","s":"owner","t":"2026-11-13","S":{"proton":"P"}}]}],"recent":[]}"""
        val r = Snapshot.parse(text).games.single().results
        assertEquals("A=1 %command%", r[0].settings!!.launch)
        assertNull(r[1].settings!!.launch)
    }
}
