package com.droiddeck.launcher

import android.app.Activity
import android.content.Intent
import android.os.Handler
import android.os.Looper
import androidx.compose.ui.geometry.Rect
import com.droiddeck.launcher.frontend.AutoComponents
import com.droiddeck.launcher.runtime.LinuxRuntime
import com.droiddeck.launcher.session.ExperimentalProtons
import com.droiddeck.launcher.session.ProtonExtras
import com.droiddeck.launcher.session.SessionState
import com.droiddeck.launcher.session.SessionPhase
import com.droiddeck.launcher.session.LoadingState
import com.droiddeck.launcher.ui.LaunchOrigin
import com.droiddeck.launcher.ui.Motion
import org.json.JSONObject
import org.junit.After
import org.junit.Assert.*
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.Robolectric
import org.robolectric.RobolectricTestRunner
import org.robolectric.Shadows.shadowOf
import org.robolectric.annotation.Config
import org.robolectric.util.ReflectionHelpers
import java.io.File
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class ProtonMenuAutoTest {
    private val online = AutoComponents.online
    private val constrained = AutoComponents.unfavourable
    private val firstRunHeldBack = AutoComponents.firstRunHeldBack
    private lateinit var activity: Activity
    private lateinit var menu: ProtonMenu
    private lateinit var root: File
    private val attempts = mutableListOf<String>()
    private var idle = true

    @Before fun setup() {
        // The update mechanics below are the unpinned ones; the pin has its own tests at the end.
        ProtonExtras.validatedOwn = null
        com.droiddeck.launcher.runtime.ForeverPlusBundle.installsProton = false
        activity = Robolectric.buildActivity(Activity::class.java).setup().get()
        root = LinuxRuntime.rootDir(activity)
        for (path in listOf("usr/bin/gamescope", "usr/local/bin/droiddeck-session", "opt/android-host/proot", "opt/android-host/loader")) {
            File(root, path).apply { parentFile!!.mkdirs(); writeText("") }
        }
        AutoComponents.online = { true }
        AutoComponents.unfavourable = { false }
        AutoComponents.firstRunHeldBack = { false }
        SessionState.running = false
        SessionState.phase = SessionPhase.IDLE
        SessionState.stopRequested = false
        LaunchOrigin.take()
        LaunchOrigin.flooding = null
        val latest = JSONObject()
        for (tool in ProtonExtras.tools) latest.put(tool.id, JSONObject()
            .put("tag", "${tool.prefix}-11-12").put("at", System.currentTimeMillis()))
        File(activity.filesDir, "proton-latest.json").writeText(latest.toString())
        menu = ProtonMenu(activity, Handler(Looper.getMainLooper())) { idle }
        // No network in unit tests: the real refresh asks GitHub, and a slow answer outlived its test and kept the
        // shared 'checking' flag set, so a later test's checkUpdates() did nothing (failed when GitHub was slow).
        menu.experimentalRefresh = { emptyList() }
        menu.protonBusyId = null
        menu.protonProblem = null
        menu.protonStage = null
        menu.protonPercent = -1
        menu.experimentalRefresh = { emptyList() }
        menu.installer = { tool, _, progress ->
            progress("Installing ${tool.name}", 50)
            install("${tool.prefix}-11-12")
            null
        }
    }

    @After fun reset() {
        ProtonExtras.validatedOwn = ProtonExtras.VALIDATED_OWN
        com.droiddeck.launcher.runtime.ForeverPlusBundle.installsProton = null
        menu.protonBusyId = null
        menu.protonProblem = null
        menu.protonStage = null
        menu.protonPercent = -1
        AutoComponents.online = online
        AutoComponents.unfavourable = constrained
        AutoComponents.firstRunHeldBack = firstRunHeldBack
        SessionState.running = false
        SessionState.phase = SessionPhase.IDLE
        SessionState.stopRequested = false
        LaunchOrigin.take()
        LaunchOrigin.flooding = null
    }

    private fun install(name: String): File = File(root, "root/.local/share/Steam/compatibilitytools.d/$name").apply {
        mkdirs()
        File(this, "toolmanifest.vdf").writeText("\"manifest\" { \"commandline\" \"/proton %verb%\" }")
        // a build whose name Steam knows cannot be read counts as in use and is never removed (ProtonExtras.BuildUse)
        File(this, "compatibilitytool.vdf").writeText("\"compatibilitytools\" { \"compat_tools\" { \"${name.replace(' ', '-')}\" { \"from_oslist\" \"windows\" } } }")
        File(this, "proton").apply { writeText(""); setExecutable(true) }
    }

    private fun prerelease(tag: String) = ExperimentalProtons.Release(tag, "$tag.tar.xz", "https://github.com/o/r/releases/download/$tag/$tag.tar.xz", null, 1L)

    private fun recreatedMenu(refreshes: AtomicInteger, tag: String) = ProtonMenu(activity, Handler(Looper.getMainLooper())) { idle }.apply {
        installer = menu.installer
        latestCheck = { false }
        experimentalRefresh = {
            refreshes.incrementAndGet()
            listOf(prerelease(tag))
        }
    }

    @Test
    fun aRecreatedMenuJoinsTheRunningRefresh() {
        idle = false
        val started = CountDownLatch(1)
        val gate = CountDownLatch(1)
        val refreshes = AtomicInteger()
        menu.latestCheck = { false }
        menu.experimentalRefresh = {
            started.countDown()
            gate.await(5, TimeUnit.SECONDS)
            listOf(prerelease("first"))
        }
        menu.checkUpdates()
        assertTrue(started.await(5, TimeUnit.SECONDS))
        val recreated = recreatedMenu(refreshes, "second")
        recreated.checkUpdates()
        gate.countDown()
        waitUntil { recreated.experimentalReleases.map { it.tag } == listOf("first") }
        assertEquals(0, refreshes.get())
        recreated.checkUpdates()
        waitUntil { recreated.experimentalReleases.map { it.tag } == listOf("second") }
        assertEquals(1, refreshes.get())
    }

    @Test
    fun aFinishedRefreshIsPublishedBeforeTheNextOneStarts() {
        idle = false
        val finished = CountDownLatch(1)
        val refreshes = AtomicInteger()
        menu.experimentalReleases = emptyList()
        menu.latestCheck = { false }
        menu.experimentalRefresh = {
            finished.countDown()
            listOf(prerelease("older"))
        }
        menu.checkUpdates()
        assertTrue(finished.await(5, TimeUnit.SECONDS))
        val recreated = recreatedMenu(refreshes, "newer")
        repeat(20) {
            recreated.checkUpdates()
            Thread.sleep(10)
        }
        assertEquals(0, refreshes.get())
        assertTrue(recreated.experimentalReleases.isEmpty())
        waitUntil { recreated.experimentalReleases.map { it.tag } == listOf("older") }
        recreated.checkUpdates()
        waitUntil { recreated.experimentalReleases.map { it.tag } == listOf("newer") }
        assertEquals(1, refreshes.get())
    }

    private fun waitUntil(done: () -> Boolean) {
        val deadline = System.nanoTime() + 5_000_000_000L
        while (System.nanoTime() < deadline) {
            shadowOf(Looper.getMainLooper()).idle()
            if (done()) return
            Thread.sleep(10)
        }
        fail("Proton work did not finish")
    }

    @Test fun aCachedCheckUpdatesOnlyInstalledFamiliesAndKeepsAnOlderDroidDeckProtonThatIsInUse() {
        val older = install("DroidDeck-Proton-11-11.1")
        val request = File(root, "root/.local/share/droiddeck-compat/request.json").apply {
            parentFile!!.mkdirs()
            writeText("{\"seq\":1,\"dir\":\"DroidDeck-Proton-11-11.1\",\"valve\":false}")
        }
        val before = request.readText()
        assertFalse(ProtonExtras.checkLatest(activity))
        menu.checkUpdates()
        waitUntil { menu.protonRows.singleOrNull { it.id == "droiddeck" }?.installed == "DroidDeck-Proton-11-12" && menu.protonBusyId == null }
        // the app's default is on the older build: it stays installed and the default is not moved
        assertTrue(older.isDirectory)
        assertEquals(listOf("DroidDeck-Proton-11-11.1", "DroidDeck-Proton-11-12"), ProtonExtras.installedAll(activity, ProtonExtras.tools.first { it.id == "droiddeck" }))
        assertEquals(before, request.readText())
        assertTrue(ProtonExtras.installedAll(activity, ProtonExtras.tools.first { it.id == "ge" }).isEmpty())
        assertTrue(ProtonExtras.installedAll(activity, ProtonExtras.tools.first { it.id == "cachyos" }).isEmpty())
    }

    @Test fun theVersionPickerInstallsExactlyThePickedTagAndNothingElse() {
        install("GE-Proton11-12")
        val picks = mutableListOf<String>()
        menu.installer = { tool, _, _ -> attempts.add(tool.id); null }
        menu.pickInstaller = { tool, tag, _ -> picks.add("${tool.id} $tag"); install(tag); null }
        menu.installVersion("ge", "GE-Proton11-5")
        waitUntil { menu.protonBusyId == null && menu.protonRows.any { it.id == "ge" && "GE-Proton11-5" in it.installedAll } }
        assertEquals(listOf("ge GE-Proton11-5"), picks)
        // the ordinary install path (updates, the newest) was not used
        assertTrue(attempts.isEmpty())
        // the newest stays what the Proton list calls installed
        assertEquals("GE-Proton11-12", menu.protonRows.single { it.id == "ge" }.installed)
    }

    @Test fun restoreOriginalProtonFilesRunsTheRestoreAndNotDuringASession() {
        var calls = 0
        menu.restorer = { calls++; 1 }
        SessionState.running = true  // a game is on the tool's files: nothing is touched
        menu.restoreOriginalFiles()
        assertEquals(0, calls)
        SessionState.running = false
        menu.restoreOriginalFiles()
        waitUntil { calls == 1 && menu.protonBusyId == null }
        assertEquals(1, calls)
    }

    @Test fun aFailingRestoreEndsTheBusyStateAndShowsAMessage() {
        menu.restorer = { error("disk") }
        menu.restoreOriginalFiles()
        waitUntil { menu.protonBusyId == null }
        assertEquals(activity.getString(R.string.proton_restore_failed), org.robolectric.shadows.ShadowToast.getTextOfLatestToast())
    }

    @Test fun downloadsWaitForTheSessionNetworkPowerAndOtherInstallWork() {
        install("DroidDeck-Proton-11-11.1")
        menu.installer = { tool, _, _ -> attempts.add(tool.id); "failed" }
        SessionState.running = true
        menu.ensureAutoUpdates()
        SessionState.running = false
        AutoComponents.online = { false }
        menu.ensureAutoUpdates()
        AutoComponents.online = { true }
        AutoComponents.unfavourable = { true }
        menu.ensureAutoUpdates()
        AutoComponents.unfavourable = { false }
        idle = false
        menu.ensureAutoUpdates()
        assertNull(menu.protonBusyId)
        assertTrue(attempts.isEmpty())
        idle = true
        menu.ensureAutoUpdates()
        waitUntil { menu.protonBusyId == null }
        assertEquals(listOf("droiddeck"), attempts)
    }

    @Test fun aFinishedInstallStartsTheComponentCheckAndAFailedOneDoesNot() {
        var checks = 0
        val watched = ProtonMenu(activity, Handler(Looper.getMainLooper()), onInstalled = { checks++ }) { idle }
        watched.installer = { tool, _, _ -> install("${tool.prefix}-11-12"); null }
        watched.installProton("droiddeck")
        waitUntil { watched.protonBusyId == null && checks == 1 }
        assertEquals(1, checks)
        watched.installer = { _, _, _ -> "failed" }
        watched.installProton("ge")
        waitUntil { watched.protonBusyId == null }
        assertEquals(1, checks)
    }

    /* a player log (vivo MT8799): the session script's DroidDeck-Proton download dropped (curl 56) and it kept the request for the
     * next session; the next session had none (no 'installing Proton' line). The app's own install of a missing DroidDeck-Proton
     * takes the request off the queue before it downloads: when that download fails too, nothing asks for it again. */
    @Test fun aFailedInstallOfAMissingProtonKeepsTheSessionRequest() {
        val own = ProtonExtras.tools.first { it.id == "droiddeck" }
        ProtonExtras.enqueue(activity, own)
        assertTrue(ProtonExtras.queued(activity, own))
        menu.installer = { tool, _, _ -> attempts.add(tool.id); "download failed" }
        menu.ensureAutoUpdates()
        waitUntil { menu.protonBusyId == null && attempts.isNotEmpty() }
        assertEquals(listOf("droiddeck"), attempts)
        assertTrue("the session script still gets the request after the app's own download failed", ProtonExtras.queued(activity, own))
    }

    @Test fun aFailedUpdateDoesNotLoopOrBlockOtherInstalledFamilies() {
        val ge = install("GE-Proton11-11")
        install("DroidDeck-Proton-11-11.1")
        menu.installer = { tool, _, _ ->
            attempts.add(tool.id)
            if (tool.id == "ge") throw IllegalStateException("download failed")
            install("${tool.prefix}-11-12")
            null
        }
        menu.ensureAutoUpdates()
        waitUntil { menu.protonBusyId == null }
        menu.ensureAutoUpdates()
        waitUntil { menu.protonBusyId == null }
        assertEquals(listOf("ge", "droiddeck"), attempts)
        assertTrue(ge.isDirectory)
        assertEquals(listOf("DroidDeck-Proton-11-12"), ProtonExtras.installedAll(activity, ProtonExtras.tools.first { it.id == "droiddeck" }))
        assertNull(menu.protonStage)
        assertEquals(-1, menu.protonPercent)
    }

    @Test fun anUninstalledRuntimeOrCurrentProtonDoesNotStartADownload() {
        install("DroidDeck-Proton-11-12")
        menu.installer = { tool, _, _ -> attempts.add(tool.id); null }
        menu.ensureAutoUpdates()
        assertTrue(attempts.isEmpty())
        install("GE-Proton11-11")
        File(root, "usr/bin/gamescope").delete()
        menu.ensureAutoUpdates()
        assertTrue(attempts.isEmpty())
        assertNull(menu.protonBusyId)
    }

    @Test fun aFailedReleaseIsNotRetriedAfterRecreatingTheLauncher() {
        install("DroidDeck-Proton-11-11.1")
        menu.installer = { tool, _, _ -> attempts.add(tool.id); "failed" }
        menu.ensureAutoUpdates()
        waitUntil { menu.protonBusyId == null }
        val recreated = Robolectric.buildActivity(Activity::class.java).setup().get()
        val next = ProtonMenu(recreated, Handler(Looper.getMainLooper()))
        next.installer = { tool, _, _ -> attempts.add(tool.id); "failed" }
        next.ensureAutoUpdates()
        assertNull(next.protonBusyId)
        assertEquals(listOf("droiddeck"), attempts)
    }

    @Test fun automaticUpdatesWaitForEveryNonEndedSessionPhaseEvenWhenRunningIsFalse() {
        install("DroidDeck-Proton-11-11.1")
        for (phase in SessionPhase.entries.filter { it != SessionPhase.IDLE && it != SessionPhase.FAILED }) {
            SessionState.phase = phase
            menu.ensureAutoUpdates()
            assertNull("Must wait during $phase", menu.protonBusyId)
        }
        SessionState.phase = SessionPhase.FAILED
        menu.ensureAutoUpdates()
        waitUntil { menu.protonBusyId == null }
        assertEquals("DroidDeck-Proton-11-12", ProtonExtras.installed(activity, ProtonExtras.tools.first { it.id == "droiddeck" }))
    }

    @Test fun droidDeckProtonIsInstalledWhenMissingUnlessTheUserRemovedIt() {
        menu.installer = { tool, _, _ -> attempts.add(tool.id); install("${tool.prefix}-11-12"); null }
        ProtonExtras.setDeclined(activity, true)
        menu.ensureAutoUpdates()
        assertNull(menu.protonBusyId)
        assertTrue(attempts.isEmpty())
        ProtonExtras.setDeclined(activity, false)
        menu.ensureAutoUpdates()
        waitUntil { menu.protonBusyId == null }
        assertEquals(listOf("droiddeck"), attempts)
        assertEquals("DroidDeck-Proton-11-12", ProtonExtras.installed(activity, ProtonExtras.tools.first { it.id == "droiddeck" }))
        assertTrue(ProtonExtras.installedAll(activity, ProtonExtras.tools.first { it.id == "ge" }).isEmpty())
        menu.removeProton("droiddeck")
        waitUntil { menu.protonBusyId == null }
        assertTrue(ProtonExtras.declined(activity))
        menu.installer = { _, _, _ -> "failed" }
        menu.installProton("droiddeck")
        waitUntil { menu.protonBusyId == null }
        assertTrue(ProtonExtras.declined(activity))
        menu.installer = { tool, _, _ -> install("${tool.prefix}-11-12"); null }
        menu.installProton("droiddeck")
        waitUntil { menu.protonBusyId == null }
        assertFalse(ProtonExtras.declined(activity))
    }

    @Test fun aPendingAnimatedLaunchPreventsAnAutomaticInstall() {
        install("DroidDeck-Proton-11-11.1")
        val launcher = Robolectric.buildActivity(FrontEndActivity::class.java).get()
        val protons = ReflectionHelpers.getField<ProtonMenu>(launcher, "protons")
        protons.installer = { tool, _, _ -> attempts.add(tool.id); "failed" }
        Motion.refresh(launcher)
        LaunchOrigin.mark(Rect(0f, 0f, 100f, 100f), "game")
        launcher.startActivity(Intent(launcher, SessionActivity::class.java))
        assertNotNull(ReflectionHelpers.callInstanceMethod<Any?>(launcher, "getFlood"))
        assertNull(shadowOf(launcher).nextStartedActivity)
        protons.ensureAutoUpdates()
        assertNull(protons.protonBusyId)
        assertTrue(attempts.isEmpty())
    }

    @Test fun anAnimatedLaunchRechecksTheProtonInstallGuardBeforeStarting() {
        val launcher = Robolectric.buildActivity(FrontEndActivity::class.java).get()
        Motion.refresh(launcher)
        LaunchOrigin.mark(Rect(0f, 0f, 100f, 100f), "game")
        launcher.startActivity(Intent(launcher, SessionActivity::class.java))
        val pending = requireNotNull(ReflectionHelpers.callInstanceMethod<Any?>(launcher, "getFlood"))
        ReflectionHelpers.getField<ProtonMenu>(launcher, "protons").protonBusyId = "droiddeck"
        FrontEndActivity::class.java.getDeclaredMethod("launchFlooded", pending.javaClass)
            .apply { isAccessible = true }.invoke(launcher, pending)
        assertNull(shadowOf(launcher).nextStartedActivity)
        assertNull(ReflectionHelpers.callInstanceMethod<Any?>(launcher, "getFlood"))
        assertNull(LaunchOrigin.flooding)
    }

    // 11-04: DroidDeck-Proton 11-12.1 appeared upstream and v0.5.5.2 put every player's games on it. Under the pin a new upstream
    // build is never downloaded, a build a game is on is never removed, and a player with no validated build gets one NEXT to his.
    @Test fun aNewUpstreamDroidDeckProtonIsNotDownloadedAndNothingIsRemoved() {
        ProtonExtras.validatedOwn = listOf("DroidDeck-Proton-11-11.10", "DroidDeck-Proton-11-11.11")
        val mine = install("DroidDeck-Proton-11-11.11")
        File(root, "root/.local/share/Steam/config/config.vdf").apply { parentFile!!.mkdirs() }.writeText(
            "\"InstallConfigStore\" { \"Software\" { \"Valve\" { \"Steam\" { \"CompatToolMapping\" { \"42\" { \"name\" \"DroidDeck-Proton-11-11.11\" } } } } } }")
        val cache = File(activity.filesDir, "proton-latest.json")
        val latest = JSONObject(cache.readText()).put("droiddeck", JSONObject().put("tag", "DroidDeck-Proton-11-12.1").put("at", System.currentTimeMillis()))
        cache.writeText(latest.toString())  // what v0.5.5.2 cached
        menu.installer = { tool, _, _ -> attempts.add(tool.id); null }
        menu.checkUpdates()
        waitUntil { menu.protonBusyId == null }
        menu.ensureAutoUpdates()
        waitUntil { menu.protonBusyId == null }
        assertTrue(attempts.isEmpty())
        assertTrue(mine.isDirectory)
        assertNull(ProtonExtras.update(activity, ProtonExtras.tools.first { it.id == "droiddeck" }))
    }

    @Test fun aNewerValidatedBuildIsOfferedButNotInstalledOnItsOwn() {
        ProtonExtras.validatedOwn = listOf("DroidDeck-Proton-11-11.10", "DroidDeck-Proton-11-11.11")
        install("DroidDeck-Proton 11-11.10")
        menu.installer = { tool, _, _ -> attempts.add(tool.id); null }
        menu.ensureAutoUpdates()
        waitUntil { menu.protonBusyId == null }
        assertTrue(attempts.isEmpty())
        val own = ProtonExtras.tools.first { it.id == "droiddeck" }
        assertEquals("DroidDeck-Proton-11-11.11", ProtonExtras.update(activity, own))
        assertNull(ProtonExtras.autoUpdate(activity, own))
        // the player taps the offered update: that build is what gets installed (11-11.11 stays selectable)
        val wanted = mutableListOf<String?>()
        menu.installer = { _, want, _ -> wanted.add(want); null }
        menu.installProton("droiddeck")
        waitUntil { menu.protonBusyId == null && wanted.isNotEmpty() }
        assertEquals(listOf<String?>("DroidDeck-Proton-11-11.11"), wanted)
    }

    @Test fun aPlayerMovedTo1112GetsTheValidatedBuildNextToItAndKeepsBoth() {
        ProtonExtras.validatedOwn = listOf("DroidDeck-Proton-11-11.10", "DroidDeck-Proton-11-11.11")
        install("DroidDeck-Proton 11-12.1")
        File(root, "root/.local/share/Steam/config/config.vdf").apply { parentFile!!.mkdirs() }.writeText(
            "\"InstallConfigStore\" { \"Software\" { \"Valve\" { \"Steam\" { \"CompatToolMapping\" { \"42\" { \"name\" \"DroidDeck-Proton-11-12.1\" } } } } } }")
        val asked = mutableListOf<String?>()
        menu.installer = { tool, want, _ ->
            asked.add(want)
            assertEquals(want, ProtonExtras.update(activity, tool))
            install("DroidDeck-Proton 11-11.10")
            null
        }
        menu.ensureAutoUpdates()
        waitUntil { menu.protonBusyId == null && asked.isNotEmpty() }
        menu.ensureAutoUpdates()
        waitUntil { menu.protonBusyId == null }
        assertEquals(listOf<String?>("DroidDeck-Proton-11-11.10"), asked)
        assertEquals(listOf("DroidDeck-Proton 11-11.10", "DroidDeck-Proton 11-12.1"),
            ProtonExtras.installedAll(activity, ProtonExtras.tools.first { it.id == "droiddeck" }))
    }

    // Player log 11-15 (v0.5.6): only DroidDeck-Proton 11-11.11, Resident Evil 5 installed; the known-games table starts it on 11-11.10.
    // The app installs 11-11.10 by itself next to 11-11.11 (nothing moved or removed); the Proton list row says why. Fails on 189164c0a.
    @Test fun aBuildAKnownGameNeedsIsInstalledByItselfNextToTheNewerOneAndBothStay() {
        // Nexus ships 11-12.1 first (acb4d0d); this mechanism is tested with MaliBridge 0.5.7's list, where 11-11.11 is the newest.
        ProtonExtras.validatedOwn = listOf("DroidDeck-Proton-11-11.10", "DroidDeck-Proton-11-11.11")
        ProtonExtras.setDeclined(activity, false)
        install("DroidDeck-Proton 11-11.11")
        File(root, "root/.local/share/droiddeck-compat/known-games.json").apply { parentFile!!.mkdirs() }
            .writeText("""{"version": 1, "games": {"21690": {"valve": false, "dir": "DroidDeck-Proton 11-11.10"}}}""")
        File(root, "root/.local/share/Steam/steamapps/appmanifest_21690.acf").apply { parentFile!!.mkdirs() }
            .writeText("\"AppState\" { \"appid\" \"21690\" }")
        menu.refreshProtons()
        val row = menu.protonRows.first { it.id == "droiddeck" }
        assertEquals("DroidDeck-Proton-11-11.10", row.update)
        assertEquals("Resident Evil 5", row.neededFor)
        val asked = mutableListOf<String?>()
        menu.installer = { _, want, _ -> asked.add(want); install("DroidDeck-Proton 11-11.10"); null }
        menu.ensureAutoUpdates()
        waitUntil { menu.protonBusyId == null && asked.isNotEmpty() }
        menu.ensureAutoUpdates()
        waitUntil { menu.protonBusyId == null }
        assertEquals(listOf<String?>("DroidDeck-Proton-11-11.10"), asked)
        assertEquals(listOf("DroidDeck-Proton 11-11.10", "DroidDeck-Proton 11-11.11"),
            ProtonExtras.installedAll(activity, ProtonExtras.tools.first { it.id == "droiddeck" }))
        assertNull(menu.protonRows.first { it.id == "droiddeck" }.update)
    }

    @Test fun aCancellationDuringTeardownCannotPublishIdleEarly() {
        val session = watchCancellation(SessionPhase.STOPPING)
        assertEquals(SessionPhase.STOPPING, SessionState.phase)
        assertTrue(SessionState.stopRequested)
        assertFalse(session.isFinishing)
    }

    @Test fun cancellationBeforeSessionStartupStillFinishesTheActivity() {
        val session = watchCancellation(SessionPhase.PREPARING)
        assertEquals(SessionPhase.IDLE, SessionState.phase)
        assertFalse(SessionState.stopRequested)
        assertTrue(session.isFinishing)
    }

    private fun watchCancellation(phase: SessionPhase): SessionActivity {
        val session = Robolectric.buildActivity(SessionActivity::class.java).get()
        ReflectionHelpers.setField(session, "loading", LoadingState(session).apply { visible = false })
        SessionState.phase = phase
        SessionState.stopRequested = true
        try {
            ReflectionHelpers.callInstanceMethod<Void>(session, "watchSession")
            shadowOf(Looper.getMainLooper()).idle()
        } finally {
            ReflectionHelpers.setField(session, "watching", false)
            shadowOf(Looper.getMainLooper()).idleFor(500, TimeUnit.MILLISECONDS)
        }
        return session
    }
}
