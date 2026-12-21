package com.droiddeck.launcher.session

import com.droiddeck.launcher.core.GameEnvironment
import com.droiddeck.launcher.frontend.AddedGames
import com.droiddeck.launcher.frontend.Library
import com.droiddeck.launcher.stores.epic.EpicClient
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import java.io.File

@RunWith(RobolectricTestRunner::class)
class NoSteamLaunchTest {
    private val context get() = RuntimeEnvironment.getApplication()

    @After fun clean() {
        File(context.filesDir, "game-environment.json").delete()
        NoSteamLaunch.names.clear()
    }

    private val steamGame = Library.SteamGame(413150, "Stardew Valley", null, "internal")
    private val shortcut = Library.SteamGame((2733369024L).toInt(), "Hogwarts Legacy", null, Library.ADDED, source = "epic")
    private val launcher = Library.SteamGame(EpicClient.LAUNCHER_APP_ID, Library.EPIC_LAUNCHER_NAME, null, Library.EPIC_LAUNCHER, source = "epic")

    @Test fun eachKindOfGameKeepsTheSettingUnderItsOwnId() {
        assertEquals("413150", NoSteamLaunch.scope(steamGame))
        assertEquals("2733369024", NoSteamLaunch.scope(shortcut))
        assertEquals(EpicClient.shortcutAppId.toString(), NoSteamLaunch.scope(launcher))
        assertNull(NoSteamLaunch.scope(Library.SteamGame(0, "nothing", null, "internal")))
    }

    @Test fun theSettingIsRememberedPerGame() {
        assertFalse(NoSteamLaunch.enabled(context, shortcut))
        GameEnvironmentStore.setGameNoSteam(context, "2733369024", true)
        assertTrue(NoSteamLaunch.enabled(context, shortcut))
        assertTrue(NoSteamLaunch.enabled(context, 2733369024L))
        assertFalse(NoSteamLaunch.enabled(context, steamGame))
        assertFalse(NoSteamLaunch.enabled(context, launcher))
        GameEnvironmentStore.setGameNoSteam(context, EpicClient.shortcutAppId.toString(), true)
        assertTrue(NoSteamLaunch.enabled(context, launcher))
        GameEnvironmentStore.setGameNoSteam(context, "2733369024", false)
        assertFalse(NoSteamLaunch.enabled(context, shortcut))
        assertTrue(GameEnvironment.gameNoSteam(GameEnvironmentStore.read(context), EpicClient.shortcutAppId.toString()))
    }

    @Test fun eachGameStartsInItsOwnProtonOrTheLauncherWithoutSteam() {
        val game = AddedGames.Game(
            File("/x/Hogwarts Legacy"), "Hogwarts Legacy", File("/x/Hogwarts Legacy/.droiddeck-launch.bat"),
            "/mnt/droiddeck-sd/Games/Epic/Hogwarts Legacy/.droiddeck-launch.bat", "/mnt/droiddeck-sd/Games/Epic/Hogwarts Legacy",
            2733369024L, 0L, emptyList(), source = "epic", launchOptions = "-windowed",
        )
        val added = NoSteamLaunch.command(shortcut, game)!!
        assertEquals(NoSteamLaunch.PROTON_RUN, added.program)
        assertEquals(
            listOf("--app", "2733369024", "--dir", game.guestDir, "--options", "-windowed", "--", game.guestExe),
            added.args,
        )
        val plain = NoSteamLaunch.addedCommand(AddedGames.Game(game.folder, game.name, game.exe, game.guestExe, game.guestDir, 2733369024L, 0L, emptyList(), source = "gog"))
        assertEquals(listOf("--app", "2733369024", "--dir", game.guestDir, "--", game.guestExe), plain.args)
        assertNull(NoSteamLaunch.command(shortcut, null))
        val steam = NoSteamLaunch.command(steamGame, null)!!
        assertEquals(listOf("--app", "413150"), steam.args)
        val epic = NoSteamLaunch.command(launcher, null)!!
        assertEquals(NoSteamLaunch.EPIC to listOf("run"), epic.program to epic.args)
    }

    @Test fun onlyAnAddedGameStartedFromItsOwnFilesHasItsFolderRead() {
        assertTrue(NoSteamLaunch.needsAddedGame(shortcut))
        assertFalse(NoSteamLaunch.needsAddedGame(Library.SteamGame(shortcut.appId, shortcut.name, null, Library.ADDED, source = com.droiddeck.launcher.stores.Store.BATTLENET.id)))
        assertFalse(NoSteamLaunch.needsAddedGame(steamGame))
        assertFalse(NoSteamLaunch.needsAddedGame(launcher))
    }

    @Test fun anAddedGameOwnedOnSteamUsesItsSteamIdForSettingsAndLaunch() {
        val routed = AddedGames.Game(
            File("/x/Stardew Valley"), "Stardew Valley", File("/x/Stardew Valley/Stardew Valley.exe"),
            "/mnt/droiddeck-sd/Games/Stardew Valley/Stardew Valley.exe", "/mnt/droiddeck-sd/Games/Stardew Valley",
            2733369024L, 413150L, emptyList(), steamAppId = 413150,
        )
        assertEquals(413150L, NoSteamLaunch.settingsId(routed))
        val entry = Library.SteamGame(413150, "Stardew Valley", null, Library.ADDED)
        assertEquals(NoSteamLaunch.settingsId(routed).toString(), NoSteamLaunch.scope(entry))
        val command = NoSteamLaunch.command(entry, routed)!!
        assertEquals(NoSteamLaunch.PROTON_RUN to listOf("--app", "413150"), command.program to command.args)
        val plain = AddedGames.Game(File("/x/a"), "a", File("/x/a/a.exe"), "/g/a.exe", "/g", 2733369024L, 0L, emptyList())
        assertEquals(2733369024L, NoSteamLaunch.settingsId(plain))
    }

    @Test fun theRunningSessionIsNamedAfterItsGame() {
        val command = NoSteamLaunch.command(steamGame, null)!!
        assertNull(NoSteamLaunch.nameFor(command.program, command.args))
        NoSteamLaunch.remember(command)
        assertEquals("Stardew Valley", NoSteamLaunch.nameFor(command.program, command.args))
        assertEquals(Library.EPIC_LAUNCHER_NAME, NoSteamLaunch.nameFor(NoSteamLaunch.EPIC, listOf("run")))
        assertNull(NoSteamLaunch.nameFor("/usr/bin/retroarch", emptyList()))
        assertNull(NoSteamLaunch.nameFor(NoSteamLaunch.PROTON_RUN, listOf("/x/a.exe")))
    }

    // a player log: a player's RE3 (added game 2426315322, Start without Steam on) closed on 'SteamAPI_Init() failed'; the notice
    // needs_steam turns the setting off for that game alone so its next start goes through the Steam session
    @Test fun aGameThatNeedsSteamStartsWithSteamNextTime() {
        val re3 = Library.SteamGame((2426315322L).toInt(), "RE3", null, Library.ADDED)
        GameEnvironmentStore.setGameNoSteam(context, "2426315322", true)
        GameEnvironmentStore.setGameNoSteam(context, "2733369024", true)
        assertTrue(NoSteamLaunch.enabled(context, re3))
        assertTrue(NoSteamLaunch.steamNeeded(context, "2426315322"))
        assertFalse(NoSteamLaunch.enabled(context, re3))
        assertTrue(NoSteamLaunch.enabled(context, shortcut))  // another game keeps its choice
        assertFalse(NoSteamLaunch.steamNeeded(context, "2426315322"))  // already off: nothing to say
        assertFalse(NoSteamLaunch.steamNeeded(context, ""))
        assertFalse(NoSteamLaunch.steamNeeded(context, "../x"))
        assertNull(NoSteamLaunch.withSteamNeeded(GameEnvironment.Config(), "413150"))
    }

    // Nexus: a WoW-only build has no Steam client; a game installed through Battle.net started through Steam and failed
    @Test fun aWowOnlyBuildStartsEveryGameWithoutSteamAndNeverSwitchesBack() {
        val wow = Library.SteamGame((2733369025L).toInt(), "World of Warcraft", null, Library.ADDED, source = "battlenet", storeId = "wow")
        com.droiddeck.launcher.core.WowOnly.on = true
        try {
            assertTrue(NoSteamLaunch.enabled(context, wow))
            assertTrue(NoSteamLaunch.enabled(context, steamGame))
            assertTrue(GameEnvironment.gameNoSteam(GameEnvironment.Config(), "2733369025"))
            assertFalse(GameEnvironment.gameNoSteam(GameEnvironment.Config(), ""))
            assertFalse(NoSteamLaunch.steamNeeded(context, "2733369025"))
            assertTrue(NoSteamLaunch.enabled(context, wow))
        } finally {
            com.droiddeck.launcher.core.WowOnly.on = false
        }
        assertFalse(NoSteamLaunch.enabled(context, wow))
    }

    // GH #50: controller as mouse and keyboard turned on for Penumbra (an added game) was on for every added game:
    // all of them run droiddeck-proton-run, and the key was the program alone
    @Test fun eachGameWithoutSteamKeepsItsOwnInputSettings() {
        val penumbra = NoSteamLaunch.sessionGameKey(NoSteamLaunch.PROTON_RUN, listOf("--app", "3011234567", "--dir", "/g/P", "--", "/g/P/Penumbra.exe"))
        val amnesia = NoSteamLaunch.sessionGameKey(NoSteamLaunch.PROTON_RUN, listOf("--app", "3029999999", "--", "/g/A/Amnesia.exe"))
        assertEquals("program:${NoSteamLaunch.PROTON_RUN}#3011234567", penumbra)
        assertTrue(penumbra != amnesia)
        com.droiddeck.launcher.session.SessionPrefs.setPadKbm(context, penumbra, true)
        assertTrue(com.droiddeck.launcher.session.SessionPrefs.padKbm(context, penumbra))
        assertFalse(com.droiddeck.launcher.session.SessionPrefs.padKbm(context, amnesia))
        assertEquals("program:${NoSteamLaunch.BATTLENET}#WOW", NoSteamLaunch.sessionGameKey(NoSteamLaunch.BATTLENET, listOf("launch", "WOW")))
        assertEquals("program:${NoSteamLaunch.EPIC}", NoSteamLaunch.sessionGameKey(NoSteamLaunch.EPIC, listOf("run")))
        assertEquals("program:/usr/bin/x", NoSteamLaunch.sessionGameKey("/usr/bin/x", listOf("--app", "../../x")))
        // touch gestures saved for the program before keep applying to its games until one has its own
        val old = com.droiddeck.launcher.input.TouchGestureConfig().copy(longPressEnabled = true, longPressDelay = 777)
        com.droiddeck.launcher.input.GesturePrefs.save(context, "program:${NoSteamLaunch.PROTON_RUN}", old)
        assertEquals(old.toJson(), com.droiddeck.launcher.input.GesturePrefs.read(context, amnesia).toJson())
        com.droiddeck.launcher.input.GesturePrefs.save(context, penumbra, old.copy(longPressDelay = 555))
        assertEquals(555, com.droiddeck.launcher.input.GesturePrefs.read(context, penumbra).longPressDelay)
        assertEquals(777, com.droiddeck.launcher.input.GesturePrefs.read(context, amnesia).longPressDelay)
        context.getSharedPreferences("touch_gestures", android.content.Context.MODE_PRIVATE).edit().clear().commit()
    }
}
