package com.droiddeck.launcher.session

import android.content.Context
import com.droiddeck.launcher.frontend.AutoComponents
import com.droiddeck.launcher.runtime.LinuxRuntime
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config
import java.io.File

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class CompatInstallTest {
    private val context: Context get() = RuntimeEnvironment.getApplication()
    private val own get() = ProtonExtras.tools.single { it.id == ProtonExtras.OWN }
    private val home get() = File(LinuxRuntime.rootDir(context), "root")
    private val requests get() = File(home, ".dd-proton-extra")
    private val tools get() = File(home, ".local/share/Steam/compatibilitytools.d")

    private val online = AutoComponents.online
    private val unfavourable = AutoComponents.unfavourable

    @Before
    fun clean() {
        tools.deleteRecursively()
        requests.delete()
        ProtonExtras.setDeclined(context, false)
        context.getSharedPreferences("compat-install", Context.MODE_PRIVATE).edit().clear().commit()
        AutoComponents.online = { true }
        AutoComponents.unfavourable = { false }
    }

    @After
    fun restore() {
        AutoComponents.online = online
        AutoComponents.unfavourable = unfavourable
    }

    // MaliBridge asks the session install for the default validated DroidDeck-Proton by its tag (the first of ProtonExtras.VALIDATED_OWN)
    private val pinned get() = "droiddeck --tag " + ProtonExtras.pinnedDefault()

    private fun lines() = if (requests.isFile) requests.readLines().filter { it.isNotBlank() } else emptyList()

    @Test
    fun missingAndNotDeclinedWritesTheRequestOnce() {
        assertEquals(CompatInstall.Outcome.QUEUED, CompatInstall.request(context, "failed", "234140"))
        assertEquals(listOf(pinned), lines())
        assertTrue(ProtonExtras.queued(context, own))
        assertEquals(CompatInstall.Outcome.ALREADY_QUEUED, CompatInstall.request(context, "new", "10"))
        assertEquals(listOf(pinned), lines())
    }

    @Test
    fun anExistingRequestForAnotherToolIsKept() {
        requests.parentFile!!.mkdirs()
        requests.writeText("ge\n")
        assertEquals(CompatInstall.Outcome.QUEUED, CompatInstall.request(context, "new", "10"))
        assertEquals(listOf("ge", pinned), lines())
    }

    @Test
    fun declinedOnlyPromptsAndNeverWritesARequest() {
        ProtonExtras.setDeclined(context, true)
        assertEquals(CompatInstall.Outcome.PROMPT, CompatInstall.request(context, "failed", "234140"))
        assertFalse(requests.exists())
        assertEquals(CompatInstall.Outcome.NOTHING, CompatInstall.request(context, "new", "10"))
        assertFalse(requests.exists())
        assertTrue(ProtonExtras.declined(context))
    }

    @Test
    fun notNowIsRememberedPerTitle() {
        ProtonExtras.setDeclined(context, true)
        CompatInstall.refuse(context, "234140")
        assertEquals(CompatInstall.Outcome.NOTHING, CompatInstall.request(context, "failed", "234140"))
        assertEquals(CompatInstall.Outcome.PROMPT, CompatInstall.request(context, "failed", "99"))
        assertFalse(requests.exists())
    }

    @Test
    fun installInThePromptLiftsTheDeclineAndAsksForTheDownload() {
        ProtonExtras.setDeclined(context, true)
        CompatInstall.accept(context)
        assertFalse(ProtonExtras.declined(context))
        assertEquals(listOf(pinned), lines())
        CompatInstall.accept(context)
        assertEquals(listOf(pinned), lines())
    }

    @Test
    fun offlineOrMeteredNetworksWriteNothing() {
        AutoComponents.online = { false }
        assertEquals(CompatInstall.Outcome.WAIT_NETWORK, CompatInstall.request(context, "new", "10"))
        assertFalse(requests.exists())
        AutoComponents.online = { true }
        AutoComponents.unfavourable = { true }
        assertEquals(CompatInstall.Outcome.WAIT_NETWORK, CompatInstall.request(context, "new", "10"))
        assertFalse(requests.exists())
        AutoComponents.unfavourable = { false }
        assertEquals(CompatInstall.Outcome.QUEUED, CompatInstall.request(context, "new", "10"))
    }

    // a player log (A55, cellular, metered): Monster Hunter Stories closed 4 times with no frame; the guest asked for DroidDeck-Proton
    // three times and the app answered WAIT_NETWORK each time, in a log line only. On mobile data, power saving or a hot phone the
    // player is now asked once per title (nothing is downloaded without that tap); offline there is nothing to ask.
    @Test
    fun aTitleThatClosedOnAMeteredNetworkAsksThePlayerInsteadOfWaitingSilently() {
        AutoComponents.unfavourable = { true }
        assertEquals(CompatInstall.Outcome.PROMPT_WAITING, CompatInstall.request(context, "failed", "2356560"))
        assertFalse(requests.exists())
        // new titles are not worth a question: they keep waiting for a better network
        assertEquals(CompatInstall.Outcome.WAIT_NETWORK, CompatInstall.request(context, "new", "10"))
        assertFalse(requests.exists())
    }

    @Test
    fun notNowOnAMeteredNetworkWaitsForABetterOneWithoutAskingAgain() {
        AutoComponents.unfavourable = { true }
        CompatInstall.refuse(context, "2356560")
        assertEquals(CompatInstall.Outcome.WAIT_NETWORK, CompatInstall.request(context, "failed", "2356560"))
        assertFalse(requests.exists())
        // on Wi-Fi the download is asked for as before ("Not now" is not a decline of DroidDeck-Proton)
        AutoComponents.unfavourable = { false }
        assertEquals(CompatInstall.Outcome.QUEUED, CompatInstall.request(context, "failed", "2356560"))
        assertEquals(listOf(pinned), lines())
    }

    @Test
    fun offlineAClosedTitleStillWaitsAndIsReportedAsAFailure() {
        AutoComponents.online = { false }
        // KNOWN-TOOL-INSTALL: a closed title is asked about on a network that is not validated too; after Not now it waits
        assertEquals(CompatInstall.Outcome.PROMPT_WAITING, CompatInstall.request(context, "failed", "2356560"))
        CompatInstall.refuse(context, "2356560")
        assertEquals(CompatInstall.Outcome.WAIT_NETWORK, CompatInstall.request(context, "failed", "2356560"))
        assertTrue(CompatInstall.isFailure(CompatInstall.Outcome.WAIT_NETWORK, "failed"))
        assertFalse(CompatInstall.isFailure(CompatInstall.Outcome.WAIT_NETWORK, "new"))
        assertFalse(CompatInstall.isFailure(CompatInstall.Outcome.QUEUED, "failed"))
    }

    @Test
    fun installInTheWaitingPromptQueuesTheDownloadOnAMeteredNetwork() {
        AutoComponents.unfavourable = { true }
        assertEquals(CompatInstall.Outcome.PROMPT_WAITING, CompatInstall.request(context, "failed", "2356560"))
        CompatInstall.accept(context)
        assertEquals(listOf(pinned), lines())
        assertEquals(CompatInstall.Outcome.ALREADY_QUEUED, CompatInstall.request(context, "failed", "2356560"))
    }

    @Test
    fun anInstalledToolNeedsNoRequestAndNoPrompt() {
        File(tools, "DroidDeck-Proton 11-11.4").apply {
            mkdirs()
            // 0.7.1 counts a build as installed only when it can run (ProtonExtras.usable): manifest command, Windows tool, executable
            File(this, "toolmanifest.vdf").writeText("\"manifest\" { \"commandline\" \"/proton %verb%\" }")
            File(this, "compatibilitytool.vdf").writeText("\"from_oslist\" \"windows\"")
            File(this, "proton").apply { writeText(""); setExecutable(true) }
        }
        assertEquals(CompatInstall.Outcome.INSTALLED, CompatInstall.request(context, "failed", "234140"))
        ProtonExtras.setDeclined(context, true)
        assertEquals(CompatInstall.Outcome.INSTALLED, CompatInstall.request(context, "failed", "234140"))
        assertFalse(requests.exists())
    }
}
