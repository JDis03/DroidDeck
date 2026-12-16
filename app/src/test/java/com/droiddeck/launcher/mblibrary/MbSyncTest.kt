package com.droiddeck.launcher.mblibrary

import java.io.File
import java.io.IOException
import java.net.SocketTimeoutException
import java.nio.file.Files
import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner

/** The Library tab's read sync: which copy is used, the conditional GET, the visible state and the log lines. */
@RunWith(RobolectricTestRunner::class)
class MbSyncTest {
    private fun snapText(v: String, d: String, games: Int, schema: Int? = null, sync: Boolean? = null): String {
        val g = (1..games).joinToString(",") { """{"i":"g$it","n":"Game $it","a":$it}""" }
        val extra = (schema?.let { ""","schema":$it""" } ?: "") + (sync?.let { ""","sync":$it""" } ?: "")
        return """{"v":"$v","d":"$d","base":"","fam":[],"dev":[],"games":[$g],"recent":[]$extra}"""
    }

    private class FakeHttp(var status: Int = 200, var body: String = "", var fail: IOException? = null) : MbHttp {
        val gets = mutableListOf<Pair<String, Map<String, String>>>()
        val posts = mutableListOf<Triple<String, Map<String, String>, String>>()
        override fun get(url: String, headers: Map<String, String>): MbHttpResponse {
            gets += url to headers
            fail?.let { throw it }
            return MbHttpResponse(status, body)
        }
        override fun post(url: String, headers: Map<String, String>, json: String): MbHttpResponse {
            posts += Triple(url, headers, json)
            fail?.let { throw it }
            return MbHttpResponse(status, body)
        }
    }

    private val dir: File = Files.createTempDirectory("mbsync").toFile()
    private val log = File(dir, "tools/library-sync.json")
    private var now = 1_800_000_000_000L
    private fun sync(http: MbHttp) = MbLibrarySync(dir, log, http) { now }
    private val bundled = Snapshot.parse(snapText("b1", "2026-11-06T00:00:00Z", 10))

    // ---- which copy is used ----

    @Test fun newestValidCopyWins() {
        val r = MbSnapshotSource.pick(snapText("b1", "2026-11-06", 10), snapText("s2", "2026-11-12", 10))
        assertEquals(SnapFrom.DOWNLOADED, r.from)
        assertEquals("s2", r.snapshot!!.version)
    }

    @Test fun olderDownloadedCopyLosesToANewerApk() {
        val r = MbSnapshotSource.pick(snapText("b2", "2026-11-20", 10), snapText("s1", "2026-11-12", 10))
        assertEquals(SnapFrom.BUNDLED, r.from)
        assertEquals("b2", r.snapshot!!.version)
    }

    @Test fun sameDayDownloadedCopyWins() {
        // the server's v adds approved reports to the same site data: same d, more rows
        val r = MbSnapshotSource.pick(snapText("b1", "2026-11-12", 10), snapText("b1.1762900000", "2026-11-12", 10))
        assertEquals(SnapFrom.DOWNLOADED, r.from)
    }

    @Test fun newApkWithTheSameDayBeatsAnOlderDownload() {
        // downloaded over bundled b1; the new APK carries b2 with the same "d"
        val r = MbSnapshotSource.pick(snapText("b2", "2026-11-06", 10), snapText("b1.177", "2026-11-06", 10), downloadedOver = "b1")
        assertEquals(SnapFrom.BUNDLED, r.from)
        val same = MbSnapshotSource.pick(snapText("b2", "2026-11-06", 10), snapText("b2.177", "2026-11-06", 10), downloadedOver = "b2")
        assertEquals(SnapFrom.DOWNLOADED, same.from)
    }

    @Test fun corruptDownloadedCopyFallsBackAndSaysWhy() {
        val r = MbSnapshotSource.pick(snapText("b1", "2026-11-06", 10), "{not json")
        assertEquals(SnapFrom.BUNDLED, r.from)
        assertTrue(r.problems.joinToString(), r.problems.any { it.startsWith("downloaded copy") })
    }

    @Test fun bothCopiesBrokenIsAnErrorNotLoading() {
        val r = MbSnapshotSource.pick("", null)
        assertNull(r.snapshot)
        assertTrue(r.problems.isNotEmpty())
        assertEquals(MbPageState.ERROR, MbPageState.of(r.snapshot, device = null, error = r.problems.first()))
        assertEquals(MbPageState.LOADING, MbPageState.of(null, null, null))
        assertEquals(MbPageState.ERROR, MbPageState.of(Snapshot.parse(snapText("e", "2026-11-06", 0)), null, null))
    }

    // ---- the check ----

    @Test fun okWritesTheNewCopyAtomicallyAndLogs() {
        val http = FakeHttp(200, snapText("s2", "2026-11-12", 10))
        val r = sync(http).check(bundled, bundledGames = 10, online = true, sessionRunning = false, force = false, headers = mapOf("X-MB-Version" to "0.5.6"))
        assertEquals(SyncKind.UPDATED, r.kind)
        assertEquals("s2", r.snapshot!!.version)
        assertEquals("s2", Snapshot.parse(File(dir, MbSnapshotSource.FILE).readText()).version)
        assertFalse(File(dir, MbSnapshotSource.FILE + ".part").exists())
        assertEquals("", File(dir, MbSnapshotSource.FOR_FILE).readText())
        assertEquals("\"b1\"", http.gets.single().second["If-None-Match"])
        assertEquals(MbSyncConfig.LIBRARY_URL, http.gets.single().first)
        assertTrue(r.line, r.line.startsWith("library sync: 200 v=s2 games=10 bytes="))
        val checks = JSONObject(log.readText()).getJSONArray("checks")
        assertEquals(1, checks.length())
        assertEquals(r.line, checks.getJSONObject(0).getString("line"))
    }

    @Test fun notModifiedChangesNothing() {
        val http = FakeHttp(304, "")
        val r = sync(http).check(bundled, 10, online = true, sessionRunning = false, force = false, headers = emptyMap())
        assertEquals(SyncKind.NOT_MODIFIED, r.kind)
        assertNull(r.snapshot)
        assertFalse(File(dir, MbSnapshotSource.FILE).exists())
        assertTrue(r.line.startsWith("library sync: 304"))
        assertEquals(MbStatusKind.UPDATED, sync(http).status(SnapFrom.BUNDLED, bundled).kind)
    }

    @Test fun serverErrorTimeoutAndOfflineGiveTheirVisibleStateAndLine() {
        val e500 = sync(FakeHttp(503, "")).check(bundled, 10, true, false, false, emptyMap())
        assertEquals(SyncKind.FAILED, e500.kind)
        assertEquals("HTTP 503", e500.detail)
        assertTrue(e500.line.startsWith("library sync: failed: HTTP 503"))
        assertEquals(MbStatusKind.FAILED, sync(FakeHttp()).status(SnapFrom.BUNDLED, bundled).kind)
        assertEquals("HTTP 503", sync(FakeHttp()).status(SnapFrom.BUNDLED, bundled).detail)

        now += MbSyncConfig.CHECK_EVERY_MS
        val timeout = sync(FakeHttp(fail = SocketTimeoutException("read timed out"))).check(bundled, 10, true, false, false, emptyMap())
        assertEquals(SyncKind.FAILED, timeout.kind)
        assertEquals("timeout", timeout.detail)

        now += MbSyncConfig.CHECK_EVERY_MS
        val http = FakeHttp()
        val off = sync(http).check(bundled, 10, online = false, sessionRunning = false, force = false, headers = emptyMap())
        assertEquals(SyncKind.OFFLINE, off.kind)
        assertTrue(http.gets.isEmpty())
        assertEquals(MbStatusKind.OFFLINE, sync(http).status(SnapFrom.BUNDLED, bundled).kind)
        assertEquals(3, JSONObject(log.readText()).getJSONArray("checks").length())
    }

    @Test fun neverWhileAGameRunsEvenWhenForced() {
        val http = FakeHttp(200, snapText("s2", "2026-11-12", 10))
        val r = sync(http).check(bundled, 10, online = true, sessionRunning = true, force = true, headers = emptyMap())
        assertEquals(SyncKind.SKIPPED, r.kind)
        assertTrue(http.gets.isEmpty())
    }

    @Test fun sixHourGateAndCheckNow() {
        val http = FakeHttp(304, "")
        sync(http).check(bundled, 10, true, false, false, emptyMap())
        now += MbSyncConfig.CHECK_EVERY_MS - 60_000
        assertEquals(SyncKind.SKIPPED, sync(http).check(bundled, 10, true, false, false, emptyMap()).kind)
        assertEquals(1, http.gets.size)
        assertEquals(SyncKind.NOT_MODIFIED, sync(http).check(bundled, 10, true, false, force = true, headers = emptyMap()).kind)
        now += MbSyncConfig.CHECK_EVERY_MS + 1
        assertEquals(SyncKind.NOT_MODIFIED, sync(http).check(bundled, 10, true, false, false, emptyMap()).kind)
        assertEquals(3, http.gets.size)
    }

    @Test fun failedCheckRetriesSoonerThanSixHours() {
        sync(FakeHttp(502, "")).check(bundled, 10, true, false, false, emptyMap())
        now += MbSyncConfig.RETRY_AFTER_FAIL_MS + 1
        val http = FakeHttp(304, "")
        assertEquals(SyncKind.NOT_MODIFIED, sync(http).check(bundled, 10, true, false, false, emptyMap()).kind)
    }

    @Test fun tooFewGamesIsRefusedAndTheGoodCopyStays() {
        File(dir, MbSnapshotSource.FILE).writeText(snapText("good", "2026-11-10", 10))
        val r = sync(FakeHttp(200, snapText("bad", "2026-11-12", 7))).check(bundled, 10, true, false, false, emptyMap())
        assertEquals(SyncKind.FAILED, r.kind)
        assertTrue(r.detail, r.detail.contains("7"))
        assertEquals("good", Snapshot.parse(File(dir, MbSnapshotSource.FILE).readText()).version)
    }

    @Test fun brokenBodyNeverReplacesTheCopy() {
        File(dir, MbSnapshotSource.FILE).writeText(snapText("good", "2026-11-10", 10))
        val r = sync(FakeHttp(200, "{\"v\":\"x\",\"games\":")).check(bundled, 10, true, false, false, emptyMap())
        assertEquals(SyncKind.FAILED, r.kind)
        assertEquals("good", Snapshot.parse(File(dir, MbSnapshotSource.FILE).readText()).version)
    }

    @Test fun newerSchemaKeepsTheCopyAndAsksForAnUpdate() {
        val r = sync(FakeHttp(200, snapText("s9", "2026-11-12", 10, schema = MbSyncConfig.SCHEMA + 1))).check(bundled, 10, true, false, false, emptyMap())
        assertEquals(SyncKind.NEWER_SCHEMA, r.kind)
        assertFalse(File(dir, MbSnapshotSource.FILE).exists())
        assertEquals(MbStatusKind.NEWER_APP, sync(FakeHttp()).status(SnapFrom.BUNDLED, bundled).kind)
    }

    @Test fun serverCanPauseChecks() {
        val r = sync(FakeHttp(200, """{"schema":1,"sync":false}""")).check(bundled, 10, true, false, false, emptyMap())
        assertEquals(SyncKind.PAUSED, r.kind)
        now += MbSyncConfig.CHECK_EVERY_MS + 1
        val http = FakeHttp(304, "")
        assertEquals(SyncKind.SKIPPED, sync(http).check(bundled, 10, true, false, false, emptyMap()).kind)
        assertTrue(http.gets.isEmpty())
        assertEquals(MbStatusKind.BUNDLED, sync(http).status(SnapFrom.BUNDLED, bundled).kind)
    }

    @Test fun reportStatesGoNextToTheChecks() {
        sync(FakeHttp(304, "")).check(bundled, 10, true, false, false, emptyMap())
        sync(FakeHttp()).writeReports(org.json.JSONArray().put(JSONObject().put("id", "abcd1234").put("state", "WAITING")))
        val o = JSONObject(log.readText())
        assertEquals(1, o.getJSONArray("checks").length())
        assertEquals("WAITING", o.getJSONArray("reports").getJSONObject(0).getString("state"))
        sync(FakeHttp(304, "")).check(bundled, 10, true, false, force = true, headers = emptyMap())
        assertEquals("reports kept by the next check", 1, JSONObject(log.readText()).getJSONArray("reports").length())
    }

    @Test fun logKeepsTheLastTen() {
        repeat(12) {
            sync(FakeHttp(304, "")).check(bundled, 10, true, false, force = true, headers = emptyMap())
            now += 1000
        }
        assertEquals(10, JSONObject(log.readText()).getJSONArray("checks").length())
    }

    @Test fun theBuiltInCopyInUseNeverSaysUpdatedToday() {
        // DEV56 E11: a good check downloaded s2, then that file went bad; the tab fell back to the built-in copy and still said "Updated today"
        sync(FakeHttp(200, snapText("s2", "2026-11-12", 10))).check(bundled, 10, true, false, false, emptyMap())
        File(dir, MbSnapshotSource.FILE).writeText("broken")
        val st = sync(FakeHttp()).status(SnapFrom.BUNDLED, bundled)
        assertEquals(MbStatusKind.BUNDLED, st.kind)
        assertEquals("2026-11-06", st.dataDate)
        // the copy the last check confirmed is the one in use: that is up to date
        assertEquals(MbStatusKind.UPDATED, sync(FakeHttp()).status(SnapFrom.DOWNLOADED, Snapshot.parse(snapText("s2", "2026-11-12", 10))).kind)
    }

    @Test fun aCheckThatConfirmedTheBuiltInCopySaysUpdated() {
        sync(FakeHttp(304, "")).check(bundled, 10, true, false, false, emptyMap())
        assertEquals(MbStatusKind.UPDATED, sync(FakeHttp()).status(SnapFrom.BUNDLED, bundled).kind)
        // a newer APK brings a newer built-in copy than the one the last check confirmed: not "updated" until the next check
        val newer = Snapshot.parse(snapText("b2", "2026-11-13", 10))
        assertEquals(MbStatusKind.BUNDLED, sync(FakeHttp()).status(SnapFrom.BUNDLED, newer).kind)
    }

    @Test fun bundledCopyNeverCheckedShowsTheBundledLine() {
        val st = sync(FakeHttp()).status(SnapFrom.BUNDLED, bundled)
        assertEquals(MbStatusKind.BUNDLED, st.kind)
        assertEquals("2026-11-06", st.dataDate)
        assertNotNull(st)
    }

    @Test fun snapshotSchemaIsReadAndDefaultsToOne() {
        assertEquals(1, bundled.schema)
        assertEquals(2, Snapshot.parse(snapText("x", "d", 1, schema = 2)).schema)
    }
}
