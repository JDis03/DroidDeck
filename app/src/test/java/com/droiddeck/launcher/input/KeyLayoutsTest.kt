package com.droiddeck.launcher.input

import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** Layout ids, the Auto choice and the shipped keymap/char-table assets (android-free: runs by tools/host-test/run-pure.sh and by gradle). */
class KeyLayoutsTest {
    private val assets = File("src/main/assets/wayland")

    @Test fun usIsTheDefaultAndKeepsTheShippedKeymap() {
        assertEquals("us", KeyLayouts.DEFAULT)
        assertEquals("wayland/keymap.xkb", KeyLayouts.keymapAsset("us"))
        assertEquals("wayland/keymap.xkb", KeyLayouts.keymapAsset("klingon"))
        assertEquals("wayland/keymap.xkb", KeyLayouts.keymapAsset(null))
        assertEquals("wayland/layouts/fr.xkb", KeyLayouts.keymapAsset("fr"))
    }

    @Test fun theOfferedListIsTheOnesPlayersAskedFor() {
        val wanted = listOf("us", "gb", "fr", "be", "de", "ch", "es", "it", "pt", "br", "se", "no", "dk", "fi", "pl", "cz", "tr", "ru", "ar", "jp")
        assertEquals(wanted, KeyLayouts.IDS)
    }

    @Test fun autoFollowsTheHardwareKeyboardThenTheSystemLanguage() {
        assertEquals("fr", KeyLayouts.resolve("auto", "fr-FR", "en-US"))
        assertEquals("de", KeyLayouts.resolve("auto", null, "de-DE"))
        assertEquals("us", KeyLayouts.resolve("auto", null, null))
        assertEquals("us", KeyLayouts.resolve("auto", "", "xx"))
        assertEquals("be", KeyLayouts.resolve("auto", "fr-BE", null))
        assertEquals("gb", KeyLayouts.resolve("auto", "en-GB", null))
        assertEquals("br", KeyLayouts.resolve("auto", "pt-BR", null))
        assertEquals("pt", KeyLayouts.resolve("auto", "pt-PT", null))
        assertEquals("ch", KeyLayouts.resolve("auto", "de-CH", null))
        assertEquals("se", KeyLayouts.resolve("auto", "sv-SE", null))
        assertEquals("no", KeyLayouts.resolve("auto", "nb-NO", null))
        assertEquals("jp", KeyLayouts.resolve("auto", "ja-JP", null))
    }

    @Test fun aChosenLayoutWinsOverAutoSignalsAndUnknownFallsBackToUs() {
        assertEquals("fr", KeyLayouts.resolve("fr", "de-DE", "de-DE"))
        assertEquals("us", KeyLayouts.resolve("us", "fr-FR", "fr-FR"))
        assertEquals("us", KeyLayouts.resolve("klingon", "fr-FR", null))
        assertEquals("us", KeyLayouts.resolve(null, "fr-FR", null))
    }

    @Test fun everyOfferedLayoutShipsAKeymapAndACharTable() {
        for (id in KeyLayouts.IDS.filter { it != "us" }) {
            val xkb = File(assets, "layouts/$id.xkb")
            assertTrue("$id.xkb missing", xkb.isFile)
            val text = xkb.readText()
            assertTrue("$id: not a full keymap", text.startsWith("xkb_keymap {") && text.contains("xkb_symbols") && text.contains("xkb_types"))
            val table = KeyLayouts.parseTable(File(assets, "layouts/$id.keys").readLines())
            assertTrue("$id: table too small", table.size > 60)
            assertNotNull("$id: no space", table[' '.code])
        }
        assertTrue(File(assets, "keymap.xkb").isFile)
    }

    @Test fun frenchTableIsAzerty() {
        val fr = KeyLayouts.parseTable(File(assets, "layouts/fr.keys").readLines())
        assertEquals(KeyLayouts.Key(16, 0), fr['a'.code])   // the key in the Q position of a PC keyboard
        assertEquals(KeyLayouts.Key(30, 0), fr['q'.code])
        assertEquals(KeyLayouts.Key(17, 0), fr['z'.code])
        assertEquals(KeyLayouts.Key(2, 1), fr['1'.code])    // digits are Shift on a French keyboard
        assertEquals(KeyLayouts.Key(2, 0), fr['&'.code])
        assertEquals(KeyLayouts.Key(11, 2), fr['@'.code])   // AltGr+0
        assertNull(fr['€'.code]?.takeIf { it.level == 0 })
    }

    @Test fun germanTableSwapsYAndZ() {
        val de = KeyLayouts.parseTable(File(assets, "layouts/de.keys").readLines())
        assertEquals(KeyLayouts.Key(44, 0), de['y'.code])
        assertEquals(KeyLayouts.Key(21, 0), de['z'.code])
    }

    @Test fun parseTableSkipsBadLinesAndKeepsTheFirstEntryPerChar() {
        val t = KeyLayouts.parseTable(listOf("97\t16\t0", "garbage", "97\t30\t1", "", "98\t48\t0"))
        assertEquals(2, t.size)
        assertEquals(KeyLayouts.Key(16, 0), t[97])
    }

    @Test fun everyLayoutHasAReadableName() {
        for (id in KeyLayouts.IDS) assertTrue("$id has no name", !KeyLayouts.NAMES[id].isNullOrBlank())
        assertEquals("Fran\u00e7ais (AZERTY)", KeyLayouts.NAMES["fr"])
        assertEquals("English (US)", KeyLayouts.NAMES["us"])
    }
}
