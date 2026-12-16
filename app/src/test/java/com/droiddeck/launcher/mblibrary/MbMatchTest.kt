package com.droiddeck.launcher.mblibrary

import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner

@RunWith(RobolectricTestRunner::class)
class MbMatchTest {
    private val fam = listOf(
        Family("immortalis-g720-r44", "Immortalis-G720", 44, null, "G720 r44+"),
        Family("mali-g615", "Mali-G615", null, null, "Mali-G615"),
        Family("immortalis-g925", "Immortalis-G925", null, null, "G925"),
    )
    private val s10 = Device("samsung-galaxy-tab-s10-plus", "Samsung Galaxy Tab S10+", "Immortalis-G720", 12, "r44p1", "immortalis-g720-r44")
    private val pixel = Device("google-pixel-9", "Google Pixel 9", "Mali-G715", 7, "r48p0", null)
    private val g615dev = Device("mi", "Xiaomi phone (G615 MC2)", "Mali-G615", 2, null, "mali-g615")

    private fun r(device: String, rating: String?, lo: Double? = null, hi: Double? = lo, ev: String = "player", src: String = "player_report", date: String = "2026-11-01", menu: Boolean = false, note: String = "", custom: CustomDevice? = null) =
        Result(device, rating, lo, hi, false, menu, ev, src, date, null, note, custom, null)

    private fun game(id: String, vararg rs: Result, appId: Int? = id.hashCode() and 0xFFFF) = Game(id, appId, id.replaceFirstChar { it.uppercase() }, listOf("Action"), 2020, null, null, rs.toList())
    private val myS10 = MyDevice(s10.id, "immortalis-g720-r44", s10.name, "Immortalis-G720", "r44p1")

    @Test fun gpuNamesPort() {
        assertEquals("Immortalis-G720" to 12, MbMatch.parseGpu("Mali-G720-Immortalis MC12"))
        assertEquals("Immortalis-G925" to 12, MbMatch.parseGpu("Immortalis-G925 MC12"))
        assertEquals("Mali-G57" to 2, MbMatch.parseGpu("Mali-G57 MC2"))
        assertEquals("Adreno 750" to null, MbMatch.parseGpu("Adreno (TM) 750"))
        assertEquals("Mali-G1-Ultra" to 12, MbMatch.parseGpu("Mali-G1-Ultra MC12"))
        assertNull(MbMatch.parseGpu("nonsense"))
    }

    @Test fun driversPort() {
        assertEquals("r44p1", MbMatch.parseDriver("v1.r44p1-01eac0.abc123"))
        assertEquals("r38", MbMatch.parseDriver("driver r38"))
        assertNull(MbMatch.parseDriver("1.2.3"))
    }

    @Test fun familiesPort() {
        assertEquals("immortalis-g720-r44", MbMatch.familyFor("Immortalis-G720", "r44p1", fam))
        assertNull(MbMatch.familyFor("Immortalis-G720", "r38p1", fam))
        assertNull(MbMatch.familyFor("Immortalis-G720", null, fam))
        assertEquals("mali-g615", MbMatch.familyFor("Mali-G615", null, fam))
        assertEquals("adreno-750", MbMatch.familyFor("Adreno 750", null, fam))
    }

    @Test fun deviceMatching() {
        val list = listOf(s10, pixel, g615dev)
        assertEquals(s10.id, MbMatch.matchDevice("SM-X826B", "Immortalis-G720", list)?.id)
        assertEquals(s10.id, MbMatch.matchDevice("Galaxy Tab S10+", "Immortalis-G720", list)?.id)
        assertEquals(pixel.id, MbMatch.matchDevice("Pixel 9", "Mali-G715", list)?.id)
        assertNull("different GPU is not my device", MbMatch.matchDevice("Pixel 9", "Mali-G68", list))
        assertNull(MbMatch.matchDevice("SM-X999", null, list))
    }

    @Test fun badgesFollowTheSitesOrder() {
        val snap = Snapshot("", "", fam, listOf(s10, g615dev), emptyList(), emptyList())
        val own = game("own", r(s10.id, "excellent", 60.0, 62.0), r("mi", "playable", 30.0))
        assertEquals(Badge.YOURS, MbMatch.view(own, snap, myS10).badge)
        val similarOther = Device("oth", "Other G720", "Immortalis-G720", 12, "r44p1", "immortalis-g720-r44")
        val snap2 = Snapshot("", "", fam, listOf(s10, g615dev, similarOther), emptyList(), emptyList())
        val sim = game("sim", r("oth", "playable", 30.0))
        val viewSim = MbMatch.view(sim, snap2, myS10)
        assertEquals(Badge.SIMILAR, viewSim.badge)
        assertEquals("oth", viewSim.best?.deviceId)
        val elsewhere = game("else", r("mi", "excellent", 90.0))
        assertEquals(Badge.ELSEWHERE, MbMatch.view(elsewhere, snap2, myS10).badge)
        assertEquals(Badge.UNTESTED, MbMatch.view(game("none"), snap2, myS10).badge)
        val customFam = game("cus", r("custom:x", "playable", 40.0, custom = CustomDevice("X", "Immortalis-G720", "immortalis-g720-r44", "r48p0")))
        assertEquals(Badge.SIMILAR, MbMatch.view(customFam, snap2, myS10).badge)
    }

    @Test fun bestResultUsesSiteOrder() {
        val a = r("d", "playable", 30.0)
        val b = r("d", null, 50.0)
        val c = r("d", "kinda_playable", 25.0)
        assertEquals("unrated 50 fps ranks with very playable", b, MbMatch.bestResult(listOf(a, b, c)))
        val old = r("d", "excellent", 90.0, src = "owner_test", date = "2026-10-01")
        val newOwner = r("d", "playable", 40.0, src = "owner_test", date = "2026-11-01")
        assertEquals("a newer owner test replaces the old one", newOwner, MbMatch.bestResult(listOf(old, newOwner)))
        val evLo = r("d", "playable", 40.0, ev = "player")
        val evHi = r("d", "playable", 40.0, ev = "verified")
        assertEquals("evidence breaks a tie", evHi, MbMatch.bestResult(listOf(evLo, evHi)))
    }

    @Test fun sortOrdersAndFilters() {
        val snap = Snapshot("", "", fam, listOf(s10, g615dev, Device("oth", "Oth", "Immortalis-G720", 12, "r44p1", "immortalis-g720-r44")), emptyList(), emptyList())
        val games = listOf(
            game("b-mine", r(s10.id, "playable", 40.0, date = "2026-10-01")),
            game("a-mine", r(s10.id, "excellent", 90.0, date = "2026-11-05"), r(s10.id, "excellent", 88.0)),
            game("c-sim", r("oth", "excellent", 120.0, date = "2026-11-07"), r("mi", "playable", 30.0)),
            game("d-else", r("mi", "excellent", 200.0, date = "2026-11-08"), r("mi", "excellent", 190.0), r("mi", "excellent", 180.0)),
            game("e-none"),
            game("f-menu", r(s10.id, null, 70.0, menu = true)),
        )
        val views = games.map { MbMatch.view(it, snap, myS10) }
        fun ids(v: List<GameView>) = v.map { it.game.id }
        assertEquals(listOf("a-mine", "b-mine", "f-menu", "c-sim", "d-else", "e-none"), ids(MbMatch.sort(views, Sort.BEST)))
        assertEquals(listOf("c-sim", "a-mine", "b-mine", "f-menu", "d-else", "e-none"), ids(MbMatch.sort(views, Sort.FPS)))
        assertEquals(listOf("d-else", "c-sim", "a-mine", "f-menu", "b-mine", "e-none"), ids(MbMatch.sort(views, Sort.NEW)))
        assertEquals("d-else", ids(MbMatch.sort(views, Sort.MOST)).first())
        assertEquals(listOf("a-mine", "b-mine", "c-sim", "d-else", "e-none", "f-menu"), ids(MbMatch.sort(views, Sort.AZ)))
        // 60+: your device or similar GPU, midpoint >= 60; menu figures and other GPUs never count.
        assertEquals(setOf("a-mine", "c-sim"), ids(MbMatch.filter(views, Filter.F60, "", emptySet(), emptySet())).toSet())
        assertEquals(setOf("a-mine", "b-mine", "c-sim", "f-menu"), ids(MbMatch.filter(views, Filter.WORKS, "", emptySet(), emptySet())).toSet())
        assertEquals(setOf("d-else", "e-none"), ids(MbMatch.filter(views, Filter.UNTESTED, "", emptySet(), emptySet())).toSet())
        assertEquals(listOf("c-sim"), ids(MbMatch.filter(views, Filter.ALL, "c-sim", emptySet(), emptySet())))
        val want = MbMatch.filter(views, Filter.WANT, "", emptySet(), setOf("e-none"))
        assertEquals(listOf("e-none"), ids(want))
        val a = games[1].appId!!
        assertEquals(listOf("a-mine"), ids(MbMatch.filter(views, Filter.MINE, "", setOf(a), emptySet())))
    }

    @Test fun measuredScoreComesFirst() {
        // Dark Souls III on a G925 tablet (build 368): steady 27.6 fps = 4 + 1 = 5; RE2 49.2 fps = 7
        val ds3 = Snapshot.parse("""{"v":"x","d":"2026-11-15","fam":[],"dev":[],"recent":[],"games":[{"i":"g","n":"G","r":[{"d":"d","t":"2026-11-13","s":"owner_test","l":27.6,"h":27.6,"k":5},{"d":"d","t":"2026-11-12","s":"owner_test","l":49.2,"h":49.2,"k":7}]}]}""")
        assertEquals(5, MbMatch.score(ds3.games[0].results[0]))
        assertEquals(7, MbMatch.score(ds3.games[0].results[1]))
        assertEquals("no k: the fps rule", 4, MbMatch.score(r("d", null, 27.6)))
        val bad = Snapshot.parse("""{"v":"x","d":"2026-11-15","fam":[],"dev":[],"recent":[],"games":[{"i":"g","n":"G","r":[{"d":"d","t":"2026-11-13","l":27.6,"h":27.6,"k":11}]}]}""")
        assertEquals("out of range k is ignored", 4, MbMatch.score(bad.games[0].results[0]))
    }

    @Test fun scoreFromRatingOrFps() {
        assertEquals(10, MbMatch.score(r("d", "excellent")))
        assertEquals(8, MbMatch.score(r("d", "very_playable")))
        assertEquals(6, MbMatch.score(r("d", "playable", 20.0)))
        assertEquals(4, MbMatch.score(r("d", "kinda_playable")))
        assertEquals(2, MbMatch.score(r("d", "barely_runs")))
        assertEquals(1, MbMatch.score(r("d", "menu_only")))
        assertEquals(1, MbMatch.score(r("d", "doesnt_run")))
        assertEquals(9, MbMatch.score(r("d", null, 100.0, 120.0)))
        assertEquals(8, MbMatch.score(r("d", null, 55.0, 65.0)))
        assertEquals(7, MbMatch.score(r("d", null, 45.0)))
        assertEquals(6, MbMatch.score(r("d", null, 30.0, 40.0)))
        assertEquals(4, MbMatch.score(r("d", null, 20.0)))
        assertEquals(3, MbMatch.score(r("d", null, 10.0, 12.0)))
        assertEquals(2, MbMatch.score(r("d", null, 5.0)))
        assertNull("no rating and no fps", MbMatch.score(r("d", null)))
        assertNull("menu fps is no score", MbMatch.score(r("d", null, 60.0, menu = true)))
        assertEquals(3, MbMatch.scoreBand(10)); assertEquals(2, MbMatch.scoreBand(6)); assertEquals(1, MbMatch.scoreBand(5)); assertEquals(0, MbMatch.scoreBand(2)); assertEquals(-1, MbMatch.scoreBand(1))
    }

    private val asset get() = File("src/main/assets/malibridge-library/snapshot.json").readText()

    @Test fun snapshotParsesAndIsClean() {
        val snap = Snapshot.parse(asset)
        // floors, not exact counts: the snapshot is regenerated from the site for every APK (11-12: 301 games, 331 results)
        assertTrue(snap.games.size.toString(), snap.games.size >= 301)
        assertTrue(snap.games.sumOf { it.results.size } >= 331)
        assertEquals(MbSyncConfig.SCHEMA, snap.schema)
        assertTrue(snap.recent.isNotEmpty())
        val text = asset.lowercase()
        assertFalse("canary device left", text.contains("lumora") || text.contains("korvex"))
        val banned = Regex("panvk|pan vk|turnip|venus|bannerlator|winlator", RegexOption.IGNORE_CASE)
        assertFalse("outside driver named in a note", snap.games.any { g -> g.results.any { banned.containsMatchIn(it.note) } })
        // the whole file, not only notes (build_snapshot.py ALLOW: real game names)
        assertFalse("outside driver named anywhere", Regex("panvk|pan vk|turnip|winlator|bannerlator|gamehub|gamenative|freedreno|panfrost", RegexOption.IGNORE_CASE).containsMatchIn(asset.replace("Black Mesa", "")))
        assertTrue("every kept result is a MaliBridge route", snap.games.all { g -> g.results.all { it.evidence in setOf("verified", "owner", "player") } })
        assertTrue(snap.games.first { it.id == "hades" }.results.size >= 2)
    }

    @Test fun matchesWhatTheSiteShowsForSameDevice() {
        val snap = Snapshot.parse(asset)
        val s10 = MyDevice("samsung-galaxy-tab-s10-plus", "immortalis-g720-r44", "Samsung Galaxy Tab S10+", "Immortalis-G720", "r44p1")
        val portal = MbMatch.view(snap.games.first { it.id == "portal" }, snap, s10)
        assertEquals(Badge.YOURS, portal.badge)
        // The S10+'s own best Portal run (11-15: the measured 64.6 fps run, score 9, replaced the README's 63 fps row)
        assertTrue(portal.best?.fpsMin!! >= 60.0)
        assertTrue((MbMatch.score(portal.best) ?: 0) >= 8)
        // Hades has a result on the S10+ (excellent, no fps) so the card stays on this device, not the S11's 110-128.
        val hades = MbMatch.view(snap.games.first { it.id == "hades" }, snap, s10)
        assertEquals(Badge.YOURS, hades.badge)
        assertEquals("excellent", hades.best?.rating)
        // Same game, a device that is not in the catalog but has the same GPU family: similar GPU.
        val phone = MyDevice(null, "immortalis-g720-r44", "Unknown", "Immortalis-G720", "r44p1")
        assertEquals(Badge.SIMILAR, MbMatch.view(snap.games.first { it.id == "hades" }, snap, phone).badge)
        // No family when the driver is unknown: the site shows "other GPU", not a guess.
        val noDriver = MyDevice(null, MbMatch.familyFor("Immortalis-G720", null, snap.families), "x", "Immortalis-G720", null)
        assertNull(noDriver.familyId)
        assertEquals(Badge.ELSEWHERE, MbMatch.view(snap.games.first { it.id == "hades" }, snap, noDriver).badge)
    }

    @Test fun myDeviceUsesLiveGpuAndDriver() {
        val snap = Snapshot.parse(asset)
        val me = MbMatch.myDevice("SM-X826B", emptyList(), "Mali-G720-Immortalis MC12", "v1.r44p1-01eac0.0", snap)
        assertEquals("samsung-galaxy-tab-s10-plus", me.deviceId)
        assertEquals("immortalis-g720-r44", me.familyId)
        assertNotNull(me.gpu)
    }

    // Nearest-GPU-tier fallback: with no row from this device or its GPU family, the card's score comes
    // from the device whose GPU is nearest in strength, not from the strongest chip anywhere (a G68 MC4 phone was shown a G925's 90 fps).
    private val g925dev = Device("g925phone", "G925 phone", "Immortalis-G925", 12, "r51p0", "immortalis-g925")
    private val g57dev = Device("g57phone", "G57 phone", "Mali-G57", 3, "r32p1", null)
    private val g720other = Device("g720tab", "Other G720", "Immortalis-G720", 12, "r49p1", null)
    private val tierSnap = Snapshot("", "", fam, listOf(s10, g925dev, g57dev, g720other), emptyList(), emptyList())
    private val tierGame = game("tier", r("g925phone", "excellent", 90.0), r("g57phone", "playable", 30.0), r("g720tab", "very_playable", 60.0))

    @Test fun nearestTierElsewhere() {
        val me = MbMatch.myDevice("SM-A346E", emptyList(), "Mali-G68 MC4", "r38p1", tierSnap)
        val v = MbMatch.view(tierGame, tierSnap, me)
        assertEquals(Badge.ELSEWHERE, v.badge)
        assertEquals("the nearest GPU (G57 MC3) gives the score, not the G925", "g57phone", v.best?.deviceId)
        assertEquals("nearest first in the list", "g57phone", v.listed.first().deviceId)
        assertEquals("every result is still listed", 3, v.listed.size)
    }

    @Test fun unknownGpuKeepsBestOverall() {
        val me = MbMatch.myDevice("Phone X", emptyList(), "Adreno (TM) 999", null, tierSnap)
        assertEquals("g925phone", MbMatch.view(tierGame, tierSnap, me).best?.deviceId)
    }

    @Test fun equalDistanceTakesBetterPerformance() {
        val a = Device("a", "A", "Mali-G57", 3, null, null)
        val b = Device("b", "B", "Mali-G57", 3, null, null)
        val snap = Snapshot("", "", fam, listOf(a, b), emptyList(), emptyList())
        val g = game("eq", r("a", "playable", 30.0), r("b", "very_playable", 45.0))
        val me = MbMatch.myDevice("SM-A346E", emptyList(), "Mali-G68 MC4", "r38p1", snap)
        assertEquals("b", MbMatch.view(g, snap, me).best?.deviceId)
    }

    // The Pixel 10's GPU reads "PowerVR D-Series DXT-48-1536 MC1" (our Pixel's server log); the catalog names it "PowerVR DXT-48-1536".
    // Unparsed, a Pixel 10 got no SIMILAR rows (its own family's) and no nearest tier.
    private val pixel10 = Device("google-pixel-10", "Google Pixel 10", "PowerVR DXT-48-1536", null, null, "powervr-dxt-48-1536")
    private val g715dev = Device("g715phone", "G715 phone", "Mali-G715", 7, null, null)

    @Test fun pixel10GpuNameParses() {
        assertEquals("PowerVR DXT-48-1536" to null, MbMatch.parseGpu("PowerVR D-Series DXT-48-1536 MC1"))
        assertEquals("powervr-dxt-48-1536", MbMatch.myDevice("Pixel 10 Pro XL", emptyList(), "PowerVR D-Series DXT-48-1536 MC1", null,
            Snapshot("", "", fam, listOf(pixel10), emptyList(), emptyList())).familyId)
    }

    @Test fun pixel10GetsItsFamilyAndTheNearestTier() {
        val snap = Snapshot("", "", fam, listOf(pixel10, g925dev, g57dev, g715dev), emptyList(), emptyList())
        val me = MbMatch.myDevice("Pixel 10 Pro XL", emptyList(), "PowerVR D-Series DXT-48-1536 MC1", null, snap)
        assertEquals(Badge.SIMILAR, MbMatch.view(game("p", r("google-pixel-10", "playable", 30.0), r("g925phone", "excellent", 90.0)), snap, me).badge)
        val v = MbMatch.view(game("q", r("g925phone", "excellent", 90.0), r("g57phone", "playable", 30.0), r("g715phone", "very_playable", 50.0)), snap, me)
        assertEquals(Badge.ELSEWHERE, v.badge)
        assertEquals("a G715 MC7 is nearest to the Pixel 10's PowerVR", "g715phone", v.best?.deviceId)
    }

    @Test fun everyCatalogGpuHasAStrength() {
        for (g in listOf("Immortalis-G925", "Mali-G1-Ultra", "Mali-G2-Ultra-NX", "Mali-G52", "Xclipse 530", "Xclipse 540", "Xclipse 940", "PowerVR DXT-48-1536"))
            assertNotNull(g, MbGpuClass.strength(g, null))
    }

    // 11-16: on the Pixel 10, GRIS's SIMILAR card had only its family's row with no rating or fps, and the S10+/Ultra numbers
    // release showed were gone. A number-less family card now carries the closest scored row from the other GPUs, and lists them after.
    @Test fun numberlessFamilyCardKeepsTheClosestNumbers() {
        val snap = Snapshot("", "", fam, listOf(pixel10, g925dev, g720other), emptyList(), emptyList())
        val me = MbMatch.myDevice("Pixel 10 Pro XL", emptyList(), "PowerVR D-Series DXT-48-1536 MC1", null, snap)
        val gris = game("gris", r("google-pixel-10", null, ev = "verified"), r("g925phone", "excellent", 119.0), r("g720tab", "excellent", 105.0))
        val v = MbMatch.view(gris, snap, me)
        assertEquals(Badge.SIMILAR, v.badge)
        assertEquals("closest scored row = the nearer G720 MC12", "g720tab", (prop(v, "closest") as Result?)?.deviceId)
        assertEquals("Other G720", prop(v, "closestName"))
        assertEquals(listOf("google-pixel-10", "g720tab", "g925phone"), v.listed.map { it.deviceId })
        val scored = game("scored", r("google-pixel-10", "playable", 30.0), r("g925phone", "excellent", 119.0))
        assertNull("a family row with numbers needs no extra line", prop(MbMatch.view(scored, snap, me), "closest"))
    }

    /** Reads a GameView property by name (red on a build that does not have it yet: null). */
    private fun prop(v: Any, name: String): Any? =
        v.javaClass.methods.firstOrNull { it.name == "get" + name.replaceFirstChar { c -> c.uppercase() } && it.parameterCount == 0 }?.invoke(v)
}
