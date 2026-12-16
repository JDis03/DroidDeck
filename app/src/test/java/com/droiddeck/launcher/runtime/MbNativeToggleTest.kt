package com.droiddeck.launcher.runtime

import android.content.Context
import androidx.test.core.app.ApplicationProvider
import com.droiddeck.launcher.R
import com.droiddeck.launcher.session.ProtonExtras
import com.droiddeck.launcher.session.SessionPrefs
import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

/**
 * MaliBridge on DroidDeck 0.7.11: proot stays the default, as every MaliBridge player has it today; upstream's
 * "Run without proot" stays a switch, and the session follows it. DroidDeck-Bionic is never listed with the bridge.
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class MbNativeToggleTest {
    private val context: Context = ApplicationProvider.getApplicationContext()

    private fun nativeReadyRoot(): File = LinuxRuntime.rootDir(context).also { root ->
        File(root, "usr/lib").mkdirs()
        File(root, "usr/lib/ld-linux-aarch64.so.1").writeText("")
        File(root, NativeGuest.HOOK).writeText("")
    }

    @Test fun aFreshInstallRunsUnderProot() {
        nativeReadyRoot()
        assertFalse(SessionPrefs.nativeUserland(context))
        assertFalse(NativeGuest.enabled(context))
    }

    @Test fun theSwitchReachesTheSession() {
        val root = nativeReadyRoot()
        SessionPrefs.setNativeUserland(context, true)
        assertTrue(NativeGuest.enabled(context))
        // what the session scripts read to know they run without proot (steam-compatibility: DDNATV_ROOT)
        val env = NativeGuest.sessionEnvironment(root, listOf("/proc"), "/usr/local/bin/droiddeck-session")
        assertEquals(root.path, env["DDNATV_ROOT"])
        assertTrue(env.getValue("LD_PRELOAD").endsWith(NativeGuest.hook(root).path))
        SessionPrefs.setNativeUserland(context, false)
        assertFalse(NativeGuest.enabled(context))
    }

    @Test fun bionicIsListedOnlyWithoutProotAndWithoutTheBridge() {
        assertFalse(ProtonExtras.bionicListed(native = false, bridge = false))
        assertFalse(ProtonExtras.bionicListed(native = false, bridge = true))
        assertFalse(ProtonExtras.bionicListed(native = true, bridge = true))
        assertTrue(ProtonExtras.bionicListed(native = true, bridge = false))
    }

    @Test fun theSwitchCarriesTheGoBackNote() {
        assertTrue(context.getString(R.string.perf_native_userland_mb_note).isNotBlank())
    }
}
