package com.droiddeck.launcher.ui

import com.droiddeck.launcher.frontend.Library
import com.droiddeck.launcher.stores.Store
import org.junit.Assert.assertEquals
import org.junit.Test

class WowOnlyLibraryTest {
    private fun entry(key: String, source: String) = LibraryEntry(key, source, key, null, null, true)

    private val all = listOf(
        entry("app:440", Library.SOURCE_STEAM),
        entry("app:bnet", Store.BATTLENET.id),
        entry("app:wow", Store.BATTLENET.id),
        entry("app:fp", Library.SOURCE_FOREVERPLUS),
        entry("app:old-fp", Library.ADDED),
        entry("app:gog", Store.GOG.id),
    )

    @Test fun onlyBattleNetAndWowForeverEntriesStay() {
        assertEquals(listOf("app:bnet", "app:wow", "app:fp"), WowOnlyLibrary.entries(all).map { it.key })
    }

    @Test fun tabsAreBattleNetThenWowForever() {
        assertEquals(listOf(Store.BATTLENET.id, Library.SOURCE_FOREVERPLUS), WowOnlyLibrary.sources(WowOnlyLibrary.entries(all)))
    }

    @Test fun battleNetStaysWithoutTheLauncherOrAnInstall() {
        assertEquals(listOf(Store.BATTLENET.id), WowOnlyLibrary.sources(emptyList()))
    }

    @Test fun wowForeverIsPickedFirstAndAKeptPickStays() {
        val sources = listOf(Store.BATTLENET.id, Library.SOURCE_FOREVERPLUS)
        assertEquals(Library.SOURCE_FOREVERPLUS, WowOnlyLibrary.source(LIBRARY_ALL, sources))
        assertEquals(Library.SOURCE_FOREVERPLUS, WowOnlyLibrary.source(Library.SOURCE_STEAM, sources))
        assertEquals(Store.BATTLENET.id, WowOnlyLibrary.source(Store.BATTLENET.id, sources))
        assertEquals(Store.BATTLENET.id, WowOnlyLibrary.source(LIBRARY_ALL, listOf(Store.BATTLENET.id)))
    }
}
