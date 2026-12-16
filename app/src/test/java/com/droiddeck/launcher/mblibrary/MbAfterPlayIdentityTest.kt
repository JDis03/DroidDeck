package com.droiddeck.launcher.mblibrary

import com.droiddeck.launcher.frontend.Library
import java.io.File
import java.nio.file.Files
import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment

/** The game's identity recorded at launch, the sheet for non-Steam games, and the session-ended flag surviving a killed app. */
@RunWith(RobolectricTestRunner::class)
class MbAfterPlayIdentityTest {
    private val snap = Snapshot.parse(
        """{"v":"v","d":"2026-11-12","base":"","fam":[],"dev":[],"games":[
          {"i":"hades","n":"Hades","a":1145360},
          {"i":"the-witcher-3-wild-hunt","n":"The Witcher 3: Wild Hunt","a":292030}],"recent":[]}""",
    )
    private val frames = "pid=4242 comm=witcher3.exe presents=36000 fps_p50=41.0 t_first=10.0 t_last=900.0 hitch100=2 hitch1000=0 fps_seconds=<10:0,10-20:1,20-30:4,30-45:600,45-60:280,60+:5"

    private fun sessionDir(events: String): File = Files.createTempDirectory("sess").toFile().apply {
        File(this, "vkbridge-frames-4242.txt").writeText(frames + "\n")
        File(this, "events.jsonl").writeText(events)
    }

    private val gog = Library.SteamGame(appId = -12345, name = "The Witcher 3: Wild Hunt", art = null, library = Library.ADDED, source = "gog", storeId = "1207664663")

    @Test fun identityOfAnAddedGameNamesItAndFindsTheCatalogId() {
        val id = MbLaunchIdentity.of(gog, snap, now = 5L)
        assertEquals("The Witcher 3: Wild Hunt", id.name)
        assertEquals("gog", id.source)
        assertEquals("1207664663", id.storeId)
        assertNull(id.steamAppId)
        assertEquals("the-witcher-3-wild-hunt", id.catalogId)
        val steam = MbLaunchIdentity.of(Library.SteamGame(1145360, "Hades", null, "/sdcard/steam"), null, 5L)
        assertEquals(1145360, steam.steamAppId)
        assertEquals("steam", steam.source)
        assertNull(steam.catalogId)
    }

    @Test fun identityEventRoundTripsThroughEventsJsonl() {
        val id = MbLaunchIdentity.of(gog, snap, 7L)
        val line = JSONObject().put("event", MbLaunchIdentity.EVENT).apply { id.fields().forEach { (k, v) -> put(k, v ?: JSONObject.NULL) } }
        val back = MbLaunchIdentity.lastIn("""{"event":"session.created"}""" + "\n" + line + "\n")
        assertNotNull(back)
        assertEquals("The Witcher 3: Wild Hunt", back!!.name)
        assertEquals("the-witcher-3-wild-hunt", back.catalogId)
    }

    @Test fun pendingIdentityIsTakenOnceAndOnlyWhenFresh() {
        val dir = Files.createTempDirectory("lib").toFile()
        MbLaunchIdentity.save(dir, MbLaunchIdentity.of(gog, snap, 1_000L))
        assertNull(MbLaunchIdentity.takeFresh(dir, now = 1_000L + MbLaunchIdentity.FRESH_MS + 1))
        MbLaunchIdentity.save(dir, MbLaunchIdentity.of(gog, snap, 1_000L))
        assertNotNull(MbLaunchIdentity.takeFresh(dir, now = 2_000L))
        assertNull(MbLaunchIdentity.takeFresh(dir, now = 2_000L))
    }

    @Test fun nonSteamGameWithACatalogIdGetsTheSheet() {
        val id = MbLaunchIdentity.of(gog, null, 7L)
        val line = JSONObject().put("event", MbLaunchIdentity.EVENT).apply { id.fields().forEach { (k, v) -> put(k, v ?: JSONObject.NULL) } }
        val found = MbAfterPlay.resolve(sessionDir("$line\n"), steamGames = listOf(gog), snap = snap)
        assertNotNull(found)
        assertEquals("The Witcher 3: Wild Hunt", found!!.game.name)
        assertEquals("the-witcher-3-wild-hunt", found.game.catalogId)
        assertEquals("gog", found.game.source)
        assertEquals(41.0, found.measured.fpsP50, 0.01)
    }

    @Test fun steamGameStillResolvesFromTheFocusedApp() {
        val hades = Library.SteamGame(1145360, "Hades", null, "/sdcard/steam")
        val f = MbAfterPlay.resolve(sessionDir("""{"event":"x","focusedApp":1145360}""" + "\n"), listOf(hades), snap)
        assertEquals("hades", f!!.game.catalogId)
        assertEquals(1145360, f.game.steamAppId)
    }

    @Test fun noIdentityAndNoSteamGameMeansNoSheet() {
        assertNull(MbAfterPlay.resolve(sessionDir("""{"event":"session.created"}""" + "\n"), emptyList(), snap))
    }

    @Test fun modeComesFromTheSessionReport() {
        assertEquals("performance", MbAfterPlay.modeIn("Mode: performance - native paths where verified\n# MaliBridge session report"))
        assertEquals("safe", MbAfterPlay.modeIn("Mode: safe (the default) - emulations stay on"))
        assertNull(MbAfterPlay.modeIn("no mode line"))
    }

    @Test fun sessionEndedFlagSurvivesProcessDeath() {
        val ctx = RuntimeEnvironment.getApplication()
        val dir = Files.createTempDirectory("sess").toFile()
        MbAfterPlayFlag(ctx).mark(dir, now = 100L)
        // a new process: a fresh object reads what the old one wrote
        val again = MbAfterPlayFlag(ctx)
        assertEquals(dir.path, again.take(now = 200L))
        assertNull(MbAfterPlayFlag(ctx).take(now = 300L))
    }

    @Test fun staleSessionEndedFlagIsDropped() {
        val ctx = RuntimeEnvironment.getApplication()
        MbAfterPlayFlag(ctx).mark(Files.createTempDirectory("sess").toFile(), now = 0L)
        assertNull(MbAfterPlayFlag(ctx).take(now = MbAfterPlayFlag.MAX_AGE_MS + 1))
    }
}
