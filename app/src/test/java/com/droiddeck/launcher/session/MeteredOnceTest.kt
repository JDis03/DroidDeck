package com.droiddeck.launcher.session

import android.content.Context
import com.droiddeck.launcher.frontend.AutoComponents
import com.droiddeck.launcher.runtime.LinuxRuntime
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config
import java.io.File

/** One mobile-data question per start: "Download now" at the session start (MeteredDownloads) also answers
 *  CompatInstall's in-session DroidDeck-Proton question (cdbb17cc4) for that start; a new start asks again. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class MeteredOnceTest {
    private val context: Context get() = RuntimeEnvironment.getApplication()
    private val home get() = File(LinuxRuntime.rootDir(context), "root")
    private val online = AutoComponents.online
    private val unfavourable = AutoComponents.unfavourable

    @Before fun clean() {
        File(home, ".local/share/Steam/compatibilitytools.d").deleteRecursively()
        File(home, ".dd-proton-extra").delete()
        ProtonExtras.setDeclined(context, false)
        context.getSharedPreferences("compat-install", Context.MODE_PRIVATE).edit().clear().commit()
        AutoComponents.online = { true }
        AutoComponents.unfavourable = { true } // mobile data
        MeteredDownloads.newStart()
    }

    @After fun restore() {
        AutoComponents.online = online
        AutoComponents.unfavourable = unfavourable
        MeteredDownloads.newStart()
    }

    @Test fun withoutAnAnswerAtStartTheFailedTitleStillAsks() {
        assertEquals(CompatInstall.Outcome.PROMPT_WAITING, CompatInstall.request(context, "failed", "2356560"))
    }

    @Test fun downloadNowAtStartIsNotAskedAgainInThatStart() {
        MeteredDownloads.accept()
        assertEquals(CompatInstall.Outcome.QUEUED, CompatInstall.request(context, "failed", "2356560"))
    }

    @Test fun aNewStartAsksAgain() {
        MeteredDownloads.accept()
        MeteredDownloads.newStart()
        assertEquals(CompatInstall.Outcome.PROMPT_WAITING, CompatInstall.request(context, "failed", "2356560"))
    }
}
