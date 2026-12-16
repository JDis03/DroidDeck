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

/**
 * KNOWN-TOOL-INSTALL (a player log, Mali-G720 on mobile data through a VPN, public 0.5.6): Resident Evil 5 closed at all five starts;
 * no DroidDeck-Proton was installed, the known-games table starts it on DroidDeck-Proton 11-11.10, and nothing asked for the tool
 * (app.log only 'DroidDeck-Proton not requested: WAIT_NETWORK (failed): ... keeps waiting for it (offline)' for another title,
 * while the network was validated and metered). The guest now asks with reason "known" for such a title; the app asks the player
 * once on mobile data, power saving, a hot phone or a network that is not validated ([Install] queues it whatever the network), and
 * queues it silently on a good network. The log line says why it waits instead of always 'offline'.
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class CompatInstallKnownTest {
    private val context: Context get() = RuntimeEnvironment.getApplication()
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

    @Test
    fun aKnownTitleOnMobileDataAsksThePlayerOnce() {
        AutoComponents.unfavourable = { true }
        assertEquals(CompatInstall.Outcome.PROMPT_WAITING, CompatInstall.request(context, CompatInstall.KNOWN, "21690"))
        assertFalse(requests.exists())
        CompatInstall.refuse(context, "21690")
        assertEquals(CompatInstall.Outcome.WAIT_NETWORK, CompatInstall.request(context, CompatInstall.KNOWN, "21690"))
    }

    @Test
    fun aKnownTitleOnAGoodNetworkQueuesTheDownloadSilently() {
        assertEquals(CompatInstall.Outcome.QUEUED, CompatInstall.request(context, CompatInstall.KNOWN, "21690"))
        assertEquals(listOf("droiddeck --tag " + ProtonExtras.pinnedDefault()), requests.readLines().filter { it.isNotBlank() })
    }

    @Test
    fun aNetworkThatIsNotValidatedStillAsksForAClosedOrKnownTitle() {
        AutoComponents.online = { false }
        assertEquals(CompatInstall.Outcome.PROMPT_WAITING, CompatInstall.request(context, CompatInstall.FAILED, "2356560"))
        assertEquals(CompatInstall.Outcome.PROMPT_WAITING, CompatInstall.request(context, CompatInstall.KNOWN, "21690"))
        assertEquals(CompatInstall.Outcome.WAIT_NETWORK, CompatInstall.request(context, "new", "10"))
        assertFalse(requests.exists())
        CompatInstall.accept(context)
        assertTrue(requests.isFile)
    }

    @Test
    fun theWaitSaysWhyAndNeverCallsAMeteredNetworkOffline() {
        assertEquals("no validated network", CompatInstall.whyWaiting(online = false, unfavourable = false, refused = false))
        assertEquals("mobile data, power saving or a hot phone", CompatInstall.whyWaiting(online = true, unfavourable = true, refused = false))
        assertEquals("the player chose Not now for this title", CompatInstall.whyWaiting(online = true, unfavourable = true, refused = true))
    }
}
