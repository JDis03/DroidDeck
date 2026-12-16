package com.droiddeck.launcher.mblibrary

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/** Last played first, two pills + a filter menu, one sync chip, "Installed". */
class MbListPageTest {
    private fun game(id: String, appId: Int?) = Game(id, appId, id.replaceFirstChar { it.uppercase() }, emptyList(), 2020, null, null, emptyList())
    private fun view(g: Game) = GameView(g, Badge.UNTESTED, null, emptyList(), emptyList(), 0)
    private val views = listOf(view(game("alpha", 1)), view(game("bravo", 2)), view(game("charlie", 3)), view(game("delta", null)), view(game("echo", 5)))
    private fun ids(v: List<GameView>) = v.map { it.game.id }

    @Test fun lastPlayedIsTheFirstFilterThenAllAndTheRestAreInTheMenu() {
        assertEquals(listOf(Filter.RECENT, Filter.ALL), MbFilters.PILLS)
        assertEquals(listOf(Filter.MINE, Filter.WORKS, Filter.F60, Filter.UNTESTED, Filter.WANT), MbFilters.MENU)
        assertEquals("every filter is reachable once", Filter.entries.toSet(), (MbFilters.PILLS + MbFilters.MENU).toSet())
        assertEquals(Filter.RECENT, MbFilters.ALL_IN_ORDER.first())
        assertEquals(Filter.RECENT, Filter.of("recent"))
        assertEquals("old saved keys still read", Filter.MINE, Filter.of("mine"))
        assertTrue(MbFilters.inMenu(Filter.F60))
        assertFalse(MbFilters.inMenu(Filter.ALL))
    }

    @Test fun theTabOpensOnLastPlayed() {
        // The MaliBridge tab opens on Last played by default (every fresh open, not the last saved filter)
        assertEquals(Filter.RECENT, MbFilters.START)
        assertEquals(Filter.RECENT, MbFilters.start(views, setOf(1)))
        assertEquals(Filter.RECENT, MbFilters.start(views, setOf(1, 77)))
        // nothing installed that the list has: Last played would be an empty page, so All
        assertEquals(Filter.ALL, MbFilters.start(views, emptySet()))
        assertEquals(Filter.ALL, MbFilters.start(views, setOf(77)))
    }

    @Test fun lastPlayedShowsInstalledGamesNewestFirst() {
        val installed = setOf(1, 2, 3)
        val played = mapOf(1 to 1_000L, 3 to 5_000L, 2 to 0L)
        val shown = MbMatch.filter(views, Filter.RECENT, "", installed, emptySet(), played)
        assertEquals("installed games only", setOf("alpha", "bravo", "charlie"), ids(shown).toSet())
        assertEquals("the app's own last-played times, newest first; never played after, by name",
            listOf("charlie", "alpha", "bravo"), ids(MbMatch.recentOrder(shown, played)))
        assertEquals(listOf("charlie"), ids(MbMatch.filter(views, Filter.RECENT, "char", installed, emptySet(), played)))
        // the old call shape keeps working for the other filters
        assertEquals(listOf("alpha"), ids(MbMatch.filter(views, Filter.MINE, "", setOf(1), emptySet())))
    }

    @Test fun oneSyncChipThatChecksWhenTapped() {
        val ok = MbSyncChip.of(checking = false, kind = MbStatusKind.UPDATED, sessionRunning = false)
        assertTrue("tap = check now", ok.tappable)
        assertFalse(ok.warn)
        assertTrue(MbSyncChip.of(false, MbStatusKind.FAILED, false).warn)
        assertTrue(MbSyncChip.of(false, MbStatusKind.OFFLINE, false).tappable)
        assertFalse("no check while a game runs", MbSyncChip.of(false, MbStatusKind.OFFLINE, true).tappable)
        assertFalse("no second check while one runs", MbSyncChip.of(true, MbStatusKind.UPDATED, false).tappable)
        assertEquals(MbSyncChip.Shows.CHECKING, MbSyncChip.of(true, MbStatusKind.UPDATED, false).shows)
        assertEquals(MbSyncChip.Shows.STATUS, MbSyncChip.of(false, MbStatusKind.BUNDLED, false).shows)
        assertEquals(MbSyncChip.Shows.NOTHING, MbSyncChip.of(false, null, false).shows)
    }

    @Test fun theFilterRowTakesTwoLinesOnlyWhereItDoesNotFit() {
        // two panes: the list pane is narrow (204-286 dp): pills on one line, the filter menu + sync chip on the next
        assertEquals(2, MbLayout.of(1180, 738).filterRowLines)
        assertEquals(2, MbLayout.of(800, 360).filterRowLines)
        assertEquals(2, MbLayout.of(915, 412).filterRowLines)
        // one pane, room for all four: one line
        assertEquals(1, MbLayout.of(800, 1280).filterRowLines)
        assertEquals(1, MbLayout.of(640, 480).filterRowLines)
        // a phone held upright: two
        assertEquals(2, MbLayout.of(360, 800).filterRowLines)
        assertEquals(2, MbLayout.of(480, 360).filterRowLines)
    }
}
