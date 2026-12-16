package com.droiddeck.launcher.session

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.w3c.dom.Element
import java.io.File
import javax.xml.parsers.DocumentBuilderFactory

/**
 * Proton list texts seen on the S10+ (INT64A 11-15): the install confirm named the tool twice ('Install DroidDeck-Proton
 * DroidDeck-Proton-11-12.8?'), an untested DroidDeck-Proton build was listed as '(Compatible)' next to 'Not tested with
 * MaliBridge', and 'Remove old DroidDeck-Proton versions' wrapped to three lines under the list.
 */
class ProtonLabelsTest {
    @Test fun theInstallTitleNamesTheToolOnce() {
        assertEquals("DroidDeck-Proton-11-12.8", ProtonExtras.releaseTitle("DroidDeck-Proton", "DroidDeck-Proton-11-12.8"))
        assertEquals("GE-Proton11-12", ProtonExtras.releaseTitle("GE-Proton", "GE-Proton11-12"))
        // a tag that does not name the tool keeps it in front
        assertEquals("proton-cachyos cachyos-10.0-sunset-slr", ProtonExtras.releaseTitle("proton-cachyos", "cachyos-10.0-sunset-slr"))
    }

    @Test fun onlyDroidDeckProtonBuildsOutsideTheValidatedListAndImportsAreUntested() {
        val validated = ProtonExtras.VALIDATED_OWN
        assertTrue(ProtonExtras.untestedBuild("DroidDeck-Proton-11-12.8", imported = false, validated = validated))
        assertFalse(ProtonExtras.untestedBuild("DroidDeck-Proton-11-11.10", imported = false, validated = validated))
        assertFalse(ProtonExtras.untestedBuild("DroidDeck-Proton-11-11.11", imported = false, validated = validated))
        assertFalse(ProtonExtras.untestedBuild("GE-Proton11-12", imported = false, validated = validated))
        assertTrue(ProtonExtras.untestedBuild("my-proton", imported = true, validated = validated))
        // no pin (DD_PROTON_PIN=off): nothing is called untested
        assertFalse(ProtonExtras.untestedBuild("DroidDeck-Proton-11-12.8", imported = false, validated = null))
    }

    @Test fun anUntestedBuildLosesTheCompatibleMarkAndOthersKeepIt() {
        assertEquals("DroidDeck-Proton 11-12.8", ProtonExtras.listName("DroidDeck-Proton 11-12.8 (Compatible)", untested = true, compatLabel = "Compatible"))
        assertEquals("DroidDeck-Proton 11-11.11 (Compatible)", ProtonExtras.listName("DroidDeck-Proton 11-11.11 (Compatible)", untested = false, compatLabel = "Compatible"))
        // the guest writes the label in the app's language
        assertEquals("DroidDeck-Proton 11-12.8", ProtonExtras.listName("DroidDeck-Proton 11-12.8 (兼容)", untested = true, compatLabel = "兼容"))
        // a name without the mark (not adopted yet) is left as it is
        assertEquals("int64a_ge_arm64 (test)", ProtonExtras.listName("int64a_ge_arm64 (test)", untested = true, compatLabel = "Compatible"))
    }

    @Test fun anUntestedBuildAlsoLosesTheNotTestedMarkTheGuestNowGivesIt() {
        // Steam's menu (guest display_name) now says '(Not tested with MaliBridge)' for such a build; the row says it in its detail
        assertEquals("DroidDeck-Proton 11-12.8", ProtonExtras.listName("DroidDeck-Proton 11-12.8 (Not tested with MaliBridge)",
            untested = true, compatLabel = "Compatible", untestedLabel = "Not tested with MaliBridge"))
        assertEquals("my-proton", ProtonExtras.listName("my-proton (未经 MaliBridge 测试)", untested = true, compatLabel = "兼容",
            untestedLabel = "未经 MaliBridge 测试"))
        // a tested build's name is never touched
        assertEquals("DroidDeck-Proton 11-11.11 (Compatible)", ProtonExtras.listName("DroidDeck-Proton 11-11.11 (Compatible)",
            untested = false, compatLabel = "Compatible", untestedLabel = "Not tested with MaliBridge"))
    }

    @Test fun theGuestGetsTheImportedFoldersAndTheNotTestedText() {
        val root = java.nio.file.Files.createTempDirectory("rootfs").toFile()
        try {
            SessionFiles.writeImportedProtons(root, setOf("zz-proton", "my-proton"))
            assertEquals(listOf("my-proton", "zz-proton"), File(root, "etc/droiddeck/proton-imported").readLines())
            SessionFiles.writeImportedProtons(root, emptySet())
            assertFalse(File(root, "etc/droiddeck/proton-imported").exists())
        } finally {
            root.deleteRecursively()
        }
        // the text the guest puts in Steam's menu is the app row's own string: English and every fully translated language
        // (TranslationCoverageTest's set) have it; the others show the English text, as the app's row does
        val missing = listOf("values", "values-zh-rCN", "values-zh-rTW", "values-zh-rHK", "values-ko")
            .filter { strings(it)["proton_versions_untested"].isNullOrBlank() }
        assertEquals(emptyList<String>(), missing)
    }

    private val res = File("src/main/res")

    private fun strings(folder: String): Map<String, String> {
        val f = File(res, "$folder/strings.xml")
        if (!f.isFile) return emptyMap()
        val nodes = DocumentBuilderFactory.newInstance().newDocumentBuilder().parse(f).documentElement.childNodes
        val out = HashMap<String, String>()
        for (i in 0 until nodes.length) {
            val e = nodes.item(i) as? Element ?: continue
            if (e.tagName == "string") out[e.getAttribute("name")] = e.textContent
        }
        return out
    }

    @Test fun removeOldIsShortInEveryLanguage() {
        // The actions under the Proton list now wrap as whole items (FlowRow); the line itself stays short: English no longer
        // than 'Other DroidDeck-Proton versions' (31, fits on one line next to it), no language over 36 (the old English that wrapped)
        val folders = res.listFiles()!!.map { it.name }.filter { it == "values" || it.startsWith("values-") }
        var checked = 0
        for (folder in folders) {
            val remove = strings(folder)["proton_remove_older"] ?: continue
            val shown = remove.replace("%1\$s", "DroidDeck-Proton")
            assertTrue("$folder: '$shown' is ${shown.length} long", shown.length <= if (folder == "values") 31 else 36)
            checked++
        }
        assertEquals(33, checked)
    }
}
