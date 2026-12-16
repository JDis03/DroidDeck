package com.droiddeck.launcher.session

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * PIXEL-REAL-RESULT-20261110: the ~3 GB runtime (and Proton, the desktop package, Steam's 362 MB client) started
 * downloading on mobile data with no question (SessionActivity.installThenStart, LinuxRuntimeInstaller has no
 * metered check). On mobile data the player is asked once per start; Wi-Fi and unmetered networks are unchanged.
 */
class MeteredDownloadsTest {
    private val all = MeteredDownloads.Needs(runtime = true, resume = false, desktop = false, proton = true, steamClient = true)

    @Test fun mobileDataWithABigDownloadAsks() {
        assertTrue(MeteredDownloads.shouldAsk(metered = true, needs = all, acceptedThisStart = false))
    }

    @Test fun wifiNeverAsks() {
        assertFalse(MeteredDownloads.shouldAsk(metered = false, needs = all, acceptedThisStart = false))
    }

    @Test fun nothingToDownloadNeverAsks() {
        assertFalse(MeteredDownloads.shouldAsk(true, MeteredDownloads.Needs(false, false, false, false, false), false))
    }

    @Test fun askedOncePerStart() {
        assertFalse(MeteredDownloads.shouldAsk(metered = true, needs = all, acceptedThisStart = true))
    }

    @Test fun theQuestionNamesEveryPart() {
        assertEquals(listOf("runtime", "proton", "steam"), MeteredDownloads.parts(all))
        assertEquals(listOf("desktop"), MeteredDownloads.parts(MeteredDownloads.Needs(false, false, true, false, false)))
        assertEquals(listOf("runtime"), MeteredDownloads.parts(MeteredDownloads.Needs(false, true, false, false, false)))
    }
}
