package com.droiddeck.launcher

import java.io.File
import javax.xml.parsers.DocumentBuilderFactory
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.w3c.dom.Element

/**
 * Every component other apps can start (exported, not "false") is listed here with the permission that guards it.
 * A new exported component fails this test until someone has looked at it and added it on purpose.
 * The release gate for v0.5.7 found three exported components new since v0.5.6 that no list had noticed.
 */
class ExportedComponentsTest {
    private val ns = "http://schemas.android.com/apk/res/android"

    private fun manifest(): File =
        listOf("src/main/AndroidManifest.xml", "app/src/main/AndroidManifest.xml").map(::File).first { it.isFile }

    private fun source(rel: String): File =
        listOf("src/main/java/$rel", "app/src/main/java/$rel").map(::File).first { it.isFile }

    /** name -> permission ("" = none). */
    private val allowed = mapOf(
        ".FrontEndActivity" to "",
        ".HomeActivity" to "",
        ".PinRequestActivity" to "",
        ".MainActivity" to "",
        ".LauncherLight" to "",
        ".QuestXrActivity" to "android.permission.DUMP",
        ".agent.AgentStartActivity" to "android.permission.DUMP",
        ".agent.AgentCallReceiver" to "android.permission.DUMP",
        ".agent.AgentBridgeProvider" to "android.permission.DUMP",
        ".files.AppFilesProvider" to "android.permission.MANAGE_DOCUMENTS",
        ".wallpaper.SteamWallService" to "android.permission.BIND_WALLPAPER",
        // The system wallpaper picker opens it from its own process (steam_wall_wallpaper.xml settingsActivity),
        // so it has to be exported. It is safe only while it acts on nothing but the player's own taps:
        // see wallpaperSettingsReadsNoIntent.
        ".wallpaper.WallpaperSettingsActivity" to "",
    )

    private fun exported(): Map<String, String> {
        val doc = DocumentBuilderFactory.newInstance().apply { isNamespaceAware = true }.newDocumentBuilder().parse(manifest())
        val out = linkedMapOf<String, String>()
        for (tag in listOf("activity", "activity-alias", "service", "receiver", "provider")) {
            val nodes = doc.getElementsByTagName(tag)
            for (i in 0 until nodes.length) {
                val e = nodes.item(i) as Element
                val name = e.getAttributeNS(ns, "name")
                if (!name.startsWith(".")) continue // library components (merged from their own manifests)
                val ex = e.getAttributeNS(ns, "exported")
                val hasFilter = e.getElementsByTagName("intent-filter").length > 0
                if (ex == "true" || (ex.isEmpty() && hasFilter)) out[name] = e.getAttributeNS(ns, "permission")
            }
        }
        return out
    }

    @Test
    fun everyExportedComponentIsListedWithItsPermission() {
        val found = exported()
        assertTrue("no exported components found (parse broken?)", found.size >= 5)
        val unlisted = found.keys - allowed.keys
        assertTrue("exported but not reviewed (add to the list with its guard, or set exported=false): $unlisted", unlisted.isEmpty())
        for ((name, perm) in found) assertEquals("permission of $name changed", allowed[name], perm)
    }

    @Test
    fun wallpaperSettingsReadsNoIntent() {
        val text = source("com/droiddeck/launcher/wallpaper/WallpaperSettingsActivity.kt").readText()
        for (word in listOf("intent", "Intent", "getExtra", "onNewIntent", "data")) {
            assertFalse("WallpaperSettingsActivity is exported with no permission and must not act on what starts it ($word)",
                Regex("\\b$word\\b").containsMatchIn(text))
        }
    }
}
