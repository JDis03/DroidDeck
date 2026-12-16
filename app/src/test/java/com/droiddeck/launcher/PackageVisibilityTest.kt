package com.droiddeck.launcher

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

/**
 * MaliBridge asks for no QUERY_ALL_PACKAGES (Play-sensitive, came with upstream's targetSdk 34, #2683): the manifest's
 * <queries> names what the app looks up, so it sees the same apps as the targetSdk 28 builds did.
 */
class PackageVisibilityTest {
    private val manifest = listOf("src/main/AndroidManifest.xml", "app/src/main/AndroidManifest.xml").map(::File).first { it.isFile }.readText()
    private val queries = manifest.substringAfter("<queries>").substringBefore("</queries>")

    @Test fun noQueryAllPackages() = assertFalse(manifest.contains("android.permission.QUERY_ALL_PACKAGES"))

    @Test fun rivalClientIsVisible() = assertTrue(queries.contains("<package android:name=\"com.xiaoji.egggame\""))

    @Test fun launchableAppsAreVisible() {
        assertTrue(Regex("<intent>\\s*<action android:name=\"android.intent.action.MAIN\" />\\s*<category android:name=\"android.intent.category.LAUNCHER\" />")
            .containsMatchIn(queries))
    }
}
