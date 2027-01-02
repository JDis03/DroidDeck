package com.droiddeck.launcher.runtime

import com.droiddeck.launcher.frontend.GameRemoval
import com.droiddeck.launcher.frontend.Library
import com.droiddeck.launcher.session.NoSteamLaunch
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

    private fun assets(launcher: String?) = { name: String -> if (name == ForeverPlusBundle.ASSET) launcher?.byteInputStream() else null }

    private fun rootWithDxvk(): File {
        val root = temp.newFolder("rootfs")
        for (dll in ForeverPlusBundle.DXVK_DLLS) File(root, "usr/local/lib/droiddeck/dxvk-mali-arm64x/$dll").apply { parentFile!!.mkdirs() }.writeText("mali $dll")
        return root
    }

    @Test fun aBuildWithoutTheLauncherStagesNothing() {
        val root = rootWithDxvk()
        assertNull(ForeverPlusBundle.stage(root, assets(null)))
        assertFalse(File(root, ForeverPlusBundle.GUEST_DIR.removePrefix("/")).exists())
    }

    @Test fun theLauncherAndDxvkAreStagedInTheRootfsAndUpdated() {
        val root = rootWithDxvk()
        val exe = ForeverPlusBundle.stage(root, assets("launcher v1"))!!
        assertEquals(File(root, ForeverPlusBundle.GUEST_EXE.removePrefix("/")), exe)
        assertEquals("launcher v1", exe.readText())
        for (dll in ForeverPlusBundle.DXVK_DLLS) assertEquals("mali $dll", File(exe.parentFile, "arm64x/$dll").readText())
        assertTrue(exe.parentFile!!.walk().none { it.name.endsWith(".tmp") })
        ForeverPlusBundle.stage(root, assets("launcher v2"))
        assertEquals("launcher v2", exe.readText())
    }

    @Test fun aNewDxvkOfTheSameSizeReplacesTheOldOne() {
        val root = rootWithDxvk()
        val staged = File(ForeverPlusBundle.stage(root, assets("launcher"))!!.parentFile, "arm64x/dxgi.dll")
        val source = root.walk().first { it.name == "dxgi.dll" && it != staged }
        source.writeText("MALI dxgi.dll")
        ForeverPlusBundle.stage(root, assets("launcher"))
        assertEquals("MALI dxgi.dll", staged.readText())
    }

    @Test fun itsEntryOpensTheLauncherInItsOwnPrefixWithoutSteam() {
        val game = Library.SteamGame(
            appId = ForeverPlusBundle.APP_ID.toInt(), name = ForeverPlusBundle.NAME, art = null,
            library = Library.FOREVERPLUS_LAUNCHER, gameId = ForeverPlusBundle.APP_ID, source = Library.SOURCE_FOREVERPLUS,
        )
        val command = NoSteamLaunch.command(game, null)!!
        assertEquals(NoSteamLaunch.PROTON_RUN, command.program)
        assertEquals(listOf("--prefix", "2596113180", "--tool", "DroidDeck-Proton-11-19.12", "/usr/local/lib/droiddeck/foreverplus/ForeverPlus-Mali.exe"), command.args)
        assertEquals("2596113180", NoSteamLaunch.scope(game))
        assertEquals("2596113180", game.profileKey)
        assertEquals(GameRemoval.Kind.LAUNCHER, GameRemoval.kind(game))
    }

    @Test fun itsProtonIsInstalledOnlyWhenTheBuildCarriesTheLauncherAndItIsMissing() {
        val key = com.droiddeck.launcher.session.ProtonExtras::versionKey
        assertEquals("DroidDeck-Proton-11-19.12", ForeverPlusBundle.protonToInstall(true, listOf("DroidDeck-Proton-11-11.10"), key))
        assertNull(ForeverPlusBundle.protonToInstall(true, listOf("DroidDeck-Proton-11-11.10", "DroidDeck-Proton 11-19.12"), key))
        // a phone with the build an earlier Nexus used gets the new one too
        assertEquals("DroidDeck-Proton-11-19.12", ForeverPlusBundle.protonToInstall(true, listOf("DroidDeck-Proton 11-12.1"), key))
        assertNull(ForeverPlusBundle.protonToInstall(false, listOf("DroidDeck-Proton-11-11.10"), key))
    }

    @Test fun itsTabFollowsBattleNetOnlyWhenItsEntryIsListed() {
        val tabs = listOf("favorites", "steam", "battlenet", "added")
        assertEquals(tabs, com.droiddeck.launcher.ui.withForeverPlusTab(tabs, emptyList()))
        val entry = com.droiddeck.launcher.ui.LibraryEntry("fp", Library.SOURCE_FOREVERPLUS, ForeverPlusBundle.NAME, null, null, true)
        assertEquals(listOf("favorites", "steam", "battlenet", "foreverplus", "added"), com.droiddeck.launcher.ui.withForeverPlusTab(tabs, listOf(entry)))
        assertEquals(listOf("steam", "foreverplus"), com.droiddeck.launcher.ui.withForeverPlusTab(listOf("steam"), listOf(entry)))
    }
}
