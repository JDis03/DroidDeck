package com.droiddeck.launcher.core

import com.droiddeck.launcher.session.SessionLogShare
import com.droiddeck.launcher.session.SessionPaths
import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * SENDLOGS-ONCE A0: every diagnostic
 * DIAG-EVERYTHING turned on for test builds is on in a release too. Before, DiagDefaults.TEST_BUILD (true on the test lines,
 * to be flipped for a release) gated the whole set: screenshots, hang snapshots, the wider Wine set and Proton crash reports
 * (DD_DIAG_ALL=1 to the guest), the extra device.txt/clocks fields, 6 kept sessions instead of 3, the larger Send-logs sizes.
 * An official build that flipped it would have switched all of that off. No diagnostic default may depend on a build flag;
 * only the run-time switch (droiddeck-env DD_DIAG_ALL=0, a logging-cost A/B) and the player's own screenshot opt-out remain.
 */
class ReleaseDiagDefaultsTest {
    private val main = File("src/main/java")

    @Test fun noDiagnosticDependsOnATestBuildFlag() {
        assertTrue(main.absolutePath, main.isDirectory)
        val users = main.walkTopDown().filter { it.isFile && (it.name.endsWith(".kt") || it.name.endsWith(".java")) }
            .filter { it.readText().contains("TEST_BUILD") }
            .map { it.relativeTo(main).invariantSeparatorsPath }.toList()
        assertEquals("a build flag still gates diagnostics in: $users", emptyList<String>(), users)
        // the files that decide what is recorded and sent read no build type either
        val diagFiles = listOf(
            "com/droiddeck/launcher/core/DiagDefaults.kt", "com/droiddeck/launcher/session/SessionLogShare.kt",
            "com/droiddeck/launcher/session/SessionArtifacts.kt", "com/droiddeck/launcher/session/SessionPaths.kt",
            "com/droiddeck/launcher/core/DeviceReport.kt", "com/droiddeck/launcher/gpu/ClockLogComponent.kt",
        )
        diagFiles.forEach { path ->
            val text = File(main, path).readText()
            assertTrue("$path reads a build type", !Regex("""BuildConfig\.(DEBUG|BUILD_TYPE|FLAVOR)""").containsMatchIn(text))
        }
    }

    @Test fun theDefaultsAreTheFullSet() {
        assertEquals(true to "build default", DiagDefaults.decide(emptyList()))
        assertEquals(6, SessionPaths.KEEP_SESSIONS)
        assertEquals(32L shl 20, SessionLogShare.HARD_RAW)
        assertEquals(5, SessionLogShare.SINCE_FIRST)
    }
}
