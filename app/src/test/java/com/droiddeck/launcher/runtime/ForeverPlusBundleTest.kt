package com.droiddeck.launcher.runtime

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

class ForeverPlusBundleTest {
    @get:Rule val temp = TemporaryFolder()

    private val opened = mutableListOf<String>()
    private fun assets(launcher: String?) = { name: String ->
        opened.add(name)
        when {
            name == ForeverPlusBundle.ASSET -> launcher?.byteInputStream()
            name.endsWith(".dll") -> ("dll " + name.substringAfterLast('/')).byteInputStream()
            else -> null
        }
    }

    @Test fun aBuildWithoutTheLauncherCopiesNothing() {
        val folder = File(temp.root, "WoW Forever+")
        assertNull(ForeverPlusBundle.stage(folder, "1", assets(null)))
        assertFalse(folder.exists())
    }

    @Test fun theLauncherAndDxvkAreCopiedOncePerInstall() {
        val folder = File(temp.root, "WoW Forever+")
        val exe = ForeverPlusBundle.stage(folder, "100", assets("launcher v1"))!!
        assertEquals(File(folder, ForeverPlusBundle.EXE), exe)
        assertEquals("launcher v1", exe.readText())
        for (dll in ForeverPlusBundle.DXVK_DLLS) assertEquals("dll $dll", File(folder, "arm64x/$dll").readText())
        assertEquals("100", File(folder, ForeverPlusBundle.STAMP).readText())
        assertTrue(folder.listFiles()!!.none { it.name.endsWith(".tmp") })

        // same install: nothing is read again
        opened.clear()
        assertEquals(exe, ForeverPlusBundle.stage(folder, "100", assets("launcher v2")))
        assertTrue(opened.isEmpty())
        assertEquals("launcher v1", exe.readText())

        // a new install copies the new launcher
        ForeverPlusBundle.stage(folder, "200", assets("launcher v2"))
        assertEquals("launcher v2", exe.readText())
        assertEquals("200", File(folder, ForeverPlusBundle.STAMP).readText())
    }

    @Test fun aDeletedLauncherIsCopiedAgain() {
        val folder = File(temp.root, "WoW Forever+")
        val exe = ForeverPlusBundle.stage(folder, "100", assets("launcher"))!!
        exe.delete()
        ForeverPlusBundle.stage(folder, "100", assets("launcher"))
        assertTrue(exe.isFile)
    }
}
