package com.droiddeck.launcher.core

import java.io.File
import java.nio.file.Files
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

/** LOG-DESIGN G4 with LOG-REVIEW P6.3/P6.4: the app's whole UID (never another app's even with READ_LOGS), no events buffer,
 *  the server's own tag silenced (it is in vkbridge-server.log), and the crash buffer's header no longer claims other apps. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class SessionLogCaptureCommandTest {
    @Test fun theLiveLogcatTakesTheAppsUidWithoutEventsAndWithoutTheServersTag() {
        val cmd = SessionLogCapture.logcatCommand(33, 10234, 4321)
        assertTrue(cmd, cmd.contains("--uid=10234"))
        assertTrue(cmd, cmd.contains("-b main,system,crash"))
        assertTrue(cmd, cmd.endsWith("*:V vkbridge:S"))
        assertFalse(cmd, cmd.contains("events"))
        assertFalse(cmd, cmd.contains("--pid"))
        assertEquals("/system/bin/logcat -v threadtime -T 1 --pid=4321", SessionLogCapture.logcatCommand(28, 10234, 4321))
    }

    @Test fun theCrashBufferHeaderSaysItHoldsOnlyTheAppsOwnProcesses() {
        val dir = Files.createTempDirectory("crash").toFile()
        try {
            val f = File(dir, "crash.log")
            SessionLogCapture.dumpCrashBuffer(f)
            val text = f.readText()
            assertFalse(text, text.contains("anything on the device"))
            assertTrue(text, text.contains("Android hands an app only its own entries"))
        } finally {
            dir.deleteRecursively()
        }
    }
}
