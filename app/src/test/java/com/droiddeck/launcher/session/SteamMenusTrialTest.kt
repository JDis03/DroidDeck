package com.droiddeck.launcher.session

import com.droiddeck.launcher.session.SessionPrefs.STEAM_MENUS_AUTO
import com.droiddeck.launcher.session.SessionPrefs.STEAM_MENUS_GPU
import com.droiddeck.launcher.session.SessionPrefs.STEAM_MENUS_SOFTWARE
import com.droiddeck.launcher.session.SteamMenusTrial.Kind
import com.droiddeck.launcher.session.SteamMenusTrial.Outcome
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * Since 11-24: Steam's menus on the GPU are tried on every older Mali, not only
 * where a proof row exists (G57 r39+, G68 r49+). An older Mali without a row and without a stored result for its exact
 * (GPU, Vulkan driver_version) starts the menus on the GPU as a trial; a crash of Steam's browser GPU process or a picture that
 * stays one colour moves that (GPU, driver) to software for good, two trial sessions that drew right store 'gpu'. A new driver
 * is a new key, so a new trial. An unreadable driver cannot be keyed and keeps software. Setup's pick still wins.
 */
class SteamMenusTrialTest {
    private val unproven = listOf("Mali-G52 MC2" to "26.0.0", "Mali-G76 MC4" to "32.1.0", "Mali-G57 MC2" to "38.1.0",
        "Mali-G610 MC4" to "38.1.0", "Mali-G68 MC4" to "39.0.0", "Mali-G77 MC9" to "54.1.0", "Mali-G31 MP2" to "29.0.0")

    @Test
    fun anOlderMaliWithoutAProofRowTriesTheGpu() {
        for ((device, driver) in unproven) {
            assertEquals("$device $driver", null, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, device, driver))
            val plan = SessionPrefs.steamMenusPlan(STEAM_MENUS_AUTO, device, driver, null)
            assertTrue("$device $driver", plan.trial)
            assertEquals("older Mali without a proof row for this driver: trying the GPU on it (trial 1 of 2; a crash or a blank picture moves it to software)",
                plan.rule)
        }
    }

    @Test
    fun theSecondTrialSessionSaysSo() {
        val plan = SessionPrefs.steamMenusPlan(STEAM_MENUS_AUTO, "Mali-G52 MC2", "26.0.0", "trial|1")
        assertTrue(plan.trial)
        assertNull(plan.gpu)
        assertTrue(plan.rule, plan.rule.contains("trial 2 of 2"))
    }

    @Test
    fun aDriverThatFailedKeepsSoftwareAndOneThatPassedKeepsTheGpu() {
        val soft = SessionPrefs.steamMenusPlan(STEAM_MENUS_AUTO, "Mali-G76 MC4", "32.1.0", "software|the menus drew nothing|2026-11-24")
        assertEquals(false, soft.gpu)
        assertFalse(soft.trial)
        assertEquals("older Mali, this driver failed the GPU menus trial: the menus drew nothing (2026-11-24)", soft.rule)
        val gpu = SessionPrefs.steamMenusPlan(STEAM_MENUS_AUTO, "Mali-G76 MC4", "32.1.0", "gpu|2026-11-24")
        assertNull(gpu.gpu)
        assertFalse(gpu.trial)
        assertEquals("older Mali, this driver passed the GPU menus trial (2026-11-24)", gpu.rule)
    }

    @Test
    fun anUnreadableDriverKeepsSoftwareWithoutATrial() {
        for (driver in listOf(null, "garbage", "")) {
            assertEquals(false, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G52 MC2", driver))
            assertFalse(SessionPrefs.steamMenusPlan(STEAM_MENUS_AUTO, "Mali-G52 MC2", driver, null).trial)
        }
        assertNull(SteamMenusTrial.key("Mali-G52 MC2", null))
        assertNull(SteamMenusTrial.key("Mali-G52 MC2", "garbage"))
    }

    @Test
    fun provenRowsSetupPicksAndOtherGpusNeedNoTrial() {
        assertFalse(SessionPrefs.steamMenusPlan(STEAM_MENUS_AUTO, "Mali-G57 MC2", "54.1.0", null).trial)
        assertNull(SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "Mali-G57 MC2", "54.1.0"))
        assertFalse(SessionPrefs.steamMenusPlan(STEAM_MENUS_AUTO, "Mali-G68 MC4", "49.1.0", null).trial)
        assertFalse(SessionPrefs.steamMenusPlan(STEAM_MENUS_AUTO, "Mali-G720-Immortalis MC12", "44.1.0", null).trial)
        assertEquals(true, SessionPrefs.steamMenusPlan(STEAM_MENUS_GPU, "Mali-G52 MC2", "26.0.0", "software|x|d").gpu)
        assertFalse(SessionPrefs.steamMenusPlan(STEAM_MENUS_GPU, "Mali-G52 MC2", "26.0.0", null).trial)
        assertEquals(false, SessionPrefs.steamMenusPlan(STEAM_MENUS_SOFTWARE, "Mali-G52 MC2", "26.0.0", "gpu|d").gpu)
        assertFalse(SessionPrefs.steamMenusPlan(STEAM_MENUS_SOFTWARE, "Mali-G52 MC2", "26.0.0", null).trial)
        assertEquals(false, SessionPrefs.steamMenusOnGpu(STEAM_MENUS_AUTO, "PowerVR C-Series CXTP-48-1536", "1.0.0"))
    }

    @Test
    fun aNewDriverIsANewKey() {
        assertEquals("Mali-G57 MC2|38.1.0", SteamMenusTrial.key("Mali-G57 MC2", "38.1.0"))
        assertNotEquals(SteamMenusTrial.key("Mali-G57 MC2", "38.1.0"), SteamMenusTrial.key("Mali-G57 MC2", "39.0.0"))
    }

    @Test
    fun twoGoodTrialSessionsStoreGpuAndOneFailureStoresSoftware() {
        val d = "2026-11-24"
        val none = SteamMenusTrial.parse(null)
        assertEquals(Kind.NONE, none.kind)
        val one = SteamMenusTrial.after(none, Outcome.PASS, d)
        assertEquals("trial|1", SteamMenusTrial.format(one))
        assertEquals("gpu|$d", SteamMenusTrial.format(SteamMenusTrial.after(one, Outcome.PASS, d)))
        assertEquals("software|the browser's GPU process crashed|$d", SteamMenusTrial.format(SteamMenusTrial.after(one, Outcome.CRASH, d)))
        assertEquals("software|the menus drew nothing|$d", SteamMenusTrial.format(SteamMenusTrial.after(none, Outcome.BLANK, d)))
        assertEquals("trial|1", SteamMenusTrial.format(SteamMenusTrial.after(one, Outcome.INCONCLUSIVE, d)))
        assertEquals(Kind.NONE, SteamMenusTrial.after(none, Outcome.INCONCLUSIVE, d).kind)
        // a stored result is never changed by a session (no trial runs on it)
        assertEquals("gpu|$d", SteamMenusTrial.format(SteamMenusTrial.after(SteamMenusTrial.parse("gpu|$d"), Outcome.CRASH, "x")))
        // a damaged value reads as no result: a new trial, never the GPU without one
        assertEquals(Kind.NONE, SteamMenusTrial.parse("gpu").kind)
        assertEquals(Kind.NONE, SteamMenusTrial.parse("trial|x").kind)
    }

    @Test
    fun theTrialFileGivesTheOutcome() {
        val k = "Mali-G52 MC2|26.0.0"
        val o = SteamMenusTrial::outcome
        assertEquals(Outcome.PASS, o(listOf("key $k", "gpu", "picture ok"), k))
        assertEquals(Outcome.CRASH, o(listOf("key $k", "gpu", "picture ok", "crash"), k))
        assertEquals(Outcome.BLANK, o(listOf("key $k", "gpu", "picture blank"), k))
        assertEquals(Outcome.CRASH, o(listOf("key $k", "gpu", "crash"), k))
        // the GPU was not what drew the menus (low RAM, the session's own fallback), or no picture of Steam was taken
        assertEquals(Outcome.INCONCLUSIVE, o(listOf("key $k", "skipped software", "picture ok"), k))
        assertEquals(Outcome.INCONCLUSIVE, o(listOf("key $k", "gpu"), k))
        assertEquals(Outcome.INCONCLUSIVE, o(listOf("key $k", "picture ok"), k))
        // another driver's file
        assertEquals(Outcome.INCONCLUSIVE, o(listOf("key Mali-G52 MC2|27.0.0", "gpu", "picture blank"), k))
        assertEquals(Outcome.INCONCLUSIVE, o(emptyList(), k))
    }

    @Test
    fun aOneColourPictureIsBlankAndSteamsHomeIsNot() {
        val w = 320
        val h = 180
        val black = IntArray(w * h) { 0xFF000000.toInt() }
        assertTrue(SteamMenusTrial.uniform(black))
        // near-black noise (a dark gradient of a few levels) is still one colour
        assertTrue(SteamMenusTrial.uniform(IntArray(w * h) { 0xFF000000.toInt() or ((it % 6) * 0x010101) }))
        // only the cursor drawn
        val cursor = black.copyOf()
        for (y in 80 until 112) for (x in 150 until 166) cursor[y * w + x] = 0xFFFFFFFF.toInt()
        assertTrue(SteamMenusTrial.uniform(cursor))
        // Steam's home: a dark background with tiles, a clock and a logo
        val home = IntArray(w * h) { 0xFF1B2838.toInt() }
        for (t in 0 until 5) for (y in 60 until 140) for (x in 10 + t * 62 until 60 + t * 62) home[y * w + x] = 0xFF66C0F4.toInt() - t * 0x101010
        for (y in 5 until 15) for (x in 280 until 315) home[y * w + x] = 0xFFFFFFFF.toInt()
        assertFalse(SteamMenusTrial.uniform(home))
        // Steam's start logo on black (a small share of the screen) is not blank either
        val logo = black.copyOf()
        for (y in 70 until 110) for (x in 140 until 180) logo[y * w + x] = 0xFFC7D5E0.toInt()
        assertFalse(SteamMenusTrial.uniform(logo))
        assertFalse(SteamMenusTrial.uniform(IntArray(0)))
    }

    @Test
    fun thePictureCheckNeedsTwoBlankCopiesTwentySecondsApart() {
        val c = MenusPictureCheck()
        assertFalse(c.due(0, steamShown = true))
        assertFalse(c.due(19_000, steamShown = true))
        assertTrue(c.due(20_000, steamShown = true))
        assertEquals(MenusPictureCheck.Verdict.PENDING, c.result(20_000, uniform = true))
        assertFalse(c.due(30_000, steamShown = true))
        assertTrue(c.due(40_000, steamShown = true))
        assertEquals(MenusPictureCheck.Verdict.BLANK, c.result(40_000, uniform = true))
        assertFalse(c.due(60_000, steamShown = true))
    }

    @Test
    fun oneRightPictureIsAPassAndAGameOrNoSteamTakesNoCopy() {
        val ok = MenusPictureCheck()
        assertFalse(ok.due(0, steamShown = false))
        assertFalse(ok.due(30_000, steamShown = false))
        ok.due(30_000, steamShown = true)
        assertFalse(ok.due(45_000, steamShown = true))
        assertTrue(ok.due(50_000, steamShown = true))
        assertEquals(MenusPictureCheck.Verdict.PENDING, ok.result(50_000, uniform = true))
        assertFalse(ok.due(80_000, steamShown = false))
        // back on Steam (after a game): 10 s on screen before a copy, so a switch-over frame is never read
        assertFalse(ok.due(85_000, steamShown = true))
        assertTrue(ok.due(95_000, steamShown = true))
        assertEquals(MenusPictureCheck.Verdict.OK, ok.result(95_000, uniform = false))
        assertFalse(ok.due(200_000, steamShown = true))
        // Steam never shown long enough: no verdict, so the trial session counts for nothing
        val never = MenusPictureCheck()
        never.due(0, steamShown = true)
        assertEquals(MenusPictureCheck.Verdict.GAVE_UP, never.verdictAt(MenusPictureCheck.GIVE_UP_MS + 1))
    }
}
