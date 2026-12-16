package com.droiddeck.launcher.session

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

/** droiddeck-env's VKBRIDGE_ lines reach the bridge server's override file (GTAV-STUTTER-20261104: a player could not run a BC arm). */
class BridgeEnvPassthroughTest {
    @get:Rule val tmp = TemporaryFolder()

    private fun playerEnv(text: String) = File(tmp.root, "droiddeck-env").apply { writeText(text) }
    private val override get() = File(tmp.root, "cache/env")
    private val presets get() = File(tmp.root, "cache/presets")
    private fun run(player: File?) = BridgeEnvPassthrough.apply(player, override, presets)

    /** What the server makes of the file: server_pcache.c vkb_srv_env_reload + vkb_srv_env_override (the first line of a key wins). */
    private fun serverView(text: String): Map<String, String> {
        val out = LinkedHashMap<String, String>()
        for (raw in text.split('\n')) {
            val s = raw.trimStart(' ', '\t')
            if (s.isEmpty() || s.startsWith("#")) continue
            val line = s.trimEnd('\r')
            val eq = line.indexOf('=')
            if (eq <= 0) continue
            out.putIfAbsent(line.substring(0, eq), line.substring(eq + 1))
        }
        return out
    }

    // ---- nothing to pass: nothing changes ----

    @Test fun noVkbridgeLinesAndNoFileLeavesNoFile() {
        val r = run(playerEnv("DD_PAD_KBM=off\n# VKBRIDGE_X=1\nBL_OOM_ADJ=0\n"))
        assertFalse(override.exists())
        assertFalse(r.changed)
        assertTrue(r.logLines.isEmpty())
    }

    @Test fun noPlayerFileAtAll() {
        assertTrue(run(null).logLines.isEmpty())
        assertFalse(override.exists())
        assertTrue(run(File(tmp.root, "missing")).logLines.isEmpty())
        assertFalse(override.exists())
    }

    @Test fun goldenOverrideFileIsByteIdenticalWithoutVkbridgeLines() {
        val original = "# tester's file\r\nVKBRIDGE_SPIRV_FIX=1\n\n  VKBRIDGE_EMU_OFF=bcn\r\nnot a line\nNOEQ\n=bad\nLAST=no newline"
        override.parentFile!!.mkdirs()
        override.writeBytes(original.toByteArray())
        val stamp = override.lastModified()
        val r = run(playerEnv("DD_PAD_KBM=off\nTU_DEBUG=noconform\n"))
        assertFalse(r.changed)
        // a debuggable build (run() = hand-editable): the tester's lines stay, and session.log names them and where they came from
        assertEquals(
            listOf("bridge override file ${override.path}: kept lines not from droiddeck-env (debuggable build: written by hand or by a test tool): VKBRIDGE_SPIRV_FIX=1, VKBRIDGE_EMU_OFF=bcn, LAST=no newline"),
            r.logLines,
        )
        assertEquals(original, override.readText())
        assertEquals(stamp, override.lastModified())
        assertFalse(File(override.path + ".staged").exists())
    }

    // ---- passing ----

    @Test fun linesAreCopiedAndLogged() {
        val r = run(playerEnv("VKBRIDGE_BC_TRANSCODE=0\nVKBRIDGE_BC_TX_BUDGET=32:4\nVKBRIDGE_HITCH_MS=100\nVKBRIDGE_WAIT_STATS=5\nDD_PAD_KBM=off\n"))
        assertTrue(r.changed)
        assertEquals(
            mapOf("VKBRIDGE_BC_TRANSCODE" to "0", "VKBRIDGE_BC_TX_BUDGET" to "32:4", "VKBRIDGE_HITCH_MS" to "100", "VKBRIDGE_WAIT_STATS" to "5"),
            serverView(override.readText()),
        )
        assertEquals(
            listOf("bridge settings from droiddeck-env: VKBRIDGE_BC_TRANSCODE=0, VKBRIDGE_BC_TX_BUDGET=32:4, VKBRIDGE_HITCH_MS=100, VKBRIDGE_WAIT_STATS=5"),
            r.logLines,
        )
        assertFalse("other keys of droiddeck-env stay out of the server file", override.readText().contains("DD_PAD_KBM"))
    }

    @Test fun twoSessionsInARowChangeNothingTheSecondTime() {
        val env = playerEnv("VKBRIDGE_BC_TRANSCODE=0\n")
        run(env)
        val first = override.readText()
        val r = run(env)
        assertFalse(r.changed)
        assertEquals(first, override.readText())
        assertEquals(1, Regex("VKBRIDGE_BC_TRANSCODE=0").findAll(first).count())
        assertEquals(1, r.logLines.size)
    }

    @Test fun windowsLineEndingsAndIndentWork() {
        run(playerEnv("  VKBRIDGE_HITCH_MS=100\r\n\tVKBRIDGE_WAIT_STATS=5  \r\n"))
        assertEquals(mapOf("VKBRIDGE_HITCH_MS" to "100", "VKBRIDGE_WAIT_STATS" to "5"), serverView(override.readText()))
        assertFalse(override.readText().contains('\r'))
    }

    // ---- precedence ----

    @Test fun oldEntriesOfOtherKeysStayAndPlayerWinsOnTheSameKey() {
        override.parentFile!!.mkdirs()
        val original = "# ours\nVKBRIDGE_BC_TX_BUDGET=16:2\nVKBRIDGE_SPIRV_FIX=1\n"
        override.writeText(original)
        val r = run(playerEnv("VKBRIDGE_BC_TX_BUDGET=32:4\nVKBRIDGE_HITCH_MS=100\n"))
        val view = serverView(override.readText())
        assertEquals("player's line wins", "32:4", view["VKBRIDGE_BC_TX_BUDGET"])
        assertEquals("1", view["VKBRIDGE_SPIRV_FIX"])
        assertEquals("100", view["VKBRIDGE_HITCH_MS"])
        assertTrue("the old line is still in the file", override.readText().contains(original))
        assertTrue(r.logLines.toString(), r.logLines.any { it.contains("VKBRIDGE_BC_TX_BUDGET=32:4 replaces VKBRIDGE_BC_TX_BUDGET=16:2") })
        assertTrue(r.logLines.first().contains("VKBRIDGE_BC_TX_BUDGET=32:4"))
    }

    @Test fun removingTheLineGivesTheOriginalFileBackByteForByte() {
        override.parentFile!!.mkdirs()
        val original = "# ours\r\nVKBRIDGE_BC_TX_BUDGET=16:2\nVKBRIDGE_SPIRV_FIX=1"
        override.writeBytes(original.toByteArray())
        val env = playerEnv("VKBRIDGE_BC_TX_BUDGET=32:4\n")
        run(env)
        assertEquals("32:4", serverView(override.readText())["VKBRIDGE_BC_TX_BUDGET"])
        env.writeText("DD_PAD_KBM=off\n")
        val r = run(env)
        assertTrue(r.changed)
        assertEquals(original, override.readText())
        assertEquals("16:2", serverView(override.readText())["VKBRIDGE_BC_TX_BUDGET"])
        assertEquals(listOf("bridge override file ${override.path}: kept lines not from droiddeck-env (debuggable build: written by hand or by a test tool): VKBRIDGE_BC_TX_BUDGET=16:2, VKBRIDGE_SPIRV_FIX=1"), r.logLines)
    }

    @Test fun aFileThatOnlyHeldOurBlockIsRemovedWhenTheLinesGo() {
        val env = playerEnv("VKBRIDGE_BC_TRANSCODE=0\n")
        run(env)
        assertTrue(override.isFile)
        env.delete()
        assertTrue(run(env).changed)
        assertFalse(override.exists())
    }

    @Test fun aChangedLineReplacesTheBlockNotAddsAnother() {
        val env = playerEnv("VKBRIDGE_BC_TX_BUDGET=32:4\n")
        run(env)
        env.writeText("VKBRIDGE_BC_TX_BUDGET=8:1\n")
        run(env)
        val text = override.readText()
        assertEquals(1, Regex(Regex.escape(BridgeEnvPassthrough.BEGIN)).findAll(text).count())
        assertEquals(mapOf("VKBRIDGE_BC_TX_BUDGET" to "8:1"), serverView(text))
    }

    @Test fun aPerGamePresetFileNamingTheSameKeyIsSaidInTheLog() {
        presets.mkdirs()
        File(presets, "271590.env").writeText("VKBRIDGE_BC_TX_BUDGET=16:2\nVKBRIDGE_OTHER=1\n")
        File(presets, "5.env").writeText("VKBRIDGE_UNRELATED=1\n")
        val r = run(playerEnv("VKBRIDGE_BC_TX_BUDGET=32:4\n"))
        assertTrue(r.logLines.toString(), r.logLines.any { it.contains("VKBRIDGE_BC_TX_BUDGET is also set by presets/271590.env") && it.contains("preset file wins") })
        assertEquals(2, r.logLines.size)
    }

    @Test fun anInterruptedBlockWithoutItsEndIsCleanedUp() {
        override.parentFile!!.mkdirs()
        override.writeText(BridgeEnvPassthrough.BEGIN + "\nVKBRIDGE_OLD=1\nKEEP=1\n")
        val withoutBlock = BridgeEnvPassthrough.withoutBlock(override.readText())
        assertEquals("VKBRIDGE_OLD=1\nKEEP=1\n", withoutBlock)
        assertNull(BridgeEnvPassthrough.withoutBlock("VKBRIDGE_OLD=1\n"))
    }

    // ---- bad lines and injection ----

    @Test fun malformedLinesAreIgnoredAndNamed() {
        val bad = listOf(
            "VKBRIDGE_=1", "VKBRIDGE_lower=1", "VKBRIDGE_X=", "VKBRIDGE_X", "VKBRIDGE_X =1", "VKBRIDGE_X= 1", "VKBRIDGE_X=a b",
            "VKBRIDGE_X==1", "VKBRIDGE_X=é", "VKBRIDGE_X=" + "a".repeat(201), "VKBRIDGE_" + "A".repeat(57) + "=1", "VKBRIDGE_X=1\u0000",
        )
        val r = run(playerEnv(bad.joinToString("\n") + "\nVKBRIDGE_GOOD=7\n"))
        assertEquals(mapOf("VKBRIDGE_GOOD" to "7"), serverView(override.readText()))
        assertEquals(bad.size, BridgeEnvPassthrough.parse(bad.joinToString("\n")).rejected.size)
        assertEquals(bad.size + 1, r.logLines.size)
    }

    @Test fun shellAndFormatMetacharactersAreRefused() {
        val bad = listOf(
            "VKBRIDGE_X=\$(id)", "VKBRIDGE_X=`id`", "VKBRIDGE_X=a;b", "VKBRIDGE_X=a|b", "VKBRIDGE_X=a&b", "VKBRIDGE_X=a>b", "VKBRIDGE_X=a<b",
            "VKBRIDGE_X=\"q\"", "VKBRIDGE_X='q'", "VKBRIDGE_X=a\\b", "VKBRIDGE_X=\${HOME}", "VKBRIDGE_X=a*b", "VKBRIDGE_X=a?b", "VKBRIDGE_X=(a)", "VKBRIDGE_X=a#b",
            "VKBRIDGE_X=\u001b[31m", "VKBRIDGE_X=\t1",
        )
        for (b in bad) {
            val p = BridgeEnvPassthrough.parse(b)
            assertTrue("accepted: ${b.replace("\u001b", "ESC")}", p.settings.isEmpty())
        }
        run(playerEnv(bad.joinToString("\n")))
        assertFalse(override.exists())
    }

    @Test fun newlinesInsideAValueCannotSmuggleAnotherLine() {
        for (text in listOf(
            "VKBRIDGE_A=1\nLD_PRELOAD=/data/x.so\n",
            "VKBRIDGE_A=1\r\nLD_PRELOAD=/data/x.so\r\n",
            "VKBRIDGE_A=1\rLD_PRELOAD=/data/x.so",
            "VKBRIDGE_A=1 LD_PRELOAD=/data/x.so",
            "VKBRIDGE_A=1\u0085LD_PRELOAD=/data/x.so",
            "VKBRIDGE_A=1\u0000\nLD_PRELOAD=/data/x.so",
        )) {
            override.delete()
            run(playerEnv(text))
            val written = override.takeIf { it.exists() }?.readText().orEmpty()
            assertFalse(text, written.contains("LD_PRELOAD"))
            assertFalse(written.contains("/data/x.so"))
            assertTrue(serverView(written).keys.all { it.startsWith("VKBRIDGE_") })
        }
    }

    @Test fun aLineThatLooksLikeOurMarkersIsNotACommandToTheFile() {
        val r = run(playerEnv("VKBRIDGE_A=1\n" + BridgeEnvPassthrough.END + "\nVKBRIDGE_B=2\n"))
        val text = override.readText()
        assertEquals(1, text.lines().count { it == BridgeEnvPassthrough.END })
        assertEquals(mapOf("VKBRIDGE_A" to "1", "VKBRIDGE_B" to "2"), serverView(text))
        assertEquals(1, r.logLines.size)
    }

    @Test fun otherKeysAndCommentsAreNotTouchedOrLogged() {
        val r = run(playerEnv("# VKBRIDGE_X=1\nvkbridge_x=1\nBL_VKBRIDGE=1\nXVKBRIDGE_X=1\nDXVK_HUD=fps\n"))
        assertFalse(override.exists())
        assertTrue(r.logLines.isEmpty())
    }

    @Test fun repeatedKeyUsesTheLaterLineAsTheGuestDoesAndSaysSo() {
        val r = run(playerEnv("VKBRIDGE_HITCH_MS=100\nVKBRIDGE_HITCH_MS=60\n"))
        assertEquals(mapOf("VKBRIDGE_HITCH_MS" to "60"), serverView(override.readText()))
        assertTrue(r.logLines.any { it.contains("VKBRIDGE_HITCH_MS is given twice") })
    }

    @Test fun anAbsurdNumberOfSettingsIsCapped() {
        val text = (1..100).joinToString("\n") { "VKBRIDGE_K$it=1" }
        val r = run(playerEnv(text))
        assertEquals(64, serverView(override.readText()).size)
        assertTrue(r.logLines.any { it.contains("more than 64") })
    }

    @Test fun allowedValueCharactersPass() {
        val p = BridgeEnvPassthrough.parse("VKBRIDGE_A=32:4\nVKBRIDGE_B=a,b,c\nVKBRIDGE_C=/data/x-y_z.1\nVKBRIDGE_D=1+2%3@4")
        assertEquals(4, p.settings.size)
        assertTrue(p.rejected.isEmpty())
    }

    // ---- a player build (not debuggable): only the app can write the file, so a line outside its block is a leftover ----
    // a player's POCO X8 Pro (a player log 11-02 .. a player log 11-09): VKBRIDGE_BC_TRANSCODE_QUALITY=fast in <cache dir>/env on every session,
    // outside the passthrough block (no 'bridge settings from droiddeck-env' line), still in force on the non-debuggable test43.

    private fun runPlayerBuild(player: File?) = BridgeEnvPassthrough.apply(player, override, presets, handEditable = false)
    private fun stale(text: String) { override.parentFile!!.mkdirs(); override.writeText(text) }

    @Test fun playerBuildRemovesALeftoverSwitchAndSaysSo() {
        stale("VKBRIDGE_BC_TRANSCODE_QUALITY=fast\n")
        val r = runPlayerBuild(playerEnv("DD_PAD_KBM=off\n"))
        assertTrue(r.changed)
        assertFalse("nothing from the player: no file at all", override.exists())
        assertEquals(
            listOf("bridge override file ${override.path}: removed lines not from droiddeck-env (player build: only the app writes this file, so they were left by a test or an earlier debuggable install): VKBRIDGE_BC_TRANSCODE_QUALITY=fast"),
            r.logLines,
        )
        assertTrue(r.warn)
    }

    @Test fun playerBuildWithNoPlayerFileStillRemovesTheLeftover() {
        stale("# tester\nVKBRIDGE_MODE=performance\nVKBRIDGE_BC_TRANSCODE_QUALITY=fast\n")
        val r = runPlayerBuild(null)
        assertFalse(override.exists())
        assertTrue(r.logLines.single().endsWith(": VKBRIDGE_MODE=performance, VKBRIDGE_BC_TRANSCODE_QUALITY=fast"))
    }

    @Test fun playerBuildKeepsThePlayersOwnLinesAndDropsOnlyTheLeftover() {
        stale("VKBRIDGE_BC_TRANSCODE_QUALITY=fast\nVKBRIDGE_HITCH_MS=40\n")
        val r = runPlayerBuild(playerEnv("VKBRIDGE_HITCH_MS=100\nVKBRIDGE_BC_TX_BUDGET=32:4\n"))
        assertEquals(mapOf("VKBRIDGE_HITCH_MS" to "100", "VKBRIDGE_BC_TX_BUDGET" to "32:4"), serverView(override.readText()))
        assertFalse(override.readText().contains("QUALITY"))
        assertFalse(override.readText().contains("=40"))
        assertEquals("bridge settings from droiddeck-env: VKBRIDGE_HITCH_MS=100, VKBRIDGE_BC_TX_BUDGET=32:4", r.logLines[0])
        assertTrue(r.logLines.any { it.contains("removed lines not from droiddeck-env") && it.endsWith(": VKBRIDGE_BC_TRANSCODE_QUALITY=fast, VKBRIDGE_HITCH_MS=40") })
        assertFalse("no 'replaces' line: the old line is gone, not shadowed", r.logLines.any { it.contains(" replaces ") })
        // next session: the block alone, nothing left to remove, nothing rewritten
        val text = override.readText()
        val r2 = runPlayerBuild(playerEnv("VKBRIDGE_HITCH_MS=100\nVKBRIDGE_BC_TX_BUDGET=32:4\n"))
        assertFalse(r2.changed)
        assertEquals(text, override.readText())
        assertEquals(1, r2.logLines.size)
        assertFalse(r2.warn)
    }

    @Test fun playerBuildPlayerLinesStillApplyWithNoLeftover() {
        val r = runPlayerBuild(playerEnv("VKBRIDGE_BC_TRANSCODE=0\n"))
        assertTrue(r.changed)
        assertEquals(mapOf("VKBRIDGE_BC_TRANSCODE" to "0"), serverView(override.readText()))
        assertEquals(listOf("bridge settings from droiddeck-env: VKBRIDGE_BC_TRANSCODE=0"), r.logLines)
        // player takes the line out of droiddeck-env: the block goes, the file goes
        val r2 = runPlayerBuild(playerEnv(""))
        assertFalse(override.exists())
        assertTrue(r2.logLines.isEmpty())
    }

    @Test fun playerBuildNeverTouchesPresetFiles() {
        presets.mkdirs()
        val preset = File(presets, "952060.env").apply { writeText("VKBRIDGE_ERRATA=+fp16_hide\nVKBRIDGE_BC_TRANSCODE_QUALITY=fast\n") }
        val before = preset.readText()
        stale("VKBRIDGE_BC_TRANSCODE_QUALITY=fast\n")
        val r = runPlayerBuild(playerEnv("VKBRIDGE_BC_TRANSCODE_QUALITY=high\n"))
        assertEquals(before, preset.readText())
        assertEquals(mapOf("VKBRIDGE_BC_TRANSCODE_QUALITY" to "high"), serverView(override.readText()))
        assertTrue(r.logLines.any { it.contains("VKBRIDGE_BC_TRANSCODE_QUALITY is also set by presets/952060.env") })
    }

    @Test fun playerBuildWithNoFileAndNoPlayerLinesStillCreatesNothing() {
        val r = runPlayerBuild(playerEnv("DD_PAD_KBM=off\n"))
        assertFalse(override.exists())
        assertFalse(r.changed)
        assertTrue(r.logLines.isEmpty())
    }

    @Test fun playerBuildCommentsOnlyFileIsRemovedSilently() {
        stale("# only a comment\n\n")
        val r = runPlayerBuild(null)
        assertFalse(override.exists())
        assertTrue("no switch was in force, nothing to name", r.logLines.isEmpty())
    }

    @Test fun debuggableBuildKeepsAndNamesTheLeftover() {
        stale("VKBRIDGE_BC_TRANSCODE_QUALITY=fast\n")
        val r = run(playerEnv("VKBRIDGE_HITCH_MS=100\n"))
        assertEquals(mapOf("VKBRIDGE_HITCH_MS" to "100", "VKBRIDGE_BC_TRANSCODE_QUALITY" to "fast"), serverView(override.readText()))
        assertTrue(r.logLines.any { it.endsWith("(debuggable build: written by hand or by a test tool): VKBRIDGE_BC_TRANSCODE_QUALITY=fast") })
        assertFalse(r.warn)
    }

    // ---- the Performance setting (PERF-TOGGLE-DESIGN-20261112 sec 2a / 5c.1): a second input, droiddeck-env still wins ----

    private fun perf(master: String, rows: Map<String, String> = emptyMap(), game: Map<String, PerfSwitches.Choice> = emptyMap(),
                     appId: String? = null) =
        PerfSwitches.settings(PerfSwitches.Choice(master, rows), game, appId, debuggable = false)
    private fun runWith(player: File?, perf: Map<String, String>, handEditable: Boolean = false) =
        BridgeEnvPassthrough.apply(player, override, presets, handEditable = handEditable, perf = perf)

    @Test fun performancePacerOnPutsThePacerLineInTheBlock() {
        val r = runWith(playerEnv("DD_PAD_KBM=off\n"), perf(PerfSwitches.MASTER_ON, mapOf(PerfSwitches.PACER.id to PerfSwitches.ON)))
        assertEquals("1", serverView(override.readText())["VKBRIDGE_PACER"])
        assertTrue(r.changed)
        assertTrue(r.logLines.toString(), r.logLines.any { it.startsWith(BridgeEnvPassthrough.PERF_LOG_PREFIX) && it.contains("VKBRIDGE_PACER=1") })
        assertFalse(r.warn)
    }

    // LOGS-056 item 5 (SENDLOGS P1): Game debug logs or Enhanced diagnostics on = the bridge's GPU profiler with Mali's hardware
    // counters for that session (zero cost otherwise: no line at all), also with the Performance setting Off; droiddeck-env still wins.
    @Test fun heavyDiagnosticsPutTheGpuProfilerLineInTheBlockOnlyWhileOn() {
        assertEquals(mapOf("VKBRIDGE_GPU_PROF" to "counters"), HeavyDiagnostics.bridgeLines(true))
        assertTrue(HeavyDiagnostics.bridgeLines(false).isEmpty())
        runWith(playerEnv("DD_PAD_KBM=off\n"), perf(PerfSwitches.MASTER_OFF) + HeavyDiagnostics.bridgeLines(true))
        assertEquals("counters", serverView(override.readText())["VKBRIDGE_GPU_PROF"])
        runWith(playerEnv("DD_PAD_KBM=off\n"), perf(PerfSwitches.MASTER_OFF) + HeavyDiagnostics.bridgeLines(false))
        assertFalse(override.exists())
        runWith(playerEnv("VKBRIDGE_GPU_PROF=1\n"), HeavyDiagnostics.bridgeLines(true))
        assertEquals("1", serverView(override.readText())["VKBRIDGE_GPU_PROF"])
    }

    @Test fun performanceOffWithAnEmptyDroiddeckEnvCreatesNoFile() {
        val r = runWith(playerEnv("DD_PAD_KBM=off\n"), perf(PerfSwitches.MASTER_OFF, mapOf(PerfSwitches.PACER.id to PerfSwitches.ON)))
        assertFalse(override.exists())
        assertFalse(r.changed)
        assertTrue(r.logLines.isEmpty())
    }

    @Test fun performanceOffLeavesATestersFileByteIdentical() {
        val original = "# tester\nVKBRIDGE_SPIRV_FIX=1\n"
        override.parentFile!!.mkdirs()
        override.writeBytes(original.toByteArray())
        val stamp = override.lastModified()
        val r = runWith(null, perf(PerfSwitches.MASTER_OFF), handEditable = true)
        assertFalse(r.changed)
        assertEquals(original, override.readText())
        assertEquals(stamp, override.lastModified())
    }

    @Test fun droiddeckEnvBeatsThePerformanceSetting() {
        val r = runWith(playerEnv("VKBRIDGE_PACER=0\n"), perf(PerfSwitches.MASTER_ON, mapOf(PerfSwitches.PACER.id to PerfSwitches.ON)))
        val text = override.readText()
        assertEquals("0", serverView(text)["VKBRIDGE_PACER"])
        assertEquals("one line per key", 1, Regex("(?m)^VKBRIDGE_PACER=").findAll(text).count())
        assertTrue(r.logLines.toString(), r.logLines.any { it.contains("VKBRIDGE_PACER=1") && it.contains("droiddeck-env") && it.contains("VKBRIDGE_PACER=0") })
    }

    @Test fun aPerGameSettingAppliesOnlyToThatGame() {
        val game = mapOf("952060" to PerfSwitches.Choice(PerfSwitches.MASTER_ON, mapOf(PerfSwitches.PACER.id to PerfSwitches.ON)))
        assertEquals("1", perf(PerfSwitches.MASTER_OFF, game = game, appId = "952060")["VKBRIDGE_PACER"])
        assertTrue(perf(PerfSwitches.MASTER_OFF, game = game, appId = "400").isEmpty())
        assertTrue(perf(PerfSwitches.MASTER_OFF, game = game, appId = null).isEmpty())
        runWith(null, perf(PerfSwitches.MASTER_OFF, game = game, appId = "400"))
        assertFalse(override.exists())
        runWith(null, perf(PerfSwitches.MASTER_OFF, game = game, appId = "952060"))
        assertEquals("1", serverView(override.readText())["VKBRIDGE_PACER"])
        // the next session, another game: the block goes, the file with it
        assertTrue(runWith(null, perf(PerfSwitches.MASTER_OFF, game = game, appId = "400")).changed)
        assertFalse(override.exists())
    }
}
