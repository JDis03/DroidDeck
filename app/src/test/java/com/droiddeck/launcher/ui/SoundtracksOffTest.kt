package com.droiddeck.launcher.ui

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config
import java.io.File

/** MaliBridge leaves out upstream's soundtrack mode: the tab cannot be shown, its media service and permission are not declared. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class SoundtracksOffTest {
    @Test fun theTabStaysOff() {
        val app = RuntimeEnvironment.getApplication()
        NavTabs.load(app)
        assertTrue("soundtracks" in NavTabs.hidden)
        NavTabs.setHidden(app, "soundtracks", false)
        assertTrue("soundtracks" in NavTabs.hidden)
        NavTabs.reset(app)
        assertTrue("soundtracks" in NavTabs.hidden)
    }

    @Test fun noMediaServiceDeclared() {
        val manifest = listOf("src/main/AndroidManifest.xml", "app/src/main/AndroidManifest.xml").map(::File).first { it.isFile }.readText()
        assertFalse(manifest.contains(".playback.SoundtrackService"))
        assertFalse(manifest.contains("android.permission.FOREGROUND_SERVICE_MEDIA_PLAYBACK"))
    }
}
