package com.droiddeck.launcher.frontend

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config
import java.io.File

/** A player log (an Epic game as a Steam shortcut, 3114322135): its launcher exe needed mfc110u.dll (Visual C++ 2012), which the
 *  prefix lacked; Wine said 'import_dll Library mfc110u.dll ... not found' (status c0000135). The start guard writes the missing DLL
 *  to <compat>/missing-dlls.json; the components step turns it into an automatic pick of the matching runtime for that game. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE) // org.json is Android's
class MissingDllsTest {
    @get:Rule val tmp = TemporaryFolder()

    @Test fun dllFamiliesMapToTheirRuntime() {
        assertEquals("vcredist2012", DependencyDetector.componentForDll("mfc110u.dll"))
        assertEquals("vcredist2012", DependencyDetector.componentForDll("MSVCR110.dll"))
        assertEquals("vcredist2013", DependencyDetector.componentForDll("msvcp120.dll"))
        assertEquals("vcredist2013", DependencyDetector.componentForDll("vcomp120.dll"))
        assertEquals("vcredist2022", DependencyDetector.componentForDll("vcruntime140_1.dll"))
        assertEquals("vcredist2022", DependencyDetector.componentForDll("msvcp140.dll"))
        assertEquals("vcredist2022", DependencyDetector.componentForDll("mfc140u.dll"))
        assertEquals("vcredist2010", DependencyDetector.componentForDll("msvcr100.dll"))
        assertEquals("vcredist2008", DependencyDetector.componentForDll("mfc90.dll"))
        assertEquals("vcredist2005", DependencyDetector.componentForDll("msvcr80.dll"))
        assertEquals("d3dx9", DependencyDetector.componentForDll("d3dx9_43.dll"))
        assertEquals("d3dx11", DependencyDetector.componentForDll("d3dx11_43.dll"))
        assertEquals("oalinst", DependencyDetector.componentForDll("OpenAL32.dll"))
        assertNull(DependencyDetector.componentForDll("steam_api.dll"))
        assertNull(DependencyDetector.componentForDll("msvcrt.dll"))
        assertNull(DependencyDetector.componentForDll("ucrtbase.dll"))
    }

    @Test fun theGuardsFileBecomesAutomaticFindingsForThatGameOnly() {
        val file = File(tmp.root, "missing-dlls.json")
        file.writeText("""{"version": 1, "games": {"3114322135": {"dlls": ["mfc110u.dll", "steam_api.dll"], "needed_by": "HobLauncher.exe", "at": 1}}}""")
        val found = WinCompSources.missingDlls(file, "3114322135")
        assertEquals(listOf("vcredist2012"), found.mapNotNull { it.component })
        val f = found.first { it.component == "vcredist2012" }
        assertEquals(WinCompSources.Origin.EXIT, f.origin)
        assertTrue(f.auto)
        assertEquals("mfc110u.dll", f.original)
        assertTrue(f.args.contains("HobLauncher.exe"))
        assertEquals(emptyList<WinCompSources.Finding>(), WinCompSources.missingDlls(file, "234140"))
        assertEquals(emptyList<WinCompSources.Finding>(), WinCompSources.missingDlls(File(tmp.root, "none.json"), "3114322135"))
        file.writeText("not json")
        assertEquals(emptyList<WinCompSources.Finding>(), WinCompSources.missingDlls(file, "3114322135"))
    }
}
