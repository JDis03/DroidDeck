package com.droiddeck.launcher.input

import android.content.Context
import org.junit.Assert.*
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

/**
 * Ledger 354 (a player, 11-17): "i managed to create layouts per game, but i can't add it to the game config layer. basically each
 * time i boot a game, i have to select the correct input layout (unless the last game i played, was this one)."
 * A profile picked in the session while a game has focus is kept for that game and comes back when that game has focus again;
 * a game with no choice of its own gets the last one picked (as before). The per-game choices live beside the library (not in
 * its JSON), so an older build reading the library still validates it (a test build -> release downgrade keeps the library).
 * The new calls are reached by name so this test compiles on a build without them and fails on its first assertion there.
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34], manifest = Config.NONE)
class InputGameSelectionTest {
    private val context: Context get() = RuntimeEnvironment.getApplication()
    private val prefs get() = context.getSharedPreferences("input-profiles", Context.MODE_PRIVATE)
    @Before fun reset() {
        for (name in listOf("input-profiles", "input-surfaces", "controller")) context.getSharedPreferences(name, Context.MODE_PRIVATE).edit().clear().commit()
    }

    private fun m(name: String) = InputLibraries::class.java.methods.firstOrNull { it.name == name }
        .also { assertNotNull("InputLibraries.$name: a layout picked while a game has focus is kept for that game (ledger 354)", it) }!!
    private fun forGame(game: String?, library: InputLibrary) = m("forGame").invoke(InputLibraries, context, game, library) as InputLibrary
    private fun remember(game: String, library: InputLibrary) { m("rememberGameSelection").invoke(InputLibraries, context, game, library.selection(false)) }

    /** What the session's input picker does: the change on the game's view of the library, then kept for that game. */
    private fun pick(game: String, change: (InputLibrary) -> InputLibrary): InputLibrary {
        val result = InputLibraries.update(context) { change(forGame(game, it)) }
        remember(game, result)
        return result
    }

    private fun twoProfiles(): InputLibrary = InputLibraries.update(context) { it.duplicateProfile(InputProfile.GAME, "Terraria pad", newId = "p-terraria") }

    @Test fun eachGameGetsBackTheProfilePickedForIt() {
        twoProfiles()
        pick("105600") { it.selectProfile(false, "p-terraria") }
        pick("489830") { it.selectProfile(false, InputProfile.GAME) }
        val saved = InputLibraries.read(context)
        assertEquals("p-terraria", forGame("105600", saved).activeId(false))
        assertEquals(InputProfile.GAME, forGame("489830", saved).activeId(false))
        // no choice of its own: the last one picked, as before
        assertEquals(InputProfile.GAME, forGame("620", saved).activeId(false))
        assertEquals(InputProfile.GAME, forGame(null, saved).activeId(false))
        // the desktop's choice is not touched by a game's
        assertEquals(saved.activeId(true), forGame("105600", saved).activeId(true))
    }

    @Test fun aPartPickedForAGameStartsFromThatGamesProfile() {
        twoProfiles()
        pick("105600") { it.selectProfile(false, "p-terraria") }
        pick("489830") { it.selectProfile(false, InputProfile.GAME) }
        val physical = InputLibraries.read(context).bindings.first { it.physical }.id
        pick("105600") { it.selectPart(false, InputRole.PHYSICAL, physical) }
        val g = forGame("105600", InputLibraries.read(context))
        assertEquals("p-terraria", g.selection(false).profile)
        assertEquals(physical, g.selection(false).parts[InputRole.PHYSICAL])
    }

    @Test fun aChoiceWhoseProfileWasRemovedFallsBackInsteadOfBreaking() {
        twoProfiles()
        pick("105600") { it.selectProfile(false, "p-terraria") }
        pick("489830") { it.selectProfile(false, InputProfile.GAME) }
        InputLibraries.update(context) { it.removeProfile("p-terraria") }
        val saved = InputLibraries.read(context)
        assertEquals(InputProfile.GAME, forGame("105600", saved).activeId(false))
    }

    @Test fun theLibraryJsonStaysReadableByOlderBuilds() {
        twoProfiles()
        pick("105600") { it.selectProfile(false, "p-terraria") }
        val raw = prefs.getString("library", null)!!
        assertFalse("per-game choices must not be in the library JSON: older builds only accept the game/desktop keys", raw.contains("105600"))
        val doc = org.json.JSONObject(raw).getJSONObject("selections")
        assertTrue(doc.keys().asSequence().all { it == InputProfile.GAME || it == InputProfile.DESKTOP })
    }

    @Test fun atMost256GamesAreKeptTheNewestWin() {
        twoProfiles()
        for (i in 1..300) pick("g$i") { it.selectProfile(false, if (i % 2 == 0) "p-terraria" else InputProfile.GAME) }
        pick("g2") { it.selectProfile(false, "p-terraria") } // used again: stays
        pick("g301") { it.selectProfile(false, InputProfile.GAME) }
        val saved = InputLibraries.read(context)
        assertEquals("p-terraria", forGame("g300", saved).activeId(false))
        assertEquals("p-terraria", forGame("g2", saved).activeId(false))
        // g4 is among the oldest: dropped, so it gets the last one picked (g301's)
        assertEquals(InputProfile.GAME, forGame("g4", saved).activeId(false))
    }
}
