package com.droiddeck.launcher.core

import org.junit.Assert.*
import org.junit.Test

class GameEnvironmentEditRebaseTest {
    private val ns = GameEnvironment.NO_STEAM

    // The player's case: editor opened while Start without Steam was on; the app turned it off (needs the Steam client);
    // the player then changed another key of the same game in the editor. Start without Steam must stay off.
    @Test fun anEditToAnotherKeyKeepsAChangeMadeAfterTheEditorOpened() {
        val opened = GameEnvironment.Config().withEntries("4348910", mapOf(ns to "1", "FEX_TSOENABLED" to "0"))
        val fresh = GameEnvironment.Config().withEntries("4348910", mapOf("FEX_TSOENABLED" to "0"))
        val next = opened.withEntries("4348910", mapOf(ns to "1", "FEX_TSOENABLED" to "1"))
        val saved = GameEnvironment.rebase(opened, next, fresh)
        assertFalse(GameEnvironment.gameNoSteam(saved, "4348910"))
        assertEquals("1", saved.entries("4348910")["FEX_TSOENABLED"])
    }

    @Test fun otherGamesAndSharedChangedMeanwhileStay() {
        val opened = GameEnvironment.Config(shared = mapOf("A" to "1"))
        val fresh = GameEnvironment.Config(shared = mapOf("A" to "1", "B" to "2")).withEntries("7", mapOf("C" to "3"))
        val next = opened.withEntries("8", mapOf("D" to "4"))
        val saved = GameEnvironment.rebase(opened, next, fresh)
        assertEquals("2", saved.shared["B"]); assertEquals("3", saved.entries("7")["C"]); assertEquals("4", saved.entries("8")["D"])
    }

    @Test fun removalsUnsetsAndScopeClearsAreApplied() {
        val opened = GameEnvironment.Config(shared = mapOf("A" to "1", "B" to "2")).withEntries("9", mapOf("X" to "1", "Y" to "2"))
        val fresh = opened.withEntries("9", mapOf("X" to "1", "Y" to "2", "Z" to "3"))
        // A removed (inherit), B set to an explicit unset (null), game 9 cleared by the player
        val next = GameEnvironment.Config(shared = mapOf("B" to null))
        val saved = GameEnvironment.rebase(opened, next, fresh)
        assertFalse(saved.shared.containsKey("A"))
        assertTrue(saved.shared.containsKey("B")); assertNull(saved.shared["B"])
        // the player's clear removes what he saw (X, Y); Z arrived after he opened the editor and stays
        assertEquals(mapOf("Z" to "3"), saved.entries("9"))
    }

    @Test fun nothingChangedInTheEditorMeansFreshUnchanged() {
        val opened = GameEnvironment.Config().withEntries("1", mapOf(ns to "1"))
        val fresh = GameEnvironment.Config()
        assertEquals(fresh, GameEnvironment.rebase(opened, opened, fresh))
    }
}
