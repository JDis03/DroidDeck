package com.droiddeck.launcher.stores.gog

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import java.io.File

/**
 * a player log (GOG TimeShift, POCO, v0.5.5.3): the install picked galaxy_timeshift_2.0.0.3.exe (app.log
 * "added games: ... TimeShift™ (galaxy_timeshift_2.0.0.3.exe)"), the game closed in 17 s with no frame.
 * pickExe never read the game's own goggame-<id>.info playTasks, whose primary FileTask names the exe.
 */
@RunWith(RobolectricTestRunner::class)
class GogPrimaryExeTest {
    @get:Rule val tmp = TemporaryFolder()

    private fun game(info: String?): File {
        val dir = File(tmp.newFolder(), "TimeShift").apply { mkdirs() }
        File(dir, "galaxy_timeshift_2.0.0.3.exe").writeText("x")
        File(dir, "bin").mkdirs(); File(dir, "bin/TS.exe").writeText("x")
        if (info != null) File(dir, "goggame-1460032883.info").writeText(info)
        return dir
    }

    private val info = """{"gameId":"1460032883","rootGameId":"1460032883","name":"TimeShift",
        "playTasks":[{"category":"tool","isPrimary":false,"type":"FileTask","path":"galaxy_timeshift_2.0.0.3.exe"},
                     {"category":"game","isPrimary":true,"type":"FileTask","path":"bin\\TS.exe","workingDir":"bin"}]}"""

    @Test fun theGamesOwnPrimaryPlayTaskWins() {
        assertEquals("bin/TS.exe", GogDownloadManager.pickExe(game(info), null, "TimeShift™"))
    }

    @Test fun primaryPlayTaskIsReadForExistingInstallsToo() {
        assertEquals("bin/TS.exe", GogPlayTask.primaryExe(game(info)))
    }

    @Test fun noInfoOrAMissingFileFallsBackToTheOldPick() {
        assertNull(GogPlayTask.primaryExe(game(null)))
        val dir = game(info.replace("bin\\\\TS.exe", "bin\\\\Gone.exe"))
        assertNull(GogPlayTask.primaryExe(dir))
    }

    @Test fun aPathOutsideTheGameFolderIsRefused() {
        assertNull(GogPlayTask.primaryExe(game(info.replace("bin\\\\TS.exe", "..\\\\..\\\\evil.exe"))))
    }

    @Test fun severalTasksWithoutAPrimaryFallBackToTheOldPick() {
        val noPrimary = info.replace("\"isPrimary\":true", "\"isPrimary\":false")
        assertNull(GogPlayTask.primaryExe(game(noPrimary)))
    }

    @Test fun anExistingInstallWhoseStoredExeMatchesTheTitleIsKept() {
        assertEquals(false, GogPlayTask.storedExeLooksGuessed("TimeShift.exe", "TimeShift™"))
        assertEquals(false, GogPlayTask.storedExeLooksGuessed("bin/TimeShiftDX9.exe", "TimeShift™"))
        assertEquals(true, GogPlayTask.storedExeLooksGuessed("galaxy_timeshift_2.0.0.3.exe", "TimeShift™"))
    }
}
