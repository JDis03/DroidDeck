package com.droiddeck.launcher.core

import java.io.File
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

/** test30 (T29 S10+ device pass): Steam's LAN/Remote Play lines carried the peer PC's name unscrubbed (pre-existing in releases);
 *  device.txt labels longer than the column ran into their values; the droiddeck-env origin line hid with diag off; the 'diag all'
 *  line reached logcat only (logged before app.log existed). */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class Test30DiagAppTest {
    @get:Rule val tmp = TemporaryFolder()

    @After fun restore() { DiagDefaults.set(true to "build default"); SessionLogCapture.stop() }

    @Test fun peerPcNamesInSteamLogsAreScrubbed() {
        val lines = listOf(
            "[2026-11-01 14:43:47] Received broadcast message from client 12345678901234567890 (player1): <lan-address>:27036",
            "[2026-11-08 16:28:47] Adding peer server 'player1' (<lan-address>:27036)",
            "[2026-11-08 16:28:47] Client 12345678901234567890 (player1) connected via direct connection",
            "[2026-11-08 16:30:00] Client 12345678901234567890 (player1) disconnected: disconnecting all",
            "[2026-11-08 16:30:00] Created peer download interface to host player1 (<lan-address>)",
            "[2026-11-08 16:30:00] Peer - player1 (<lan-address>:27037): open connection to [U:1:*****1234] failed (File Not Found)",
            "[2026-11-08 16:30:00] Disconnected from remote client: 1x2 12345678901234567890 (player1), trying indirect connection",
            "[2026-11-08 16:30:00] Removing peer server 'DESKTOP-TEST' (<lan-address>:27036)",
        )
        for (l in lines) {
            val out = LogRedactor.redact(l)
            assertFalse(out, out.contains("player1") || out.contains("DESKTOP-TEST"))
            assertTrue(out, out.contains("<redacted:host>"))
            assertFalse(LogRedactor.redactForShare(l).contains("player1"))
        }
        // our own guest's name and lines without a host stay as they are
        assertEquals("Adding peer server 'DroidDeck' (<lan-address>:27036)", LogRedactor.redact("Adding peer server 'DroidDeck' (<lan-address>:27036)"))
        assertEquals("Client 1234567 () connected via direct connection", LogRedactor.redact("Client 1234567 () connected via direct connection"))
        assertEquals("Client version: 1762300000", LogRedactor.redact("Client version: 1762300000"))
        assertTrue(LogRedactor.RULES_VERSION >= 4)
    }

    @Test fun longLabelsKeepASpaceBeforeTheirValue() {
        assertEquals("Sustained performance mode not supported", DeviceReport.row("Sustained performance mode", "not supported"))
        assertEquals("Ignoring battery optimisation false", DeviceReport.row("Ignoring battery optimisation", false))
        assertEquals("Microphone".padEnd(24) + "on", DeviceReport.row("Microphone", "on"))
        assertEquals("x".repeat(23) + " v", DeviceReport.row("x".repeat(23), "v"))
    }

    @Test fun theEnvFilesOriginIsSaidWithDiagOff() {
        DiagDefaults.set(false to "droiddeck-env DD_DIAG_ALL=0")
        val f = tmp.newFile("droiddeck-env").apply { writeText("DD_DIAG_ALL=0\n") }
        val rows = DeviceReport.switchFileRows(f, 10234)
        assertEquals("DD_DIAG_ALL=0", rows.first { it.first == "droiddeck-env" }.second)
        assertTrue(rows.toString(), rows.any { it.first == "droiddeck-env origin" && it.second.contains("owner uid 10234") })
    }

    @Test fun theDiagLineGoesIntoAppLog() {
        val log = File(tmp.root, "app.log")
        SessionLogCapture.start(log)
        SessionLogCapture.note(DiagDefaults.line())
        assertTrue(log.readText(), log.readText().contains("diag all: on (build default)"))
    }
}
