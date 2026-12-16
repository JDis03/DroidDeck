package com.droiddeck.launcher.session

import com.droiddeck.launcher.assumeFilePermissionsEnforced
import com.droiddeck.launcher.core.LogRedactor
import com.droiddeck.launcher.runtime.LinuxRuntime
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.After
import org.junit.Before
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.zip.ZipFile

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class SessionLogShareTest {
    @get:Rule val tmp = TemporaryFolder()

    @Before fun installSecureSourceOpener() = installJvmSecureSourceOpener()

    @After fun resetSourceOpener() = resetSecureSourceOpener()

    private val secret = "GET /x?sessionid=abcdef123456 200"
    private val leaked = "abcdef123456"

    private fun zip(folder: File): Map<String, String> =
        ZipFile(SessionLogShare.zipFolder(RuntimeEnvironment.getApplication(), folder)!!).use { z ->
            z.entries().toList().associate { it.name.substringAfter('/') to z.getInputStream(it).bufferedReader().readText() }
        }

    private fun record(folder: File, vararg files: String, rules: Int = LogRedactor.RULES_VERSION) {
        File(folder, SessionArtifacts.SCRUBBED_TREE_MARKER).writeText(
            "rules $rules\n" + files.joinToString("") { val f = File(folder, it); "${f.length()}\t${f.lastModified()}\t$it\n" })
    }

    @Test fun aLogPastTheInMemoryCapIsStillScrubbedIntoTheZip() {
        val folder = tmp.newFolder("2026-10-18-01-steam")
        val line = ("x".repeat(1023) + "\n").toByteArray()
        File(folder, "session.log").outputStream().buffered().use { out ->
            out.write("$secret\n".toByteArray())
            repeat(65 * 1024) { out.write(line) }
        }
        assertTrue(File(folder, "session.log").length() >= LogRedactor.IN_MEMORY_SCRUB_MAX)
        val out = zip(folder)
        assertTrue(out.containsKey("session.log"))
        assertFalse(out.getValue("session.log").contains(leaked))
    }

    @Test fun aLogWithANulByteIsScrubbedNotCopiedRaw() {
        val folder = tmp.newFolder("2026-10-18-02-steam")
        File(folder, "crash.log").writeBytes(byteArrayOf(0) + "$secret\n".toByteArray())
        val out = zip(folder)
        assertTrue(out.containsKey("crash.log"))
        assertFalse(out.getValue("crash.log").contains(leaked))
    }

    @Test fun utf16SecretsDoNotEscapeInTheSharedZip() {
        val folder = tmp.newFolder("2026-10-18-03-steam")
        File(folder, "crash.log").writeBytes("sessionid=$leaked".toByteArray(Charsets.UTF_16LE))
        val output = zip(folder).getValue("crash.log")
        assertFalse(output.replace("\u0000", "").contains(leaked))
        assertTrue(output.contains("withheld"))
    }

    @Test fun aRecordedUnchangedFileIsScrubbedAgainOnTheWayIntoTheZip() {
        val folder = tmp.newFolder("2026-10-06-01-steam")
        File(folder, "session.log").writeText("$secret\n")
        record(folder, "session.log")
        assertFalse(zip(folder).getValue("session.log").contains(leaked))
    }

    @Test fun anythingTheRecordDoesNotVouchForIsScrubbed() {
        val folder = tmp.newFolder("2026-10-06-02-steam")
        File(folder, "app.log").writeText("ok\n")
        File(folder, "session.log").writeText("ok\n")
        File(folder, "steam/deep").mkdirs()
        File(folder, "steam/deep/nested.txt").writeText("$secret\n")
        File(folder, ".hidden.txt").writeText("$secret\n")
        record(folder, "app.log", "session.log")
        File(folder, "app.log").appendText("$secret\n")
        File(folder, "session.log").apply { writeText("$secret\n".padEnd(3, ' ')); setLastModified(1_000L) }
        File(folder, "events.jsonl").writeText("$secret\n")

        val out = zip(folder)
        for (name in listOf("app.log", "session.log", "steam/deep/nested.txt", "events.jsonl"))
            assertFalse(name, out.getValue(name).contains(leaked))
        // a dot-file is the app's own working file (a scrub temp, a player log), never a log: not packed at all
        assertFalse(out.keys.toString(), ".hidden.txt" in out)
        assertTrue(out.values.none { it.contains(leaked) })
    }

    @Test fun aRecordUnderOtherRedactorRulesVouchesForNothing() {
        val folder = tmp.newFolder("2026-10-06-03-steam")
        File(folder, "session.log").writeText("$secret\n")
        record(folder, "session.log", rules = LogRedactor.RULES_VERSION - 1)
        assertFalse(zip(folder).getValue("session.log").contains(leaked))
    }

    @Test fun olderRuleRecordReScrubsDeviceIdentifiers() {
        val folder = tmp.newFolder("2026-10-07-01-steam")
        File(folder, "network.txt").writeText("mac 02:ab:cd:ef:12:34\n")
        File(folder, "steam").mkdirs()
        File(folder, "steam/controller_support.txt").writeText("Serial number: controller-123456\n")
        record(folder, "network.txt", "steam/controller_support.txt", rules = 1)

        val out = zip(folder)
        assertEquals("mac <redacted:mac>\n", out.getValue("network.txt"))
        assertEquals("Serial number: <redacted:serial>\n", out.getValue("steam/controller_support.txt"))
    }

    @Test fun withoutARecordEveryFileIsScrubbed() {
        val folder = tmp.newFolder("2026-10-06-04-steam")
        File(folder, "session.log").writeText("$secret\n")
        File(folder, "steam").mkdirs()
        File(folder, "steam/console_log.txt").writeText("$secret\n")
        val out = zip(folder)
        assertFalse(out.getValue("session.log").contains(leaked))
        assertFalse(out.getValue("steam/console_log.txt").contains(leaked))
    }

    @Test fun theEndingScrubsEveryFolderAndRecordsWhatItScrubbed() {
        val folder = tmp.newFolder("2026-10-06-05-steam")
        File(folder, "session.log").writeText("$secret\n")
        File(folder, "droiddeck-esync").mkdirs()
        File(folder, "droiddeck-esync/launches.log").writeText("$secret\n")
        File(folder, "steam/deep").mkdirs()
        File(folder, "steam/deep/nested.txt").writeText("$secret\n")

        SessionArtifacts.scrubAndMark(folder)

        for (name in listOf("session.log", "droiddeck-esync/launches.log", "steam/deep/nested.txt"))
            assertFalse(name, File(folder, name).readText().contains(leaked))
        assertEquals(setOf("session.log", "droiddeck-esync/launches.log", "steam/deep/nested.txt"),
            SessionArtifacts.scrubbedFiles(folder))
        assertTrue(zip(folder).values.none { it.contains(leaked) })
    }

    @Test fun aFileThatCouldNotBeScrubbedLeavesTheFolderUnrecorded() {
        val folder = tmp.newFolder("2026-10-06-06-steam")
        File(folder, "session.log").writeText("$secret\n")
        org.junit.Assume.assumeFalse(System.getProperty("os.name").startsWith("Windows"))
        assumeFilePermissionsEnforced()
        folder.setWritable(false)
        try {
            SessionArtifacts.scrubAndMark(folder)
        } finally {
            folder.setWritable(true)
        }
        assertTrue(File(folder, "session.log").readText().contains(leaked))
        assertFalse(File(folder, SessionArtifacts.SCRUBBED_TREE_MARKER).exists())
        assertTrue(SessionArtifacts.scrubbedFiles(folder).isEmpty())
        assertTrue(zip(folder).values.none { it.contains(leaked) })
    }

    @Test fun aDirectoryListingFailureLeavesTheTreeUnrecordedButDoesNotStopSiblingScrubbing() {
        val folder = tmp.newFolder("2026-10-06-06-listing")
        val unavailable = File(folder, "unavailable").apply { mkdirs() }
        val unavailableLog = File(unavailable, "session.log").apply { writeText("$secret\n") }
        val availableLog = File(folder, "available/session.log").apply {
            parentFile!!.mkdirs()
            writeText("$secret\n")
        }

        assertFalse(SessionArtifacts.scrubAndMark(folder, listFiles = {
            if (it == unavailable) null else it.listFiles()
        }))

        assertTrue(unavailableLog.readText().contains(leaked))
        assertFalse(availableLog.readText().contains(leaked))
        assertFalse(File(folder, ".scrubbed-r${LogRedactor.RULES_VERSION}").exists())
        assertFalse(File(folder, SessionArtifacts.SCRUBBED_TREE_MARKER).exists())
    }

    @Test fun aFailedScrubStillRecordsTheCollectionEventWithoutCompletingTheFolder() {
        val context: android.content.Context = RuntimeEnvironment.getApplication()
        val folder = tmp.newFolder("2026-10-06-06-collect")
        File(folder, "wayland.log").writeText("test compositor log\n")
        File(folder, SessionArtifacts.SCRUBBED_TREE_MARKER).apply {
            mkdirs()
            resolve("blocker").writeText("force marker write failure\n")
        }

        SessionArtifacts.collect(context, folder, "test")

        assertTrue(File(folder, "events.jsonl").readText().contains("session.artifacts_collected"))
        assertFalse(File(folder, SessionArtifacts.COMPLETE_MARKER).exists())
        assertFalse(File(folder, ".scrubbed-r${LogRedactor.RULES_VERSION}").exists())
    }

    @org.junit.Ignore("MaliBridge build: Share/Send logs keep our zipFolder (one plan with the Send budget, ledger 238/251/252: a Steam log over 8 MB stays out and the plan says so) instead of 0.7.0's EnhancedSessionLogShare.createLegacy head+tail cut with a manifest")
    @Test fun steamLogsPastTheSizeLimitAreBoundedAndDeclared() {
        val folder = tmp.newFolder("2026-10-06-07-steam")
        File(folder, "session.log").writeText("ok\n")
        File(folder, "steam").mkdirs()
        File(folder, "steam/console_log.txt").writeText("ok\n")
        File(folder, "steam/cef_log.previous.txt").outputStream().use { out ->
            val line = ByteArray(1024) { 'x'.code.toByte() }.also { it[it.size - 1] = '\n'.code.toByte() }
            repeat(9 * 1024) { out.write(line) }
        }
        val output = zip(folder)
        assertTrue("steam/console_log.txt" in output)
        assertTrue("steam/cef_log.previous.txt" in output)
        assertTrue(output.getValue("steam/cef_log.previous.txt").contains("diagnostic file truncated"))
        assertTrue(output.getValue("diagnostics-manifest.json").contains("\"status\": \"truncated\""))
    }

    @Test fun streamingComparisonPreservesUnchangedFileAndReplacesChangedFile() {
        val folder = tmp.newFolder("2026-10-06-08-steam")
        val unchanged = File(folder, "unchanged.log")
        unchanged.bufferedWriter().use { out -> repeat(5000) { out.write("safe diagnostic $it\n") } }
        val originalModified = 1_600_000_000_000L
        assertTrue(unchanged.setLastModified(originalModified))
        val changed = File(folder, "changed.log")
        changed.bufferedWriter().use { out ->
            repeat(5000) { out.write("safe diagnostic $it\n") }
            out.write("$secret\n")
        }

        assertTrue(SessionArtifacts.scrubAndMark(folder))

        assertEquals(originalModified, unchanged.lastModified())
        assertFalse(changed.readText().contains(leaked))
        assertTrue(changed.readText().contains("sessionid=<redacted:token>"))
    }

    @Test fun historicalScrubDefersWithoutLeavingMarkersAndResumes() {
        val folder = tmp.newFolder("2026-10-06-09-steam")
        val log = File(folder, "session.log").apply { writeText("$secret\n") }
        val rulesMarker = File(folder, ".scrubbed-r${LogRedactor.RULES_VERSION}").apply { writeText("stale\n") }
        val treeMarker = File(folder, SessionArtifacts.SCRUBBED_TREE_MARKER).apply { writeText("rules ${LogRedactor.RULES_VERSION}\n") }

        SessionState.running = true
        try {
            assertFalse(SessionArtifacts.scrubAndMark(folder, stopWhenSessionStarts = true))
        } finally {
            SessionState.running = false
        }
        assertFalse(rulesMarker.exists())
        assertFalse(treeMarker.exists())
        assertTrue(log.readText().contains(leaked))

        assertTrue(SessionArtifacts.scrubAndMark(folder, stopWhenSessionStarts = true))
        assertFalse(log.readText().contains(leaked))
        assertTrue(File(folder, ".scrubbed-r${LogRedactor.RULES_VERSION}").isFile)
    }

    @Test fun historicalScrubCancellationDuringStreamingPreservesTheOriginal() {
        val folder = tmp.newFolder("2026-10-06-10-steam")
        val original = "first safe line\n" + "x".repeat(20_000) + " $secret\n"
        val log = File(folder, "session.log").apply { writeText(original) }
        var checks = 0

        assertFalse(SessionArtifacts.scrubAndMark(folder, stopWhenSessionStarts = true) { ++checks >= 4 })

        assertEquals(original, log.readText())
        assertFalse(File(folder, ".session.log.scrub").exists())
        assertFalse(File(folder, SessionArtifacts.SCRUBBED_TREE_MARKER).exists())
    }

    @Test fun historicalScrubCancellationBeforeComparisonPreservesTheOriginal() {
        val folder = tmp.newFolder("2026-10-06-11-steam")
        val original = "safe diagnostic\n"
        val log = File(folder, "session.log").apply { writeText(original) }
        val temporary = File(folder, ".session.log.scrub")

        assertFalse(SessionArtifacts.scrubAndMark(folder, stopWhenSessionStarts = true) { temporary.length() > 0 })

        assertEquals(original, log.readText())
        assertFalse(temporary.exists())
        assertFalse(File(folder, SessionArtifacts.SCRUBBED_TREE_MARKER).exists())
    }

    @Test fun historicalScrubDoesNotReplaceALogThatChangedBeforeCommit() {
        val folder = tmp.newFolder("2026-10-06-12-steam")
        val original = "sessionid=$leaked\n"
        val appended = "writer finished after collection started\n"
        val log = File(folder, "session.log").apply { writeText(original) }

        assertFalse(SessionArtifacts.scrubAndMark(folder, beforeReplace = { it.appendText(appended) }))

        assertEquals(original + appended, log.readText())
        assertFalse(File(folder, ".session.log.scrub").exists())
        assertFalse(File(folder, ".scrubbed-r${LogRedactor.RULES_VERSION}").exists())
        assertFalse(File(folder, SessionArtifacts.SCRUBBED_TREE_MARKER).exists())
    }

    @Test fun comparisonCancellationWinsOverAnImmediateLengthMismatch() {
        val left = tmp.newFile("left.log").apply { writeText("short\n") }
        val right = tmp.newFile("right.log").apply { writeText("a different length\n") }

        assertNull(SessionArtifacts.sameContents(left, right) { true })
    }

    @Test fun recoveryRetryKeepsItsSteamLogsWhenALaterSessionLeftNoFolder() {
        val context: android.content.Context = RuntimeEnvironment.getApplication()
        val folder = File(com.droiddeck.launcher.runtime.LinuxRuntime.logDir(context), "2026-10-08-01-steam").apply { mkdirs() }
        val saved = File(folder, "steam/console_log.txt").apply {
            parentFile!!.mkdirs()
            writeText("session A\n")
        }
        File(folder, "ended-without-teardown.txt").writeText("recovery attempted before session B\n")
        val runtime = File(com.droiddeck.launcher.runtime.LinuxRuntime.rootDir(context), "root/.local/share/Steam/logs/console_log.txt").apply {
            parentFile!!.mkdirs()
            writeText("session B\n")
        }

        SessionArtifacts.finishAbandoned(context)

        assertEquals("session A\n", saved.readText())
        assertEquals("session B\n", runtime.readText())
        assertTrue(File(folder, "ended-without-teardown.txt").readText().contains("runtime capture did not finish"))
        assertTrue(File(folder, SessionArtifacts.COMPLETE_MARKER).isFile)
    }

    @Test fun abandonedRecoveryDoesNotCopyLogsFromANewerCompletedSession() {
        val context: android.content.Context = RuntimeEnvironment.getApplication()
        val logs = com.droiddeck.launcher.runtime.LinuxRuntime.logDir(context)
        val folder = File(logs, "2026-10-08-02-steam").apply { mkdirs() }
        val saved = File(folder, "steam/console_log.txt").apply {
            parentFile!!.mkdirs()
            writeText("session A\n")
        }
        File(logs, "2026-10-08-03-steam").apply { mkdirs() }
            .resolve(SessionArtifacts.COMPLETE_MARKER).writeText("finished session B\n")
        File(com.droiddeck.launcher.runtime.LinuxRuntime.rootDir(context), "root/.local/share/Steam/logs/console_log.txt").apply {
            parentFile!!.mkdirs()
            writeText("session B\n")
        }

        SessionArtifacts.finishAbandoned(context)

        assertEquals("session A\n", saved.readText())
        assertTrue(File(folder, SessionArtifacts.COMPLETE_MARKER).isFile)
    }

    @Test fun startupRecoveryRunsBeforeVacMarkerArmWhileOrdinaryCleanupDefers() {
        val context: android.content.Context = RuntimeEnvironment.getApplication()
        val root = com.droiddeck.launcher.runtime.LinuxRuntime.rootDir(context)
        val folder = File(com.droiddeck.launcher.runtime.LinuxRuntime.logDir(context), "2999-12-31-99-startup-recovery")
        val marker = File(root, "root/.droiddeck-vac-diagnostics")
        val launches = File(root, "root/.droiddeck-vac-launches")
        val runtimeSteamLog = File(SessionPrefs.steamRoot(context, "arm64"), "logs/startup-recovery-vac.log")
        val sessionLog = File(folder, "session.log")
        val crashLog = File(folder, "crash.log")
        val previousRunning = SessionState.running
        val previousPhase = SessionState.phase
        try {
            folder.deleteRecursively()
            folder.mkdirs()
            SessionArtifacts.recordClient(folder, "arm64")
            sessionLog.writeText("$secret\n")
            marker.apply { parentFile!!.mkdirs(); writeText("0\narm64\n") }
            launches.writeText("startup VAC evidence\n")
            runtimeSteamLog.apply { parentFile!!.mkdirs(); writeText("startup VAC evidence\n") }
            SessionState.running = true
            SessionState.phase = SessionPhase.STARTING_GUEST

            SessionArtifacts.finishAbandoned(context)

            assertFalse(File(folder, "ended-without-teardown.txt").exists())
            assertFalse(File(folder, SessionArtifacts.COMPLETE_MARKER).exists())

            SessionArtifacts.finishAbandoned(context, beforeGuestStart = true)

            assertEquals("startup VAC evidence\n", File(folder, "steam/startup-recovery-vac.log").readText())
            assertTrue(File(folder, "vac.txt").readText().contains("startup VAC evidence"))
            assertTrue(File(folder, ".recovery-runtime-captured").isFile)
            assertTrue(crashLog.isFile && crashLog.length() > 0L)
            assertTrue(sessionLog.readText().contains(leaked))
            assertFalse(File(folder, SessionArtifacts.COMPLETE_MARKER).exists())

            SessionState.running = false
            SessionArtifacts.finishAbandoned(context)

            assertFalse(sessionLog.readText().contains(leaked))
            assertTrue(File(folder, SessionArtifacts.COMPLETE_MARKER).isFile)
        } finally {
            SessionState.running = previousRunning
            SessionState.phase = previousPhase
            folder.deleteRecursively()
            runtimeSteamLog.delete()
            marker.delete()
            launches.delete()
        }
    }

    @Test fun startupRecoveryExcludesCurrentFolderAndCapturesDeferredRuntime() {
        val context: android.content.Context = RuntimeEnvironment.getApplication()
        val root = com.droiddeck.launcher.runtime.LinuxRuntime.rootDir(context)
        val logs = com.droiddeck.launcher.runtime.LinuxRuntime.logDir(context)
        val day = SimpleDateFormat("yyyy-MM-dd", Locale.US).format(Date())
        val olderFolder = File(logs, "$day-8999-older-recovery")
        val folder = File(logs, "$day-9000-deferred-recovery")
        val marker = File(root, "root/.droiddeck-vac-diagnostics")
        val launches = File(root, "root/.droiddeck-vac-launches")
        val runtimeSteamLog = File(SessionPrefs.steamRoot(context, "arm64"), "logs/deferred-recovery-vac.log")
        val previousRunning = SessionState.running
        val previousPhase = SessionState.phase
        val previousLogsEnabled = SessionPrefs.logsEnabled(context)
        var currentFolder: File? = null
        try {
            olderFolder.deleteRecursively()
            olderFolder.mkdirs()
            folder.deleteRecursively()
            folder.mkdirs()
            SessionArtifacts.recordClient(folder, "arm64")
            File(folder, "ended-without-teardown.txt").writeText("recovery began before session start\n")
            marker.apply { parentFile!!.mkdirs(); writeText("0\narm64\n") }
            launches.writeText("deferred VAC evidence\n")
            runtimeSteamLog.apply { parentFile!!.mkdirs(); writeText("deferred VAC evidence\n") }
            SessionState.running = true
            SessionState.phase = SessionPhase.STARTING_GUEST
            SessionPrefs.setLogsEnabled(context, true)
            currentFolder = SessionPaths.beginOrCurrent(context, "current-session")

            SessionArtifacts.finishAbandoned(context, beforeGuestStart = true)

            assertEquals("deferred VAC evidence\n", File(folder, "steam/deferred-recovery-vac.log").readText())
            assertTrue(File(folder, "vac.txt").readText().contains("deferred VAC evidence"))
            assertTrue(File(folder, ".recovery-runtime-captured").isFile)
            assertFalse(File(folder, SessionArtifacts.COMPLETE_MARKER).exists())
            assertFalse(File(olderFolder, "ended-without-teardown.txt").exists())
            assertFalse(File(olderFolder, SessionArtifacts.COMPLETE_MARKER).exists())
            assertFalse(File(currentFolder, "ended-without-teardown.txt").exists())
            assertFalse(File(currentFolder, SessionArtifacts.COMPLETE_MARKER).exists())

            SessionState.running = false
            SessionArtifacts.finishAbandoned(context)

            assertTrue(File(folder, SessionArtifacts.COMPLETE_MARKER).isFile)
            assertTrue(File(olderFolder, SessionArtifacts.COMPLETE_MARKER).isFile)
            assertFalse(File(currentFolder, SessionArtifacts.COMPLETE_MARKER).exists())
        } finally {
            SessionState.running = previousRunning
            SessionState.phase = previousPhase
            SessionPaths.take()?.let { SessionPaths.release(context, it) }
            currentFolder?.deleteRecursively()
            SessionPrefs.setLogsEnabled(context, previousLogsEnabled)
            olderFolder.deleteRecursively()
            folder.deleteRecursively()
            runtimeSteamLog.delete()
            marker.delete()
            launches.delete()
        }
    }

    @Test fun failedPreGuestRuntimeCaptureWritesNeitherCaptureNorCompleteMarker() {
        val context: android.content.Context = RuntimeEnvironment.getApplication()
        val root = com.droiddeck.launcher.runtime.LinuxRuntime.rootDir(context)
        val folder = File(com.droiddeck.launcher.runtime.LinuxRuntime.logDir(context), "9999-12-31-01-vac-failure")
        val marker = File(root, "root/.droiddeck-vac-diagnostics")
        val launches = File(root, "root/.droiddeck-vac-launches")
        val runtimeSteamLog = File(SessionPrefs.steamRoot(context, "arm64"), "logs/expired-recovery.log")
        val crashLog = File(folder, "crash.log")
        val previousRunning = SessionState.running
        try {
            folder.deleteRecursively()
            folder.mkdirs()
            SessionArtifacts.recordClient(folder, "arm64")
            File(folder, "ended-without-teardown.txt").writeText("recovery began before session start\n")
            val firstCrashSnapshot = "first crash snapshot\n".toByteArray()
            crashLog.writeBytes(firstCrashSnapshot)
            File(folder, "vac.txt").mkdirs()
            marker.apply { parentFile!!.mkdirs(); writeText("0\narm64\n") }
            launches.writeText("VAC evidence that cannot be reported\n")
            runtimeSteamLog.apply { parentFile!!.mkdirs(); writeText("session A\n") }
            SessionState.running = true

            SessionArtifacts.finishAbandoned(context, beforeGuestStart = true)

            assertFalse(File(folder, ".recovery-runtime-captured").exists())
            assertTrue(File(folder, ".recovery-runtime-expired").isFile)
            assertFalse(File(folder, SessionArtifacts.COMPLETE_MARKER).exists())
            assertArrayEquals(firstCrashSnapshot, crashLog.readBytes())

            File(folder, "vac.txt").deleteRecursively()
            runtimeSteamLog.writeText("session B\n")
            SessionArtifacts.finishAbandoned(context, beforeGuestStart = true)

            assertEquals("session A\n", File(folder, "steam/expired-recovery.log").readText())
            assertArrayEquals(firstCrashSnapshot, crashLog.readBytes())
            assertTrue(File(folder, "ended-without-teardown.txt").readText().contains("runtime capture did not finish"))
            assertFalse(File(folder, SessionArtifacts.COMPLETE_MARKER).exists())

            SessionState.running = false
            SessionArtifacts.finishAbandoned(context)

            assertArrayEquals(firstCrashSnapshot, crashLog.readBytes())
            assertTrue(File(folder, SessionArtifacts.COMPLETE_MARKER).isFile)
        } finally {
            SessionState.running = previousRunning
            folder.deleteRecursively()
            runtimeSteamLog.delete()
            marker.delete()
            launches.delete()
        }
    }

    @Test fun emptyCrashSnapshotIsPreservedAcrossRecovery() {
        val context: android.content.Context = RuntimeEnvironment.getApplication()
        val folder = File(com.droiddeck.launcher.runtime.LinuxRuntime.logDir(context), "9999-12-31-02-empty-crash")
        val crashLog = File(folder, "crash.log")
        val previousRunning = SessionState.running
        try {
            folder.deleteRecursively()
            folder.mkdirs()
            crashLog.writeBytes(ByteArray(0))
            SessionState.running = true

            SessionArtifacts.finishAbandoned(context, beforeGuestStart = true)
            assertTrue(crashLog.isFile)
            assertEquals(0L, crashLog.length())

            SessionState.running = false
            SessionArtifacts.finishAbandoned(context)
            assertTrue(crashLog.isFile)
            assertEquals(0L, crashLog.length())
            assertTrue(File(folder, SessionArtifacts.COMPLETE_MARKER).isFile)
        } finally {
            SessionState.running = previousRunning
            folder.deleteRecursively()
        }
    }

    @Test fun gameLogsComeFromMyGamesUnrealCrashesAndInstallFolders() {
        val app = RuntimeEnvironment.getApplication()
        val folder = tmp.newFolder("2026-10-25-01-steam")
        File(folder, "session.log").apply { writeText("ok\n"); setLastModified(System.currentTimeMillis() - 60_000) }
        val steam = File(LinuxRuntime.rootDir(app), "root/.local/share/Steam")
        val user = File(steam, "steamapps/compatdata/57300/pfx/drive_c/users/steamuser")
        fun put(f: File, text: String = "log $secret\n") = f.apply { parentFile!!.mkdirs(); writeText(text) }
        put(File(user, "Documents/My Games/Soma/76561190000000000/hpl.log"))
        val ats = File(steam, "steamapps/compatdata/270880/pfx/drive_c/users/steamuser")
        put(File(ats, "Documents/American Truck Simulator/game.log.txt"))
        put(File(ats, "Documents/American Truck Simulator/mod/readme.txt"))
        put(File(user, "AppData/Local/Stray/Saved/Crashes/UE4CC-Windows-1/Stray.log"))
        put(File(user, "AppData/Local/Stray/Saved/Crashes/UE4CC-Windows-1/CrashContext.runtime-xml"))
        put(File(user, "AppData/Local/Stray/Saved/Crashes/UE4CC-Windows-1/UE4Minidump.dmp"))
        put(File(user, "Documents/My Games/Soma/old.log")).setLastModified(1_000_000L)
        java.nio.file.Files.createSymbolicLink(File(user, "My Documents").toPath(), File("Documents").toPath())
        put(File(steam, "steamapps/appmanifest_2358720.acf"), "\"AppState\"\n{\n\t\"appid\"\t\t\"2358720\"\n\t\"installdir\"\t\t\"BlackMythWukong\"\n}\n")
        put(File(steam, "steamapps/common/BlackMythWukong/b1/Saved/Logs/b1.log"))
        put(File(steam, "steamapps/common/BlackMythWukong/b1/Saved/Crashes/c1/b1.log"))
        put(File(steam, "steamapps/common/BlackMythWukong/b1/Content/Saved/Logs/deep.log"))
        try {
            val out = zip(folder)
            for (name in listOf(
                "game/57300/Documents/My Games/Soma/76561________0000/hpl.log", // SEC-063: the Steam id folder is scrubbed in the name
                "game/270880/Documents/American Truck Simulator/game.log.txt",
                "game/57300/Local/Stray/Saved/Crashes/UE4CC-Windows-1/Stray.log",
                "game/57300/Local/Stray/Saved/Crashes/UE4CC-Windows-1/CrashContext.runtime-xml",
                "game/2358720/BlackMythWukong/b1/Saved/Logs/b1.log",
                "game/2358720/BlackMythWukong/b1/Saved/Crashes/c1/b1.log",
            )) {
                assertTrue(name + " in " + out.keys, name in out)
                assertFalse(name, out.getValue(name).contains(leaked))
            }
            assertTrue(out.keys.none { it.endsWith(".dmp") || it.endsWith("old.log") || it.endsWith("deep.log") || it.endsWith("readme.txt") })
            assertTrue(out.keys.none { it.contains("My Documents") })
        } finally {
            LinuxRuntime.rootDir(app).deleteRecursively()
        }
    }

    // LOGS-056 item 4 (SENDLOGS A9): the game's own settings (Unreal's GameUserSettings.ini / Engine.ini, My Games *.ini / *.cfg) of
    // the games this session played come along, 64 KB each at most, scrubbed: names, e-mails and Steam ids in them never leave.
    @Test fun gameConfigsOfThePlayedGamesComeAlongScrubbed() {
        val app = RuntimeEnvironment.getApplication()
        val folder = tmp.newFolder("2026-10-25-02-steam")
        File(folder, "session.log").apply { writeText("ok\n"); setLastModified(System.currentTimeMillis() - 60_000) }
        val steam = File(LinuxRuntime.rootDir(app), "root/.local/share/Steam")
        val user = File(steam, "steamapps/compatdata/57300/pfx/drive_c/users/steamuser")
        val other = File(steam, "steamapps/compatdata/99999/pfx/drive_c/users/steamuser")
        fun put(f: File, text: String) = f.apply { parentFile!!.mkdirs(); writeText(text) }
        val ue = "AppData/Local/Stray/Saved/Config/WindowsNoEditor"
        put(File(user, "$ue/GameUserSettings.ini"), "[/Script/Engine.GameUserSettings]\nResolutionSizeX=1280\n" +
            "LastUserName=PlayerOne\nUserName=PlayerOne\nPlayerName=PlayerOne\nContact=someone@example.com\n" +
            "SteamId=76561198012345678\nSaveDir=C:/users/steamuser/Documents/My Games/Stray/76561198012345678/\n")
            .setLastModified(1_000_000L) // not written this session, but its game ran (its log below)
        put(File(user, "$ue/Engine.ini"), "[SystemSettings]\nr.ShadowQuality=0\n")
        put(File(user, "AppData/Local/Stray/Saved/Logs/Stray.log"), "log\n")
        put(File(user, "Documents/My Games/Skyrim/Big.ini"), "x".repeat(70 * 1024) + "\n") // over 64 KB: not taken
        put(File(user, "Documents/My Games/Skyrim/SkyrimPrefs.ini"), "[Display]\niSize W=1280\n")
        put(File(user, "Documents/My Games/Soma/main_settings.cfg"), "<Graphics Quality=\"1\"/>\n")
        put(File(other, "AppData/Local/Other/Saved/Config/Windows/GameUserSettings.ini"), "[x]\nold=1\n").setLastModified(1_000_000L)
        try {
            val out = zip(folder)
            val gus = "config/57300/Local/Stray/Saved/Config/WindowsNoEditor/GameUserSettings.ini"
            for (name in listOf(gus, "config/57300/Local/Stray/Saved/Config/WindowsNoEditor/Engine.ini",
                "config/57300/Documents/My Games/Skyrim/SkyrimPrefs.ini", "config/57300/Documents/My Games/Soma/main_settings.cfg")) {
                assertTrue(name + " in " + out.keys, name in out)
            }
            val text = out.getValue(gus)
            assertTrue(text, text.contains("ResolutionSizeX=1280"))
            for (personal in listOf("PlayerOne", "someone@example.com", "76561198012345678")) assertFalse(text, text.contains(personal))
            assertTrue(out.keys.none { it.endsWith("Big.ini") || it.startsWith("config/99999/") })
        } finally {
            LinuxRuntime.rootDir(app).deleteRecursively()
        }
    }

    // SEC-063 #1: the zip's entry NAMES go through the same scrubber as the contents: a game that keeps its settings or logs under a
    // Steam-id, account-name or e-mail folder never puts them into the upload's file list (nor into INDEX.txt).
    @Test fun entryNamesLoseSteamIdsAccountNamesAndEmails() {
        val app = RuntimeEnvironment.getApplication()
        val folder = tmp.newFolder("2026-10-25-03-steam")
        File(folder, "session.log").apply { writeText("ok\n"); setLastModified(System.currentTimeMillis() - 60_000) }
        val steam = File(LinuxRuntime.rootDir(app), "root/.local/share/Steam")
        val user = File(steam, "steamapps/compatdata/57300/pfx/drive_c/users/steamuser")
        fun put(f: File, text: String) = f.apply { parentFile!!.mkdirs(); writeText(text) }
        put(File(steam, "config/loginusers.vdf"), "\"users\"\n{\n\t\"76561198012345678\"\n\t{\n\t\t\"AccountName\"\t\t\"PlayerOne\"\n\t}\n}\n")
        put(File(user, "AppData/Local/Stray/Saved/Logs/Stray.log"), "log\n")
        put(File(user, "Documents/My Games/Stray/76561198012345678/Settings.ini"), "[x]\na=1\n")
        put(File(user, "Documents/My Games/Stray/PlayerOne/Profile.cfg"), "[x]\nb=1\n")
        put(File(user, "Documents/My Games/Stray/someone@example.com/Mail.ini"), "[x]\nc=1\n")
        put(File(user, "Documents/My Games/Soma/76561198012345678/hpl.log"), "log\n")
        try {
            val out = zip(folder)
            val personal = listOf("76561198012345678", "PlayerOne", "someone@example.com")
            for (p in personal) {
                assertTrue(p + " in " + out.keys, out.keys.none { it.contains(p) })
                assertFalse(p, out.getValue(SessionLogShare.INDEX).contains(p))
            }
            for (tail in listOf("/Settings.ini", "/Profile.cfg", "/Mail.ini", "/hpl.log")) {
                assertTrue(tail + " in " + out.keys, out.keys.any { it.endsWith(tail) })
            }
            assertTrue(out.keys.toString(), "config/57300/Documents/My Games/Stray/76561________5678/Settings.ini" in out)
        } finally {
            LinuxRuntime.rootDir(app).deleteRecursively()
            LogRedactor.learnAccounts()
        }
    }

    // SEC-063 #3: plain name keys (Name=, CharacterName=, DisplayName=, ...) and Quake/idTech cfg lines (seta name "x", name "x") lose
    // their values; settings that only end in "name" but hold no person (FontName, MapName, AdapterName) stay.
    @Test fun configNameKeysAndQuakeNameLinesLoseTheirValues() {
        fun s(line: String) = SessionLogShare.scrubConfigLine(line)
        for (key in listOf("Name", "CharacterName", "DisplayName", "PlayerName", "UserName", "LastName", "ProfileName", "name")) {
            assertEquals("$key=<redacted:config>", s("$key=PlayerOne"))
            assertEquals("  $key = <redacted:config>", s("  $key = PlayerOne"))
        }
        assertEquals("seta name \"<redacted:config>\"", s("seta name \"PlayerOne\""))
        assertEquals("name \"<redacted:config>\"", s("name \"PlayerOne\""))
        assertEquals("seta cl_name \"<redacted:config>\"", s("seta cl_name \"PlayerOne\""))
        assertEquals("set name <redacted:config>", s("set name PlayerOne"))
        for (kept in listOf("FontName=Arial", "MapName=Level01", "AdapterName=Mali-G720", "LevelName=Intro", "ResolutionSizeX=1280",
            "seta r_mode \"3\"", "seta com_hunkmegs \"512\"", "bShowPlayerHud=True", "[/Script/Engine.GameUserSettings]", "Name=", "rename=1")) {
            assertEquals(kept, s(kept))
        }
    }

    // SEC-063 #4: configs of games NOT played are taken only when written while the session ran (up to its last file), not up to the
    // moment of sending: an older session sent later does not pull in the settings of games played after it.
    @Test fun configsOfOtherGamesWrittenAfterTheSessionStayOut() {
        val app = RuntimeEnvironment.getApplication()
        val folder = tmp.newFolder("2026-10-25-04-steam")
        val now = System.currentTimeMillis()
        File(folder, "session.log").apply { writeText("ok\n"); setLastModified(now - 60 * 60_000) }
        File(folder, "device.txt").apply { writeText("d\n"); setLastModified(now - 30 * 60_000) }
        val steam = File(LinuxRuntime.rootDir(app), "root/.local/share/Steam")
        fun put(id: String, game: String, at: Long) = File(steam, "steamapps/compatdata/$id/pfx/drive_c/users/steamuser/AppData/Local/$game/Saved/Config/Windows/GameUserSettings.ini")
            .apply { parentFile!!.mkdirs(); writeText("[x]\nq=1\n"); setLastModified(at) }
        put("88888", "During", now - 45 * 60_000)
        put("99999", "After", now - 5 * 60_000)
        try {
            val out = zip(folder)
            assertTrue(out.keys.toString(), "config/88888/Local/During/Saved/Config/Windows/GameUserSettings.ini" in out)
            assertTrue(out.keys.toString(), out.keys.none { it.startsWith("config/99999/") })
        } finally {
            LinuxRuntime.rootDir(app).deleteRecursively()
        }
    }
}
