package com.droiddeck.launcher.session

import com.droiddeck.launcher.runtime.LinuxRuntime
import java.io.File
import java.util.TimeZone
import java.util.zip.ZipFile
import org.json.JSONObject
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

/*
 * The session card's app part (11-20: "don't the logs collect enough to know what fixed or
 * ruined what?"). The bridge's report knows its own processes, switches and perf phases; what only the app has at Send logs:
 * the app build, the Proton and launch options each game ran with and how it ended (session.log), the driver's own GPU fault
 * lines (app.log: logcat) counted by FAMILY (the status value: WRITE ...3c1 vs READ ...2c0/2c1/2c3, PATTERN 11-20: mixing the
 * two hid a result) and by the game's phase, and state that changes without a build change (the game's own settings files, the
 * Components state). The zip's malibridge-report.json gets a 'card_app' object and report.md a 'Session card (app)' section.
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class SessionCardSendTest {
    private val app get() = RuntimeEnvironment.getApplication()
    private val made = ArrayList<File>()
    private var tz: TimeZone? = null

    @Before fun utc() { tz = TimeZone.getDefault(); TimeZone.setDefault(TimeZone.getTimeZone("UTC")) }

    @After fun clean() {
        tz?.let { TimeZone.setDefault(it) }
        SessionLogShare.clear(app)
        made.forEach { it.deleteRecursively() }
    }

    private fun session(name: String) = File(LinuxRuntime.logDir(app), name).apply { mkdirs(); made += this }

    // 2026-11-20 09:55:00 UTC: the server's start; the game connects at +80 s, first frame +100 s, loading to +220 s, gameplay
    // from +220 s, exit +400 s
    private val started = 1795168500L

    private fun fixture(): File {
        val dir = session("2026-11-20-04-steam")
        File(dir, "malibridge-report.json").writeText(
            """{"malibridge_report": 1, "final": true, "seconds": 900.0, "started": $started, "card_version": 1,
            | "processes": [
            |  {"pid": 14209, "name": "BatmanOrigins.exe", "comm": "BatmanOrigins.e", "key": "steam209000", "app": "209000",
            |   "alive": false, "t_connect": 80.0, "t_device": 82.0, "t_first_frame": 100.0, "t_exit": 400.0, "frames": 9000,
            |   "card": {"switches": [], "pcache_kb_loaded": 0, "windows": 30, "first_gameplay_s": 220.0,
            |    "phases": {"loading": [{"from_s": 100.0, "to_s": 220.0, "windows": 12, "fps_p50": 9.0, "gpu_mhz_p50": 338}],
            |     "loading_spans": 1, "gameplay": {"windows": 18, "fps_p50": 33.0, "fps_p10": 20.0, "gpu_mhz_p50": 900}}}}
            | ]}""".trimMargin())
        File(dir, "malibridge-report.md").writeText("# MaliBridge report\n\n## Session card\n\n| process | x |\n|---|---|\n| a | b |\n\n" +
            "## Summary: 0 issues\n\nNothing to report.\n")
        File(dir, "device.txt").writeText("DroidDeck session report\n\nApp\n---\nVersion                 0.5.6-test (5060)\n" +
            "App build               local clean · int/t80-app at 1234567 (source 1234567abc)\n")
        File(dir, "session.log").writeText(
            "droiddeck-game-env: launch header: app 209000 | Proton Proton Experimental (ARM64) (1794497176 experimental-11.0-20261112-arm64) " +
                "| exe BatmanOrigins.exe | launch options: -dx11 | app settings for this game: FEX_TSOENABLED=0\n" +
                "droiddeck-steam-compat: app 209000 (Batman: Arkham Origins): closed 320 s after its start, after showing frames, on " +
                "droiddeck-proton-arm64; exit code 0 (status 0: a game that ends itself and a game that is killed both end with 0 here); " +
                "Wine/Proton said why: The game showed an error box: \"Pure virtual function being called\"\n")
        File(dir, "app.log").writeText(listOf(
            // start phase (+90 s): one suppressed loss (MTK, needs_reinitialization)
            "11-20 09:56:30.100 12151 14679 I libvkbridge_server.so: [MTK_SUPPRESS_DEVICE_LOST] broadcast_queues_reinitialize by vkGetEventStatus",
            "11-20 09:56:30.101 12151 14679 I libvkbridge_server.so: [MTK_SUPPRESS_DEVICE_LOST] m_num_queues =1, vkqueue[0] = 0xb4, tag as needs_reinitialization",
            // loading (+120 s): one WRITE fault from the driver, and the app's relay of the same lines (not counted twice)
            "11-20 09:57:00.002 12151 20964 W mali    : ==>[WARN] Received a GROUP_ERROR_FATAL error on group(0)",
            "11-20 09:57:00.002 12151 20964 W mali    : ==>[WARN] sideband(0x7ffc00101000), status(0x250003c1)",
            "11-20 09:57:00.010 22098 12152 I VkBridge: ==>[WARN] Received a GROUP_ERROR_FATAL error on group(0)",
            "11-20 09:57:00.010 22098 12152 I VkBridge: ==>[WARN] sideband(0x7ffc00101000), status(0x250003c1)",
            // gameplay (+240 s, +250 s): two READ faults at the same sideband value
            "11-20 09:59:00.002 12151 20964 W mali    : ==>[WARN] Received a GROUP_ERROR_FATAL error on group(0)",
            "11-20 09:59:00.002 12151 20964 W mali    : ==>[WARN] sideband(0x7ffc00230480), status(0x290002c0)",
            "11-20 09:59:10.002 12151 20964 W mali    : ==>[WARN] Received a GROUP_ERROR_FATAL error on group(0)",
            "11-20 09:59:10.002 12151 20964 W mali    : ==>[WARN] sideband(0x7ffc00230480), status(0x250002c1)",
            // after the game ended (+600 s): outside any game
            "11-20 10:05:00.000 12151 20969 I libvkbridge_server.so: [MTK_SUPPRESS_DEVICE_LOST] broadcast_queues_reinitialize by wait_for_fences",
            "11-20 10:05:01.000 22098 22098 D InsetsController: unrelated",
        ).joinToString("\n", postfix = "\n"))
        // the game's own settings files (install dir + prefix Documents) and the Components state, as they are at Send logs
        val steam = File(LinuxRuntime.rootDir(app), "root/.local/share/Steam/steamapps").apply { mkdirs(); made += this }
        File(steam, "appmanifest_209000.acf").writeText("\"AppState\"\n{\n\t\"appid\"\t\t\"209000\"\n\t\"installdir\"\t\t\"Batman Arkham Origins\"\n}\n")
        File(steam, "common/Batman Arkham Origins").apply { mkdirs() }.resolve("config.ini").writeText("[Video]\nWidth=1280\n")
        File(steam, "compatdata/209000/pfx/drive_c/users/steamuser/Documents/My Games/WB Games/Batman Arkham Origins")
            .apply { mkdirs() }.resolve("UserEngine.ini").writeText("[Engine]\nx=1\n")
        File(dir, "games/20261120-095623-m0r5_qdc-209000").apply { mkdirs() }.resolve("launch.txt").writeText(
            "app: 209000\nexe: /x/BatmanOrigins.exe\nHOME=/root\nVKD3D_CONFIG=no_suspend_resume\nDXVK_HDR=0\n")
        File(app.filesDir, "components").apply { mkdirs(); made += this }.resolve("state.json").writeText("{\"vkd3d\":\"original\"}\n")
        return dir
    }

    @Test fun theZipsReportJsonCarriesTheAppCard() {
        val dir = fixture()
        val entries = ZipFile(SessionLogShare.zipFolder(app, dir)!!).use { z ->
            z.entries().toList().associate { e -> e.name to z.getInputStream(e).bufferedReader().readText() }
        }
        val json = JSONObject(entries.getValue("${dir.name}/malibridge-report.json"))
        assertEquals("the server's own fields stay", 1795168500L, json.getLong("started"))
        val card = json.optJSONObject("card_app")
        assertNotNull("no card_app in the sent report.json", card)
        card!!
        assertEquals(1, card.getInt("card_app_version"))
        assertTrue(card.toString(), card.getJSONObject("app").getString("version").startsWith("0.5.6-test (5060)"))
        assertTrue(card.toString(), card.getJSONObject("app").getString("build").contains("int/t80-app at 1234567"))

        // driver lines only (the relay copies are not counted again); counters named
        val t = card.getJSONObject("faults_total")
        assertEquals(t.toString(), 3, t.getInt("GROUP_ERROR_FATAL"))
        assertEquals("counted as lines (the grep -c counter of every STATE line)", 3, t.getInt("MTK_SUPPRESS_DEVICE_LOST"))
        assertEquals(t.toString(), 1, t.getInt("needs_reinitialization"))
        assertEquals(t.toString(), 0, t.getInt("DEVICE_LOST_not_MTK"))
        val fam = card.getJSONObject("fault_families")
        assertEquals(fam.toString(), 1, fam.getInt("WRITE"))
        assertEquals(fam.toString(), 2, fam.getInt("READ"))
        assertEquals(fam.toString(), 0, fam.getInt("other"))
        val top = fam.getJSONArray("top_sideband").getJSONObject(0)
        assertEquals("0x7ffc00230480", top.getString("value"))
        assertEquals(2, top.getInt("n"))
        assertEquals("READ", top.getString("family"))

        // per launch: Proton, launch options, how it ended, settings files hashed
        val l = card.getJSONArray("launches").getJSONObject(0)
        assertEquals("209000", l.getString("app"))
        assertEquals("BatmanOrigins.exe", l.getString("exe"))
        assertTrue(l.toString(), l.getString("proton").startsWith("Proton Experimental (ARM64)"))
        assertEquals("-dx11", l.getString("launch_options"))
        assertEquals(320, l.getInt("closed_after_s"))
        assertTrue(l.toString(), l.getBoolean("frames"))
        assertTrue(l.toString(), l.getString("exit").startsWith("exit code 0"))
        assertTrue(l.toString(), l.getString("why").contains("Pure virtual"))
        val files = l.getJSONArray("settings_files")
        val paths = (0 until files.length()).map { files.getJSONObject(it).getString("path") }
        assertTrue(paths.toString(), paths.any { it.endsWith("Batman Arkham Origins/config.ini") })
        assertTrue(paths.toString(), paths.any { it.endsWith("UserEngine.ini") })
        assertTrue(files.toString(), (0 until files.length()).all { files.getJSONObject(it).getString("md5").length == 16 })

        // per game process and phase (the server card's phases): start / loading / gameplay; outside any game
        val p = card.getJSONArray("processes").getJSONObject(0)
        assertEquals(14209, p.getInt("pid"))
        val ph = p.getJSONObject("faults_by_phase")
        assertEquals(ph.toString(), 2, ph.getJSONObject("start").getInt("MTK_SUPPRESS_DEVICE_LOST"))
        assertEquals(ph.toString(), 1, ph.getJSONObject("loading").getInt("WRITE"))
        assertEquals(ph.toString(), 1, ph.getJSONObject("loading").getInt("GROUP_ERROR_FATAL"))
        assertEquals(ph.toString(), 2, ph.getJSONObject("gameplay").getInt("READ"))
        assertEquals(ph.toString(), 0, ph.getJSONObject("gameplay").optInt("WRITE", 0))
        assertEquals(card.toString(), 1, card.getJSONObject("faults_outside_games").getInt("MTK_SUPPRESS_DEVICE_LOST"))

        // 16 hex digits: a 32-hex word would be taken for a web API key by the Send-logs scrubber
        assertEquals(16, card.getJSONObject("state").getString("components_state_md5").length)
        assertEquals("no_suspend_resume", l.getJSONObject("game_env").getString("VKD3D_CONFIG"))
        assertTrue(l.toString(), !l.getJSONObject("game_env").has("HOME"))

        val md = entries.getValue("${dir.name}/malibridge-report.md")
        assertTrue(md, md.contains("## Session card (app)"))
        assertTrue(md, md.contains("WRITE 1, READ 2"))
        assertTrue(md, md.indexOf("## Session card (app)") < md.indexOf("## Summary"))
    }

    @Test fun aReportWithoutProcessesStillGetsTheAppBuildAndTotals() {
        val dir = fixture()
        File(dir, "malibridge-report.json").writeText("""{"malibridge_report": 1, "started": $started, "processes": []}""")
        val entries = ZipFile(SessionLogShare.zipFolder(app, dir)!!).use { z ->
            z.entries().toList().associate { e -> e.name to z.getInputStream(e).bufferedReader().readText() }
        }
        val card = JSONObject(entries.getValue("${dir.name}/malibridge-report.json")).getJSONObject("card_app")
        assertEquals(3, card.getJSONObject("faults_total").getInt("GROUP_ERROR_FATAL"))
        assertEquals(0, card.getJSONArray("processes").length())
        // with no game process every fault is outside the games
        assertEquals(3, card.getJSONObject("faults_outside_games").getInt("GROUP_ERROR_FATAL"))
    }
}
