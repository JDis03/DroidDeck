package com.droiddeck.launcher.mblibrary

import java.io.File
import java.io.IOException
import java.nio.file.Files
import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner

/** The after-play report: what it carries and how the outbox sends it. */
@RunWith(RobolectricTestRunner::class)
class MbReportsTest {
    private class FakeHttp(var status: Int = 201, var body: String = "{}", var fail: IOException? = null) : MbHttp {
        val posts = mutableListOf<Triple<String, Map<String, String>, String>>()
        override fun get(url: String, headers: Map<String, String>) = throw UnsupportedOperationException()
        override fun post(url: String, headers: Map<String, String>, json: String): MbHttpResponse {
            posts += Triple(url, headers, json)
            fail?.let { throw it }
            return MbHttpResponse(status, body)
        }
    }

    private val measured = MbAfterPlay.Measured("game.exe", 9000, 47.6, 615.0, 3, intArrayOf(0, 1, 5, 40, 500, 60))
    private val device = ReportDevice("samsung-galaxy-tab-s10-plus", "samsung SM-X820", "Immortalis-G720", "r44p1")
    private fun payload(
        game: ReportGame = ReportGame("hades", 1145360, "Hades", "steam"), note: String = "fine", code: String? = null,
        proton: String? = "Proton 9.0", mode: String? = "performance",
    ) = MbReportPayload.build("id-1", game, device, "v0.5.6", measured, 8, note, proton, mode, code)

    // ---- the payload ----

    @Test fun payloadHasExactlyTheFieldsTheInfoTextNames() {
        // the site's wire format (11-12)
        val p = payload(code = "ML-T001")
        assertEquals(setOf("id", "game", "device", "measured", "score", "settings", "note", "proof"), p.keys().asSequence().toSet())
        assertEquals("id-1", p.getString("id"))
        assertEquals(setOf("id", "name", "appid"), p.getJSONObject("game").keys().asSequence().toSet())
        assertEquals("hades", p.getJSONObject("game").getString("id"))
        assertEquals(1145360, p.getJSONObject("game").getInt("appid"))
        assertEquals(setOf("model", "id", "gpuModel", "driver"), p.getJSONObject("device").keys().asSequence().toSet())
        assertEquals("samsung SM-X820", p.getJSONObject("device").getString("model"))
        assertEquals(setOf("proton", "mode", "resolution", "launchOptions"), p.getJSONObject("settings").keys().asSequence().toSet())
        assertEquals("performance", p.getJSONObject("settings").getString("mode"))
        assertEquals("Proton 9.0", p.getJSONObject("settings").getString("proton"))
        assertTrue("resolution is not known to the app: sent as null", p.getJSONObject("settings").isNull("resolution"))
        assertEquals("ML-T001", p.getJSONObject("proof").getString("sendlogs"))
        assertEquals(setOf("fpsP50", "seconds", "hitches", "buckets"), p.getJSONObject("measured").keys().asSequence().toSet())
        assertEquals(47.6, p.getJSONObject("measured").getDouble("fpsP50"), 0.01)
        assertEquals(615, p.getJSONObject("measured").getInt("seconds"))
        assertEquals(500, p.getJSONObject("measured").getJSONArray("buckets").getInt(4))
        assertEquals(8, p.getInt("score"))
        assertTrue(p.toString().length < 4096)
    }

    @Test fun noSteamNameNoInstallIdNoPersonalFields() {
        val text = payload().toString()
        for (banned in listOf("steamName", "account", "persona", "install", "user", "email")) assertFalse(banned, text.contains(banned, ignoreCase = true))
    }

    @Test fun noteIsCleanedAndCapped() {
        val raw = "line1\nline2 @everyone [link](x) `code` <b>" + "x".repeat(600)
        val n = payload(note = raw).getString("note")
        assertTrue(n.length <= 500)
        assertFalse(n.contains('\n'))
        assertFalse(n.contains("@everyone"))
        for (c in "`*_~|<>[]") assertFalse("$c in $n", n.contains(c))
    }

    @Test fun gameIdsForCatalogSteamAndOtherGames() {
        assertEquals("hades", MbReportPayload.gameId(ReportGame("hades", 1145360, "Hades", "steam")))
        assertEquals("steam-570", MbReportPayload.gameId(ReportGame(null, 570, "Dota 2", "steam")))
        assertEquals("custom-the-witcher-3-wild-hunt", MbReportPayload.gameId(ReportGame(null, null, "The Witcher 3: Wild Hunt", "gog")))
        // a catalog game keeps no name (the site's checkReport drops it); outside games keep it for the queue
        assertEquals("Hades", payload().getJSONObject("game").getString("name"))
        assertEquals("steam-570", payload(game = ReportGame(null, 570, "Dota 2", "steam")).getJSONObject("game").getString("id"))
        assertTrue(payload(game = ReportGame(null, null, "Some GOG game", "gog")).getJSONObject("game").isNull("appid"))
    }

    @Test fun noProtonOrModeIsSentAsNull() {
        val st = payload(proton = null, mode = "turbo").getJSONObject("settings")
        assertTrue(st.isNull("proton"))
        assertTrue(st.isNull("mode"))
    }

    // ---- the outbox ----

    private val dir: File = Files.createTempDirectory("mbout").toFile()
    private var now = 1_800_000_000_000L
    private fun outbox() = MbOutbox(File(dir, "outbox.json")) { now }
    private val pending: (Long) -> LogProof = { LogProof.Pending }

    @Test fun queuedOfflineThenSentOnline() {
        val http = FakeHttp()
        val e = outbox().add(payload(), waitForLog = false)
        outbox().flush(http, emptyMap(), online = false, logProof = pending)
        assertTrue(http.posts.isEmpty())
        assertEquals(OutState.WAITING, outbox().entries().single().state)
        assertEquals(1, outbox().waitingCount())
        outbox().flush(http, mapOf("X-MB-Version" to "v0.5.6"), online = true, logProof = pending)
        assertEquals(MbSyncConfig.REPORT_URL, http.posts.single().first)
        assertEquals("application/json", http.posts.single().second["Content-Type"])
        assertEquals(e.id, JSONObject(http.posts.single().third).getString("id"))
        assertEquals(OutState.SENT, outbox().entries().single().state)
        assertEquals(0, outbox().waitingCount())
    }

    @Test fun refusedIsNotRetriedAndKeepsTheReason() {
        val http = FakeHttp(400, """{"error":"invalid","fields":["game"]}""")
        outbox().add(payload(), false)
        outbox().flush(http, emptyMap(), true, pending)
        val e = outbox().entries().single()
        assertEquals(OutState.REFUSED, e.state)
        assertTrue(e.lastError!!, e.lastError!!.contains("400") && e.lastError!!.contains("invalid") && e.lastError!!.contains("game"))
        now += 48 * 3600_000L
        outbox().flush(http, emptyMap(), true, pending)
        assertEquals(1, http.posts.size)
    }

    @Test fun serverErrorsRetryWithBackoff() {
        val http = FakeHttp(503)
        outbox().add(payload(), false)
        outbox().flush(http, emptyMap(), true, pending)
        assertEquals(1, http.posts.size)
        assertEquals(OutState.WAITING, outbox().entries().single().state)
        now += 30 * 60_000L
        outbox().flush(http, emptyMap(), true, pending)
        assertEquals("not before 1 h", 1, http.posts.size)
        now += 31 * 60_000L
        outbox().flush(http, emptyMap(), true, pending)
        assertEquals(2, http.posts.size)
        now += 3600_000L * 5
        outbox().flush(http, emptyMap(), true, pending)
        assertEquals("second wait is 6 h", 2, http.posts.size)
        now += 3600_000L + 1
        http.fail = IOException("reset")
        outbox().flush(http, emptyMap(), true, pending)
        assertEquals(3, http.posts.size)
        assertEquals(3, outbox().entries().single().attempts)
        http.fail = null; http.status = 201
        now += 24 * 3600_000L + 1
        outbox().flush(http, emptyMap(), true, pending)
        assertEquals(OutState.SENT, outbox().entries().single().state)
    }

    @Test fun duplicateIdCountsAsSentAndTheIdIsStable() {
        val http = FakeHttp(200, """{"id":"x","status":"pending","duplicate":true}""")
        val e = outbox().add(payload(), false)
        outbox().flush(http, emptyMap(), true, pending)
        assertEquals(OutState.SENT, outbox().entries().single().state)
        assertEquals(e.id, outbox().entries().single().id)
        assertNotEquals(e.id, outbox().add(payload(), false).id)
    }

    @Test fun waitsForTheLogCodeThenSendsWithIt() {
        val http = FakeHttp()
        outbox().add(payload(), waitForLog = true)
        outbox().flush(http, emptyMap(), true, pending)
        assertTrue(http.posts.isEmpty())
        assertEquals(OutState.WAITING_FOR_LOG, outbox().entries().single().state)
        outbox().flush(http, emptyMap(), true) { LogProof.Code("ML-AB12") }
        assertEquals("ML-AB12", JSONObject(http.posts.single().third).getJSONObject("proof").getString("sendlogs"))
        assertEquals(OutState.SENT, outbox().entries().single().state)
    }

    @Test fun failedLogUploadSendsWithoutProofAndSaysSo() {
        val http = FakeHttp()
        outbox().add(payload(), waitForLog = true)
        outbox().flush(http, emptyMap(), true) { LogProof.Failed }
        val sent = JSONObject(http.posts.single().third)
        assertFalse(sent.getJSONObject("proof").has("sendlogs"))
        assertEquals("fine", sent.getString("note"))
        assertTrue(outbox().entries().single().proofNote!!.contains("log upload failed"))
    }

    @Test fun logThatNeverCameSendsWithoutProofAfterThirtyMinutes() {
        val http = FakeHttp()
        outbox().add(payload(), waitForLog = true)
        now += 29 * 60_000L
        outbox().flush(http, emptyMap(), true, pending)
        assertTrue(http.posts.isEmpty())
        now += 2 * 60_000L
        outbox().flush(http, emptyMap(), true, pending)
        assertEquals(1, http.posts.size)
    }

    @Test fun capsTwentyAndThirtyDaysWithAVisibleCount() {
        val http = FakeHttp()
        outbox().add(payload(), false)
        now += 31 * 86_400_000L
        outbox().flush(http, emptyMap(), online = false, logProof = pending)
        assertEquals(0, outbox().entries().size)
        assertEquals(1, outbox().dropped())
        outbox().clearDropped()
        assertEquals(0, outbox().dropped())
        repeat(25) { outbox().add(payload(), false); now += 1000 }
        assertEquals(20, outbox().entries().size)
        assertEquals(5, outbox().dropped())
    }

    @Test fun sentOnesGoFirstWhenOverTwenty() {
        val http = FakeHttp()
        repeat(5) { outbox().add(payload(), false); now += 1000 }
        outbox().flush(http, emptyMap(), true, pending)
        repeat(17) { outbox().add(payload(), false); now += 1000 }
        assertEquals(20, outbox().entries().size)
        assertEquals(0, outbox().dropped())
        assertEquals(17, outbox().waitingCount())
    }

    @Test fun brokenOutboxFileIsKeptAsideNotSwallowed() {
        File(dir, "outbox.json").writeText("{broken")
        val o = outbox()
        assertEquals(0, o.entries().size)
        assertTrue(o.problem!!, o.problem!!.isNotEmpty())
        assertTrue(dir.listFiles()!!.any { it.name.startsWith("outbox.json.bad") })
    }
}
