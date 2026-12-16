package com.droiddeck.launcher.mblibrary

import com.droiddeck.launcher.mblibrary.MbOneTap.EnvWas
import com.droiddeck.launcher.mblibrary.MbOneTap.Skip
import com.droiddeck.launcher.mblibrary.MbRecommend.Kind
import com.droiddeck.launcher.session.ProtonDefault
import org.json.JSONObject
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner

@RunWith(RobolectricTestRunner::class)
class MbOneTapTest {
    /** Every store of one game, in memory. */
    private class Fake : MbOneTap.Store {
        var protonNow: ProtonDefault.GameChoice? = ProtonDefault.GameChoice(true, "Proton - Experimental")
        var protonPicked = true
        var launch = "-dx11"
        var presetText: String? = null
        var dxvkNow: String? = null
        val fetchable = mutableSetOf("dxvk-1.10.3-linux.wcp", "dxvk-2.6.2-linux.wcp")
        val envs = mutableMapOf<String, String?>()
        var rec: String? = null
        val writes = mutableListOf<String>()

        override fun proton() = MbOneTap.ProtonWas(protonPicked, protonNow)
        override fun setProton(dir: String?, previous: MbOneTap.ProtonWas?) {
            if (dir != null) { protonNow = ProtonDefault.GameChoice(false, dir); protonPicked = true }
            else if (previous == null || !previous.present) { protonNow = null; protonPicked = false }
            else { protonNow = previous.choice; protonPicked = true }
            writes += "proton"
        }
        override fun setLaunch(options: String, expected: String): Boolean {
            if (launch != expected) return false
            launch = options; writes += "launch"; return true
        }
        override fun preset() = presetText
        override fun setPreset(text: String?) { presetText = text; writes += "preset" }
        override fun dxvk() = dxvkNow
        override fun setDxvk(file: String?) { dxvkNow = file; writes += "dxvk" }
        override fun fetchDxvk(file: String): String? = if (file in fetchable) null else "not in the download list"
        override fun env(key: String) = EnvWas(envs.containsKey(key), envs[key])
        override fun setEnv(key: String, was: EnvWas) { if (was.present) envs[key] = was.value else envs.remove(key); writes += "env" }
        override fun record() = rec
        override fun setRecord(json: String?) { rec = json; writes += "record" }
    }

    private val bridge11 = MbOneTap.Device(bridge = true, vulkanKnown = true, dxvkCap = "1.10.3", dxvkManaged = false, protonDxvk = false)
    private val bridge13 = bridge11.copy(dxvkCap = null)

    private fun plan(set: Settings): MbRecommend.Plan {
        val r = Result("s10", "playable", 50.0, 60.0, false, false, "own_test", "owner", "2026-11-10", "0.5.6", "", null, set)
        val g = Game("hades", 1145360, "Hades", emptyList(), 2020, null, null, listOf(r))
        return MbRecommend.of(GameView(g, Badge.YOURS, r, listOf(r), emptyList(), 1))!!
    }

    private val all = Settings("1280x720", "performance", "DroidDeck-Proton-11-11.10", "dxvk 1.10.3", "Low", "PROTON_LOG=1 %command%")
    private val change = MbRecommend.LaunchChange("-dx11", "PROTON_LOG=1 %command%")

    @After fun clear() = MbOneTap.ThroughSteamOnce.clear()

    @Test fun layerAndModeValues() {
        assertEquals(MbOneTap.Layer.Dxvk("3.2.0"), MbOneTap.layerOf("dxvk 3.2.0"))
        assertEquals(MbOneTap.Layer.Dxvk("1.10.3"), MbOneTap.layerOf(" DXVK v1.10.3 "))
        assertEquals("dxvk-2.6.2-linux.wcp", (MbOneTap.layerOf("dxvk-2.6.2") as MbOneTap.Layer.Dxvk).file)
        assertEquals(MbOneTap.Layer.WineD3D, MbOneTap.layerOf("WineD3D"))
        assertNull(MbOneTap.layerOf("dxvk"))
        assertNull(MbOneTap.layerOf("vkd3d-proton 3.1.0"))
        assertNull(MbOneTap.layerOf("dxvk 2.6 + something"))
        assertEquals("performance", MbOneTap.modeOf("perf"))
        assertEquals("safe", MbOneTap.modeOf("Safe"))
        assertNull(MbOneTap.modeOf("balanced"))
    }

    @Test fun aResultsProtonMatchesItsFolderWhateverTheSpelling() {
        // S10+ 11-15: the folder is "DroidDeck-Proton 11-11.10" (id with '_'), results say "DroidDeck-Proton-11-11.10"
        assertTrue(MbOneTap.protonMatches("DroidDeck-Proton-11-11.10", listOf("DroidDeck-Proton_11-11.10", "DroidDeck-Proton 11-11.10")))
        assertTrue(MbOneTap.protonMatches("droiddeck-proton-11-11.10", listOf("DroidDeck-Proton-11-11.10")))
        assertFalse("another build is another Proton", MbOneTap.protonMatches("DroidDeck-Proton-11-11.10", listOf("DroidDeck-Proton 11-11.9")))
        assertFalse(MbOneTap.protonMatches("Proton Experimental", listOf("droiddeck-proton-arm64")))
        assertFalse(MbOneTap.protonMatches(" ", listOf("")))
    }

    @Test fun aDxvkIsSetOnlyWhereThisDeviceCanRunIt() {
        assertNull(MbOneTap.dxvkSkip("1.10.3", bridge11))
        assertEquals("ledger 220: a DXVK needing Vulkan 1.3 on a Vulkan 1.1 bridge phone", Skip.NEEDS_NEWER_VULKAN, MbOneTap.dxvkSkip("2.3", bridge11))
        assertEquals(Skip.NEEDS_NEWER_VULKAN, MbOneTap.dxvkSkip("2.7.1", bridge11.copy(dxvkCap = "2.6.2")))
        assertNull(MbOneTap.dxvkSkip("2.6.2", bridge11.copy(dxvkCap = "2.6.2")))
        assertNull(MbOneTap.dxvkSkip("3.2.0", bridge13))
        assertEquals(Skip.VULKAN_UNKNOWN, MbOneTap.dxvkSkip("1.10.3", bridge13.copy(vulkanKnown = false)))
        assertEquals(Skip.DXVK_MANAGED, MbOneTap.dxvkSkip("2.7.1", bridge13.copy(dxvkManaged = true)))
        assertEquals(Skip.PROTON_DXVK_SETTING, MbOneTap.dxvkSkip("2.7.1", bridge13.copy(protonDxvk = true)))
        assertEquals("a known-games row for this game here wins", Skip.KNOWN_GAME_DXVK, MbOneTap.dxvkSkip("2.6.2", bridge13.copy(knownGameDxvk = "1.10.3")))
        assertNull(MbOneTap.dxvkSkip("1.10.3", bridge13.copy(knownGameDxvk = "1.10.3")))
        assertEquals(Skip.NO_BRIDGE, MbOneTap.modeSkip(bridge13.copy(bridge = false)))
        assertEquals(Skip.KNOWN_GAME_MODE, MbOneTap.modeSkip(bridge13.copy(knownGameBridge = true)))
    }

    @Test fun stepsForEveryOneTapField() {
        val s = MbOneTap.steps(plan(all), bridge11, protonDir = "DroidDeck-Proton-11-11.10", launchChange = change, launchable = true)
        assertEquals(listOf(Kind.PROTON, Kind.LAUNCH, Kind.MODE, Kind.LAYER), s.map { it.kind })
        assertTrue(s.all { it.skip == null })
        val skipped = MbOneTap.steps(plan(all.let { Settings(it.res, it.mode, it.proton, "dxvk 2.7.1", it.inGame, it.launch) }), bridge11,
            protonDir = null, launchChange = null, launchable = true)
        assertEquals("launch options that already read the same are no step", listOf(Kind.PROTON, Kind.MODE, Kind.LAYER), skipped.map { it.kind })
        assertEquals(listOf(Skip.PROTON_MISSING, null, Skip.NEEDS_NEWER_VULKAN), skipped.map { it.skip })
        assertTrue(MbOneTap.anything(skipped))
    }

    @Test fun nothingApplicableMeansNoApply() {
        val shownOnly = Settings("1280x720", null, null, "dxvk", "Low")
        val p = plan(shownOnly)
        assertFalse(p.canApply)
        assertFalse(MbOneTap.anything(MbOneTap.steps(p, bridge11, null, null, true)))
        val allSkipped = MbOneTap.steps(plan(Settings(null, "safe", null, "dxvk 2.7.1", null)), bridge11.copy(knownGameBridge = true), null, null, true)
        assertFalse("every field skipped: nothing to apply, the reasons are shown", MbOneTap.anything(allSkipped))
        assertEquals(listOf(Skip.KNOWN_GAME_MODE, Skip.NEEDS_NEWER_VULKAN), allSkipped.map { it.skip })
    }

    @Test fun applyWritesEveryStoreAndUndoPutsEachBackExactly() {
        val f = Fake()
        f.presetText = "# mine\nVKBRIDGE_LOCKSTEP=1\nVKBRIDGE_MODE=safe\n"
        f.envs["OTHER"] = "x"
        val steps = MbOneTap.steps(plan(all), bridge11, "DroidDeck-Proton-11-11.10", change, true)
        val out = MbOneTap.apply(steps, f, change, "Hades", "Galaxy Tab S10+", "2026-11-10")
        assertFalse(out.launchRefused)
        assertEquals(ProtonDefault.GameChoice(false, "DroidDeck-Proton-11-11.10"), f.protonNow)
        assertEquals("PROTON_LOG=1 %command%", f.launch)
        assertEquals("the game's other preset lines stay, the mode line is replaced", "# mine\nVKBRIDGE_LOCKSTEP=1\nVKBRIDGE_MODE=performance\n", f.presetText)
        assertEquals("dxvk-1.10.3-linux.wcp", f.dxvkNow)
        val rec = JSONObject(f.rec!!)
        assertEquals("Hades", rec.getString("name"))
        assertEquals("Galaxy Tab S10+", rec.getString("from"))
        assertEquals("DroidDeck-Proton-11-11.10", rec.getString("proton"))
        assertEquals("PROTON_LOG=1 %command%", rec.getString("launch"))
        assertEquals("performance", rec.getString("mode"))
        assertEquals("1.10.3", rec.getString("dxvk"))
        assertEquals(listOf(Kind.PROTON, Kind.LAUNCH, Kind.MODE, Kind.LAYER), MbOneTap.nextStart(out.applied, false).map { it.kind })

        MbOneTap.undo(out.applied, f)
        assertEquals(ProtonDefault.GameChoice(true, "Proton - Experimental"), f.protonNow)
        assertEquals("-dx11", f.launch)
        assertEquals("# mine\nVKBRIDGE_LOCKSTEP=1\nVKBRIDGE_MODE=safe\n", f.presetText)
        assertNull(f.dxvkNow)
        assertNull(f.rec)
        assertEquals(mapOf("OTHER" to "x"), f.envs)
    }

    @Test fun aPresetFileApplyMadeIsDeletedByUndo() {
        val f = Fake()
        val out = MbOneTap.apply(MbOneTap.steps(plan(Settings(null, "safe", null, null, null)), bridge11, null, null, true), f, null, "Hades", "S10+", "2026-11-10")
        assertTrue(f.presetText!!.startsWith("# Set by MaliBridge"))
        assertTrue(f.presetText!!.endsWith("\nVKBRIDGE_MODE=safe\n"))
        MbOneTap.undo(out.applied, f)
        assertNull(f.presetText)
        assertEquals("Proton and launch options untouched", listOf("preset", "record", "record", "preset"), f.writes)
    }

    @Test fun wineD3DGoesToTheGamesEnvironmentAndBack() {
        val f = Fake()
        f.envs["PROTON_USE_WINED3D"] = null // the player unset it for this game
        val out = MbOneTap.apply(MbOneTap.steps(plan(Settings(null, null, null, "WineD3D", null)), bridge11, null, null, true), f, null, "DST", "S10+", "d")
        assertEquals("1", f.envs["PROTON_USE_WINED3D"])
        assertTrue(JSONObject(f.rec!!).getBoolean("wined3d"))
        MbOneTap.undo(out.applied, f)
        assertTrue(f.envs.containsKey("PROTON_USE_WINED3D"))
        assertNull(f.envs["PROTON_USE_WINED3D"])
    }

    @Test fun aRefusedLaunchWriteAndAFailedDownloadAreSaidNotSet() {
        val f = Fake()
        f.launch = "-changed-meanwhile"
        f.fetchable.clear()
        val out = MbOneTap.apply(MbOneTap.steps(plan(all), bridge11, "DroidDeck-Proton-11-11.10", change, true), f, change, "Hades", "S10+", "d")
        assertTrue(out.launchRefused)
        assertEquals("-changed-meanwhile", f.launch)
        assertNull(f.dxvkNow)
        assertEquals(listOf(Skip.DOWNLOAD_FAILED), out.skipped.map { it.skip })
        assertEquals(listOf(Kind.PROTON, Kind.MODE), out.applied.set.map { it.kind })
        MbOneTap.undo(out.applied, f)
        assertEquals("-changed-meanwhile", f.launch)
    }

    @Test fun anApplyThatSetNothingStillShowsWhy() {
        val f = Fake()
        f.fetchable.clear()
        val steps = MbOneTap.steps(plan(Settings(null, null, null, "dxvk 9.9.9", null)), bridge11.copy(dxvkCap = null), null, null, true)
        assertEquals("before Apply: nothing skipped yet", emptyList<Skip?>(), MbOneTap.notSetShown(steps, emptyList()).map { it.skip })
        val out = MbOneTap.apply(steps, f, null, "Skyrim", "S10+", "d")
        assertFalse(out.applied.any)
        assertEquals(listOf(Skip.DOWNLOAD_FAILED), MbOneTap.notSetShown(steps, out.skipped).map { it.skip })
        assertNull("nothing set: no record", f.rec)
    }

    @Test fun nextStartSaysLaunchOptionsAreNotUsedWithoutSteam() {
        val f = Fake()
        val out = MbOneTap.apply(MbOneTap.steps(plan(all), bridge11, "DroidDeck-Proton-11-11.10", change, true), f, change, "Hades", "S10+", "d")
        val uses = MbOneTap.nextStart(out.applied, withoutSteam = true)
        assertEquals(listOf(Kind.LAUNCH), uses.filter { it.notUsed }.map { it.kind })
    }

    @Test fun theGuestRecordKeepsOtherGamesAndSurvivesABrokenFile() {
        val one = MbOneTap.recordFile(null, "1145360", MbOneTap.record(listOf(MbOneTap.Step(Kind.MODE, "safe")), "Hades", "S10+", "d"))
        val two = MbOneTap.recordFile(one, "220", MbOneTap.record(listOf(MbOneTap.Step(Kind.LAYER, "dxvk 1.10.3")), "HL2", "S10+", "d"))
        assertEquals("safe", JSONObject(MbOneTap.recordOf(two, "1145360")!!).getString("mode"))
        assertEquals("1.10.3", JSONObject(MbOneTap.recordOf(two, "220")!!).getString("dxvk"))
        val gone = MbOneTap.recordFile(two, "1145360", null)
        assertNull(MbOneTap.recordOf(gone, "1145360"))
        assertEquals(1, JSONObject(MbOneTap.recordFile("{broken", "220", null)).getInt("version"))
    }

    @Test fun launchOptionsArePutInTheFormSteamRuns() {
        fun n(s: String) = MbOneTap.normalizeLaunch(s)
        assertEquals("already right", MbOneTap.Launch("%command% -novid", emptyList()), n("%command% -novid"))
        assertEquals(MbOneTap.Launch("PROTON_LOG=1 DXVK_HUD=fps %command% -dx11", emptyList()), n("PROTON_LOG=1 DXVK_HUD=fps %command% -dx11"))
        assertEquals("S10+ 11-15: sh took '-novid' as its own options", MbOneTap.Launch("%command% -novid", listOf("-novid")), n("-novid %command%"))
        assertEquals("env words stay before, flags move after", MbOneTap.Launch("DXVK_HUD=1 %command% -dx11 -windowed", listOf("-dx11")), n("-dx11 DXVK_HUD=1 %command% -windowed"))
        assertEquals("collector shape: env word alone would reach the game as an argument",
            MbOneTap.Launch("DRIRC_CONFIGURATION=pan_enable_vertex_pipeline_stores_atomics=false %command%", emptyList()),
            n("DRIRC_CONFIGURATION=pan_enable_vertex_pipeline_stores_atomics=false"))
        assertEquals("game arguments alone: Steam passes them as they are", MbOneTap.Launch("-vulkan", emptyList()), n("-vulkan"))
        assertNull("collector shape: free text", n("RADV_XCLIPSE_DCC=0 %command% (also tried, same result)"))
        assertNull(n("A=1 %command%; rm x"))
        assertNull(n("A=\"x y\" %command%"))
        assertNull(n("%command% %command%"))
        assertNull(n("-dx11 A=1"))
        assertNull(n(" "))
        assertTrue(MbOneTap.launchValid("%command% -novid"))
        assertFalse(MbOneTap.launchValid("-novid %command%"))
        val bad = MbOneTap.steps(plan(Settings(null, null, null, null, null, "X=0 %command% (tried)")), bridge11, null, MbRecommend.LaunchChange("", "X=0 %command% (tried)"), true)
        assertEquals(listOf(Skip.LAUNCH_INVALID), bad.map { it.skip })
        val fixable = MbOneTap.steps(plan(Settings(null, null, null, null, null, "%command% -novid")), bridge11, null, MbRecommend.LaunchChange("", "%command% -novid"), true)
        assertEquals(listOf<Skip?>(null), fixable.map { it.skip })
    }

    // SEC-063 #2 (11-15: identical to the site's rule, malibridge-catalog src/lib/launch-options.ts at 1ae6281): a shared result's
    // launch options set only env words of the graphics stack, ^(DXVK|VKD3D|PROTON|MESA|RADV|DRIRC)_[A-Z0-9_]{1,40}=[A-Za-z0-9_.,:=+-]{1,80}$,
    // and game flags or plain words; any other NAME= word (LD_*, PATH, HOME, WINEPREFIX, STEAM_*, WINEDEBUG, ...), any '~' or '/' is
    // refused and the card says which word.
    @Test fun launchOptionsFromAResultSetOnlyTheVariablesGamesUse() {
        fun r(s: String) = MbOneTap.launchRefusal(s)
        for ((raw, shown) in listOf(
            "LD_PRELOAD=/data/local/tmp/x.so %command%" to "LD_PRELOAD",
            "LD_LIBRARY_PATH=lib %command%" to "LD_LIBRARY_PATH",
            "PATH=bin %command%" to "PATH",
            "HOME=x %command%" to "HOME",
            "WINEPREFIX=~/p %command%" to "WINEPREFIX",
            "STEAM_COMPAT_DATA_PATH=x %command%" to "STEAM_COMPAT_DATA_PATH",
            "DXVK_HUD=fps STEAM_RUNTIME=0 %command%" to "STEAM_RUNTIME",
            "FOO=1 %command%" to "FOO",
            "VKBRIDGE_MODE=performance %command%" to "VKBRIDGE_MODE",
            "WINEDEBUG=+all %command%" to "WINEDEBUG",
            "WINEDLLOVERRIDES=d3d11=n,b %command%" to "WINEDLLOVERRIDES",
            "DXVK_CONFIG_FILE=~/dxvk.conf %command%" to "DXVK_CONFIG_FILE=~/dxvk.conf",
            "DXVK_CONFIG_FILE=a/../../b %command%" to "DXVK_CONFIG_FILE=a/../../b",
            "VKD3D_SHADER_CACHE_PATH=/sdcard/x %command%" to "VKD3D_SHADER_CACHE_PATH=/sdcard/x",
            "DXVK_HUD= %command%" to "DXVK_HUD=",
            "%command% -config ~/x.cfg" to "~/x.cfg",
            "%command% -log /sdcard/.." to "/sdcard/..",
            "LD_PRELOAD=x.so" to "LD_PRELOAD",
            "-novid LD_PRELOAD=x.so %command%" to "LD_PRELOAD",
            "%command% LD_PRELOAD=x" to "LD_PRELOAD",
        )) {
            assertEquals(raw, shown, r(raw))
            assertNull(raw, MbOneTap.normalizeLaunch(raw))
        }
        val refused = MbOneTap.steps(plan(Settings(null, null, null, null, null, "LD_PRELOAD=/data/x.so %command%")), bridge11, null,
            MbRecommend.LaunchChange("", "LD_PRELOAD=/data/x.so %command%"), true)
        assertEquals(listOf(Skip.LAUNCH_UNSAFE), refused.map { it.skip })
        assertEquals(listOf<String?>("LD_PRELOAD"), refused.map { it.detail })
        assertFalse(MbOneTap.anything(refused))
        val free = MbOneTap.steps(plan(Settings(null, null, null, null, null, "X=0 %command% (tried)")), bridge11, null,
            MbRecommend.LaunchChange("", "X=0 %command% (tried)"), true)
        assertEquals(listOf(Skip.LAUNCH_INVALID), free.map { it.skip })
    }

    // The app and the site agree on the same table: these outputs are what the site's launchForSteam gives (run with tsx on 1ae6281),
    // up to one form: options with no env word are the same with or without a leading %command% (Steam appends them to the command).
    @Test fun launchOptionsRuleAgreesWithTheSite() {
        val site = listOf(
            "LD_PRELOAD=/x.so %command%" to null,
            "PATH=bin %command%" to null,
            "PATH= %command%" to null,
            "WINEPREFIX=~/p %command%" to null,
            "STEAM_COMPAT_DATA_PATH=x %command%" to null,
            "%command% -config ~/x.cfg" to null,
            "%command% -log /sdcard/.." to null,
            "-novid %command%" to "-novid",
            "%command% -novid" to "-novid",
            "PROTON_LOG=1 DXVK_HUD=fps %command% -dx11" to "PROTON_LOG=1 DXVK_HUD=fps %command% -dx11",
            "DXVK_HUD=fps,frametimes DXVK_FRAME_RATE=60 %command% -dx11 -windowed" to "DXVK_HUD=fps,frametimes DXVK_FRAME_RATE=60 %command% -dx11 -windowed",
            "-dx11 DXVK_HUD=1 %command% -windowed" to "DXVK_HUD=1 %command% -dx11 -windowed",
            "MESA_VK_WSI_PRESENT_MODE=fifo %command%" to "MESA_VK_WSI_PRESENT_MODE=fifo %command%",
            "RADV_XCLIPSE_DCC=0 %command%" to "RADV_XCLIPSE_DCC=0 %command%",
            "DRIRC_CONFIGURATION=pan_enable_vertex_pipeline_stores_atomics=false" to "DRIRC_CONFIGURATION=pan_enable_vertex_pipeline_stores_atomics=false %command%",
            "VKD3D_CONFIG=dxr %command%" to "VKD3D_CONFIG=dxr %command%",
            "PROTON_USE_WINED3D=1 %command%" to "PROTON_USE_WINED3D=1 %command%",
            "%command% -game portal -steam" to "-game portal -steam",
            "-dx11" to "-dx11",
            "-vulkan" to "-vulkan",
            "WINEDLLOVERRIDES=d3d11=n,b %command%" to null,
            "WINEDEBUG=-all %command%" to null,
            "FOO=1 %command%" to null,
            "VKBRIDGE_MODE=performance %command%" to null,
            "LD_PRELOAD=x.so" to null,
            "%command% LD_PRELOAD=x" to null,
            "-dx11 DXVK_HUD=1" to "DXVK_HUD=1 %command% -dx11",
            "DXVK_CONFIG_FILE=a/../b %command%" to null,
            "DXVK_HUD= %command%" to null,
            "A=1 %command%; rm x" to null,
            "RADV_XCLIPSE_DCC=0 %command% (also tried, same result)" to null,
            "%command% Portal" to null,
            " " to null,
        )
        fun same(s: String?) = s?.removePrefix("%command% ")
        for ((raw, want) in site) assertEquals(raw, same(want), same(MbOneTap.normalizeLaunch(raw)?.options))
        assertEquals("the site's case", MbOneTap.Launch("%command% -novid", listOf("-novid")), MbOneTap.normalizeLaunch("-novid %command%"))
    }

    @Test fun undoPutsBackAGameThatHadItsOwnProtonAndLaunchOptions() {
        val f = Fake()   // own Proton (Proton - Experimental) and own launch options (-dx11)
        val out = MbOneTap.apply(MbOneTap.steps(plan(all), bridge11, "DroidDeck-Proton-11-11.10", change, true), f, change, "Hades", "S10+", "d")
        MbOneTap.undo(out.applied, f)
        assertTrue(f.protonPicked)
        assertEquals(ProtonDefault.GameChoice(true, "Proton - Experimental"), f.protonNow)
        assertEquals("-dx11", f.launch)
    }

    @Test fun undoOfAGameWithNoPickLeavesNoPick() {
        val f = Fake()
        f.protonPicked = false; f.protonNow = null
        val out = MbOneTap.apply(MbOneTap.steps(plan(Settings(null, null, "DroidDeck-Proton-11-11.10", null, null)), bridge11, "DroidDeck-Proton-11-11.10", null, true), f, null, "Portal", "S10+", "d")
        assertTrue(f.protonPicked)
        MbOneTap.undo(out.applied, f)
        assertFalse("S10+ 11-15: Undo left an explicit 'default' pick where there was none", f.protonPicked)
    }

    @Test fun applyingTwiceNeverStacksModeLines() {
        val once = MbOneTap.presetWithMode("VKBRIDGE_LOCKSTEP=1\n", "safe")
        val twice = MbOneTap.presetWithMode(once, "performance")
        assertEquals(1, twice.lines().count { it.startsWith("VKBRIDGE_MODE=") })
        assertTrue(twice.contains("VKBRIDGE_LOCKSTEP=1"))
    }

    @Test fun theJournalIsWrittenBeforeAnyChangeAndAloneUndoesAKilledApply() {
        val f = Fake()
        f.presetText = "VKBRIDGE_LOCKSTEP=1\n"
        var journal: MbOneTap.Applied? = null
        var writesAtJournal = -1
        // the app dies at the preset write: only the Proton and launch options were changed
        val dying = object : MbOneTap.Store by f {
            override fun setPreset(text: String?) = throw IllegalStateException("killed")
        }
        MbOneTap.apply(MbOneTap.steps(plan(all), bridge11, "DroidDeck-Proton-11-11.10", change, true), dying, change, "Hades", "S10+", "d") {
            journal = it; writesAtJournal = f.writes.size
        }
        assertEquals("journal before the first write", 0, writesAtJournal)
        val back = MbOneTap.appliedOf(MbOneTap.appliedJson(journal!!))!!  // as read on the next start
        assertEquals(listOf(Kind.PROTON, Kind.LAUNCH, Kind.MODE, Kind.LAYER), back.set.map { it.kind })
        MbOneTap.undo(back, f)
        assertEquals(ProtonDefault.GameChoice(true, "Proton - Experimental"), f.protonNow)
        assertEquals("-dx11", f.launch)
        assertEquals("never touched, put back as it was", "VKBRIDGE_LOCKSTEP=1\n", f.presetText)
        assertNull(f.dxvkNow)
    }

    @Test fun aValueThatCannotBeReadIsNotChanged() {
        val f = Fake()
        f.presetText = "MINE=1\n"
        val blind = object : MbOneTap.Store by f { override fun preset(): String? = throw java.io.IOException("unreadable") }
        val out = MbOneTap.apply(MbOneTap.steps(plan(Settings(null, "safe", null, null, null)), bridge11, null, null, true), blind, null, "G", "S10+", "d")
        assertEquals(listOf(Skip.WRITE_FAILED), out.skipped.map { it.skip })
        assertEquals("MINE=1\n", f.presetText)
        assertFalse(out.applied.any)
    }

    @Test fun anOfflineDownloadIsSaidAsADownloadNotAWrite() {
        val f = Fake()
        val offline = object : MbOneTap.Store by f { override fun fetchDxvk(file: String): String? = throw IllegalStateException("Download failed") }
        val out = MbOneTap.apply(MbOneTap.steps(plan(all), bridge11, "DroidDeck-Proton-11-11.10", change, true), offline, change, "Portal", "S10+", "d")
        assertEquals("S10+ 11-15 offline: the card said 'couldn't be saved'", listOf(Skip.DOWNLOAD_FAILED), out.skipped.map { it.skip })
        assertEquals(listOf(Kind.PROTON, Kind.LAUNCH, Kind.MODE), out.applied.set.map { it.kind })
        assertNull("nothing half-written", f.dxvkNow)
    }

    @Test fun theJournalRoundTrips() {
        val a = MbOneTap.Applied(listOf(MbOneTap.Step(Kind.MODE, "safe"), MbOneTap.Step(Kind.LAUNCH, "%command% -novid")),
            MbOneTap.ProtonWas(false, null), MbRecommend.LaunchChange("", "%command% -novid"), "A=1\n", "dxvk-1.10.3-linux.wcp",
            MbOneTap.EnvWas(true, null), "{\"name\":\"x\"}")
        val b = MbOneTap.appliedOf(MbOneTap.appliedJson(a))!!
        assertEquals(a.set, b.set)
        assertEquals(a.protonBefore, b.protonBefore)
        assertEquals("", b.launch!!.now)
        assertEquals("A=1\n", b.presetBefore)
        assertEquals("dxvk-1.10.3-linux.wcp", b.dxvkBefore)
        assertEquals(MbOneTap.EnvWas(true, null), b.envBefore)
        assertNull("a broken entry is no Undo (logged)", MbOneTap.appliedOf("{broken"))
        assertTrue(MbOneTap.recordEmpty(MbOneTap.recordFile(null, "400", null)))
    }

    @Test fun startThroughSteamIsTakenOnce() {
        assertFalse(MbOneTap.ThroughSteamOnce.take("1145360"))
        MbOneTap.ThroughSteamOnce.request("1145360")
        assertTrue(MbOneTap.ThroughSteamOnce.take("1145360"))
        assertFalse("the player's Start without Steam is back for the start after", MbOneTap.ThroughSteamOnce.take("1145360"))
        MbOneTap.ThroughSteamOnce.request("220", now = 1_000L)
        assertFalse("a request the launch never reached expires", MbOneTap.ThroughSteamOnce.take("220", now = 1_000L + MbOneTap.ThroughSteamOnce.VALID_MS + 1))
    }

    @Test fun aStoreThatThrowsIsSaidNotSetAndTheRestGoesOn() {
        val f = object : MbOneTap.Store by Fake() {
            override fun setPreset(text: String?) = throw java.io.IOException("read-only")
        }
        val out = MbOneTap.apply(MbOneTap.steps(plan(all), bridge11, "DroidDeck-Proton-11-11.10", change, true), f, MbRecommend.LaunchChange("-dx11", "PROTON_LOG=1 %command%"), "Hades", "S10+", "d")
        assertEquals(listOf(Skip.WRITE_FAILED), out.skipped.map { it.skip })
        assertEquals(listOf(Kind.PROTON, Kind.LAUNCH, Kind.LAYER), out.applied.set.map { it.kind })
    }
}
