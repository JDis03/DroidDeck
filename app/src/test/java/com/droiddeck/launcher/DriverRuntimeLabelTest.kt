package com.droiddeck.launcher

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

/**
 * The drivers page's "Runtime default" row named "the Turnip built into the runtime" even when the bridge
 * runs the games (a player on a Mali-G925 read it as "Turnip for games" while his log showed the bridge).
 */
class DriverRuntimeLabelTest {
    @Test
    fun bridgeOnNamesTheBridge() {
        assertEquals(R.string.drivers_runtime_bridge, runtimeDefaultSubtitleRes(bridge = true))
    }

    @Test
    fun bridgeOffKeepsTheRuntimeTurnip() {
        assertEquals(R.string.drivers_runtime_builtin, runtimeDefaultSubtitleRes(bridge = false))
    }

    @Test
    fun bridgeLabelInEnglishAndChinese() {
        val res = listOf("src/main/res", "app/src/main/res").map(::File).first { it.isDirectory }
        for (dir in listOf("values", "values-zh-rCN", "values-zh-rTW", "values-zh-rHK")) {
            val line = File(res, "$dir/strings.xml").readLines().firstOrNull { "name=\"drivers_runtime_bridge\"" in it }
            assertTrue("$dir has drivers_runtime_bridge", line != null)
            assertFalse("$dir: the bridge label must not name Turnip", line!!.contains("Turnip"))
        }
    }
}
