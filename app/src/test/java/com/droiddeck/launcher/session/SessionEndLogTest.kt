package com.droiddeck.launcher.session

import android.app.Application
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config
import java.io.File

/** LOGS-056 item 1: the end screen's hint (which one, the status, the game) is written into the session's own logs. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33], application = Application::class)
class SessionEndLogTest {
    @get:Rule val temporary = TemporaryFolder()

    @Test
    fun appIdComesFromTheSteamUrlFirstThenTheLastLaunchHeader() {
        assertEquals("21690", SessionEndLog.appId("steam://rungameid/21690", "droiddeck-game-env: launch header: app 1196590 Proton x\n"))
        val tail = "droiddeck-game-env: launch header: app 1196590 Proton a\nother\ndroiddeck-game-env: launch header: app 21690 Proton b\n"
        assertEquals("21690", SessionEndLog.appId(null, tail))
        assertNull(SessionEndLog.appId(null, "nothing here\n"))
        assertNull(SessionEndLog.appId("steam://open/library", null))
    }

    @Test
    fun lineNamesHintStatusGameAndTheTextOnOneLine() {
        val line = SessionEndLog.line("re5_tool", 0, "21690", "first line\nsecond line")
        assertEquals("== session end: hint=re5_tool status=0 appid=21690 shown=\"first line / second line\"", line)
        assertEquals("== session end: hint=none status=137 appid=? shown=\"\"", SessionEndLog.line("none", 137, null, null))
        assertTrue(SessionEndLog.line("x", 1, null, "a".repeat(2000)).length < 400)
    }

    @Test
    fun writeAppendsToSessionLogAndTheIndexReadsItBack() {
        val dir = temporary.newFolder("session-01")
        File(dir, "session.log").writeText("droiddeck-game-env: launch header: app 21690 Proton b\n== steam exited rc=0\n")
        SessionEndLog.write(dir, "fex_missing", 1, "FEX is missing", steamUrl = null)
        val log = File(dir, "session.log").readText()
        assertTrue(log, log.endsWith("== session end: hint=fex_missing status=1 appid=21690 shown=\"FEX is missing\"\n"))
        assertEquals("hint fex_missing, status 1, app 21690", SessionEndLog.indexNote(dir))
        assertNull(SessionEndLog.indexNote(temporary.newFolder("session-02")))
    }
}
