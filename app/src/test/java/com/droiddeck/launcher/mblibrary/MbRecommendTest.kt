package com.droiddeck.launcher.mblibrary

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class MbRecommendTest {
    private fun result(dev: String, lo: Double?, set: Settings?) =
        Result(dev, "playable", lo, lo?.plus(10), false, false, "own_test", "owner", "2026-11-10", "0.5.6", "", null, set)

    private val full = Settings("1280x720", "safe", "DroidDeck-Proton-11-11.10", "dxvk 3.2.0", "Most options: Low")

    private fun view(badge: Badge, own: List<Result> = emptyList(), similar: List<Result> = emptyList(), all: List<Result> = own + similar): GameView {
        val g = Game("hades", 1145360, "Hades", emptyList(), 2020, null, null, all)
        return GameView(g, badge, (own + similar + all).firstOrNull(), own, similar, all.size)
    }

    @Test fun takesTheBestMatchingResultThatCarriesSettings() {
        val v = view(Badge.YOURS, own = listOf(result("s10", 60.0, null), result("s10b", 40.0, full)))
        val p = MbRecommend.of(v)!!
        assertEquals("s10b", p.from.deviceId)
        assertEquals("DroidDeck-Proton-11-11.10", p.proton)
        assertEquals(listOf(MbRecommend.Kind.PROTON, MbRecommend.Kind.RESOLUTION, MbRecommend.Kind.MODE, MbRecommend.Kind.LAYER, MbRecommend.Kind.IN_GAME), p.items.map { it.kind })
        val oneTap = p.items.filter { it.oneTap }.map { it.kind }
        assertEquals("Proton, mode and a DXVK with its version are set in one tap",
            listOf(MbRecommend.Kind.PROTON, MbRecommend.Kind.MODE, MbRecommend.Kind.LAYER), oneTap)
        assertTrue("resolution and in-game settings stay shown for the player to set",
            p.items.filter { it.kind == MbRecommend.Kind.RESOLUTION || it.kind == MbRecommend.Kind.IN_GAME }.none { it.oneTap })
        assertTrue(p.canApply)
    }

    @Test fun launchOptionsAreRecommendedAndOneTap() {
        val lo = Settings(null, null, null, null, null, "PROTON_USE_WINED3D=1 %command%")
        val p = MbRecommend.of(view(Badge.YOURS, own = listOf(result("s10", 50.0, lo))))!!
        assertEquals(listOf(MbRecommend.Kind.LAUNCH), p.items.map { it.kind })
        assertTrue("launch options are set for the player, after asking", p.items.single().oneTap)
        assertTrue("one-tap without a Proton too", p.canApply)
        assertEquals("PROTON_USE_WINED3D=1 %command%", p.launch)
        val both = Settings("1280x720", "safe", "DroidDeck-Proton-11-11.10", "dxvk 3.2.0", "Most options: Low", "A=1 %command%")
        assertEquals(listOf(MbRecommend.Kind.PROTON, MbRecommend.Kind.LAUNCH, MbRecommend.Kind.RESOLUTION, MbRecommend.Kind.MODE, MbRecommend.Kind.LAYER, MbRecommend.Kind.IN_GAME),
            MbRecommend.of(view(Badge.YOURS, own = listOf(result("s10", 50.0, both))))!!.items.map { it.kind })
    }

    @Test fun applyingLaunchOptionsChangesOnlyWhatDiffersAndNeverWhatItCouldNotRead() {
        val c = MbRecommend.launchChange("", "A=1 %command%")!!
        assertEquals("", c.now)
        assertEquals("A=1 %command%", c.wanted)
        assertEquals("-dx11", MbRecommend.launchChange("-dx11", "A=1 %command%")!!.now)
        assertNull("the same options (spaces aside): nothing to change", MbRecommend.launchChange(" A=1 %command%", "A=1 %command% "))
        assertNull("nothing recommended: nothing to change", MbRecommend.launchChange("-dx11", " "))
        assertNull(MbRecommend.launchChange("-dx11", null))
        assertNull("this game's options could not be read: never overwrite them", MbRecommend.launchChange(null, "A=1 %command%"))
    }

    @Test fun similarGpuResultsCountButOtherGpusDoNot() {
        val sim = MbRecommend.of(view(Badge.SIMILAR, similar = listOf(result("x", 30.0, Settings("1280x720", null, null, null, null)))))!!
        assertEquals(listOf(MbRecommend.Kind.RESOLUTION), sim.items.map { it.kind })
        assertFalse("nothing one-tap with only a resolution", sim.canApply)
        assertNull("results from other GPUs are no advice for this device", MbRecommend.of(view(Badge.ELSEWHERE, all = listOf(result("y", 60.0, full)))))
        assertNull(MbRecommend.of(view(Badge.UNTESTED)))
        assertNull("results without settings: none", MbRecommend.of(view(Badge.YOURS, own = listOf(result("s10", 60.0, null)))))
        assertNull("an empty settings block is none too", MbRecommend.of(view(Badge.YOURS, own = listOf(result("s10", 60.0, Settings(null, null, null, null, null))))))
    }

    @Test fun modeAndLayerAreOneTapOnlyWhenTheAppCanSetThem() {
        fun kinds(set: Settings) = MbRecommend.of(view(Badge.YOURS, own = listOf(result("s10", 50.0, set))))!!.items.associate { it.kind to it.oneTap }
        assertEquals(true, kinds(Settings(null, "performance", null, null, null))[MbRecommend.Kind.MODE])
        assertEquals(true, kinds(Settings(null, "safe", null, null, null))[MbRecommend.Kind.MODE])
        assertEquals("a mode the bridge does not know is shown only", false, kinds(Settings(null, "turbo", null, null, null))[MbRecommend.Kind.MODE])
        assertEquals(true, kinds(Settings(null, null, null, "dxvk 2.6.2", null))[MbRecommend.Kind.LAYER])
        assertEquals(true, kinds(Settings(null, null, null, "DXVK-1.10.3", null))[MbRecommend.Kind.LAYER])
        assertEquals(true, kinds(Settings(null, null, null, "WineD3D", null))[MbRecommend.Kind.LAYER])
        assertEquals("a DXVK without its version is shown only", false, kinds(Settings(null, null, null, "dxvk", null))[MbRecommend.Kind.LAYER])
        assertEquals("vkd3d is shown only", false, kinds(Settings(null, null, null, "vkd3d-proton 3.1.0", null))[MbRecommend.Kind.LAYER])
        assertEquals(false, kinds(Settings("1280x720", null, null, null, null))[MbRecommend.Kind.RESOLUTION])
        assertEquals(false, kinds(Settings(null, null, null, null, "Most options: Low"))[MbRecommend.Kind.IN_GAME])
        assertTrue("a mode alone can be applied", MbRecommend.of(view(Badge.YOURS, own = listOf(result("s10", 50.0, Settings(null, "safe", null, null, null)))))!!.canApply)
    }
}
