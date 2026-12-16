package com.droiddeck.launcher.frontend

import com.droiddeck.launcher.session.WinComponents
import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

/**
 * A player log (Trails in the Sky 251150, an Infinix MT6897): the automatic components step turned on 'vcredist2022_dll, d3dx9'
 * (app.log 'AutoComponents: ...: on by itself vcredist2022_dll, d3dx9') and the game drew a black background; his note says
 * 'Download D3DCompiler 43 to fix the black background', and his working run had d3dcompiler_43 added by hand (session.log
 * 'components vcredist2022_dll,d3dx9,d3dcompiler_43: 32 file(s) placed', Wine 'Loaded ...d3dcompiler_43.dll ... native'). Microsoft's
 * d3dx9 and d3dx11 DLLs compile their shaders through d3dcompiler_43; the component that places them (d3dx9.tar.xz) leaves it out.
 * So an automatic d3dx9 or d3dx11 pick brings d3dcompiler_43 with it; nothing else changes (only additions). And the missing-DLL
 * map knows the June 2010 DirectX family and the Visual C++ 2010-2015+ CRTs by the component ids the catalog has.
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class D3dCompilerPairTest {
    private fun ready(name: String) = WinComponents.Component(name, "", "", "ready", emptyList(),
        listOf(WinComponents.Step("override_dll", JSONObject().put("dll", "x").put("type", "native"))))

    private val catalog = listOf(ready("vcredist2022_dll"), ready("vcredist2022"), ready("d3dx9"), ready("d3dx11"), ready("d3dcompiler_43"))
        .associateBy { it.name }

    @Test fun trailsInTheSkysAutomaticD3dx9BringsD3dcompiler43() {
        val findings = listOf(
            WinCompSources.Finding("vcredist2022", "VC++ 2022", WinCompSources.Origin.STEAM, true),
            WinCompSources.Finding("d3dx9", "DirectX (June 2010)", WinCompSources.Origin.STEAM, true),
        )
        val picks = AutoComponents.autoPicks(findings, catalog)
        assertEquals(listOf("vcredist2022_dll", "d3dx9", "d3dcompiler_43"), picks.keys.toList())
        assertEquals("STEAM", picks.getValue("d3dcompiler_43").kind)
    }

    @Test fun d3dx11TooAndNothingIsTakenAway() {
        val d3dx11 = listOf(WinCompSources.Finding("d3dx11", "d3dx11_43", WinCompSources.Origin.GOG, true))
        assertEquals(listOf("d3dx11", "d3dcompiler_43"), AutoComponents.autoPicks(d3dx11, catalog).keys.toList())
        // no d3dx pick: no compiler; a catalog without it: the rest as before
        val vc = listOf(WinCompSources.Finding("vcredist2022", "VC++", WinCompSources.Origin.STEAM, true))
        assertEquals(listOf("vcredist2022_dll"), AutoComponents.autoPicks(vc, catalog).keys.toList())
        val without = catalog - "d3dcompiler_43"
        assertEquals(listOf("d3dx11"), AutoComponents.autoPicks(d3dx11, without).keys.toList())
        // a d3dx9 finding the player has to choose (not automatic) brings nothing by itself
        val folder = listOf(WinCompSources.Finding("d3dx9", "d3dx9_43.dll", WinCompSources.Origin.FOLDER, false))
        assertTrue(AutoComponents.autoPicks(folder, catalog).isEmpty())
    }

    @Test fun theDirectXJune2010FamilyAndTheCrtsMapToCatalogIds() {
        for (dll in listOf("d3dcompiler_43.dll", "D3DCompiler_43.dll")) assertEquals("d3dcompiler_43", DependencyDetector.componentForDll(dll))
        assertEquals("d3dcompiler_42", DependencyDetector.componentForDll("d3dcompiler_42.dll"))
        assertEquals("d3dcompiler_47", DependencyDetector.componentForDll("d3dcompiler_47.dll"))
        for (n in 24..43) assertEquals("d3dx9_$n", "d3dx9", DependencyDetector.componentForDll("d3dx9_$n.dll"))
        assertEquals("d3dx11", DependencyDetector.componentForDll("d3dx11_42.dll"))
        assertEquals("d3dx11", DependencyDetector.componentForDll("d3dx11_43.dll"))
        assertNull("no d3dx10 component in the catalog", DependencyDetector.componentForDll("d3dx10_43.dll"))
        assertEquals("xinput", DependencyDetector.componentForDll("xinput1_3.dll"))
        assertEquals("xaudio2.7", DependencyDetector.componentForDll("XAudio2_7.dll"))
        assertEquals("xact", DependencyDetector.componentForDll("x3daudio1_7.dll"))
        assertEquals("xact", DependencyDetector.componentForDll("xactengine3_7.dll"))
        assertEquals("vcredist2010", DependencyDetector.componentForDll("msvcp100.dll"))
        assertEquals("vcredist2012", DependencyDetector.componentForDll("msvcr110.dll"))
        assertEquals("vcredist2013", DependencyDetector.componentForDll("msvcp120.dll"))
        assertEquals("vcredist2022", DependencyDetector.componentForDll("msvcp140_1.dll"))
        assertEquals("vcredist2022", DependencyDetector.componentForDll("vcruntime140.dll"))
    }
}
