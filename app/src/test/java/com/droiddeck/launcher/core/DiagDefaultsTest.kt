package com.droiddeck.launcher.core

import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/** DIAG-EVERYTHING: DD_DIAG_ALL=0 in droiddeck-env turns every new recorder off at run time (the logging-cost A/B); default ON. */
@org.junit.runner.RunWith(org.robolectric.RobolectricTestRunner::class)
@org.robolectric.annotation.Config(sdk = [33])
class DiagDefaultsTest {
    @After fun reset() = DiagDefaults.set(DiagDefaults.decide(emptyList()))

    @Test fun theSwitchFileWinsOverTheBuildDefaultAndTheLastLineCounts() {
        assertEquals(true to "build default", DiagDefaults.decide(listOf("DD_PAD_KBM=off")))
        assertEquals(false to "droiddeck-env DD_DIAG_ALL=0", DiagDefaults.decide(listOf("DD_DIAG_ALL=0")))
        assertEquals(false to "droiddeck-env DD_DIAG_ALL=off", DiagDefaults.decide(listOf("DD_DIAG_ALL=1", " DD_DIAG_ALL=OFF ")))
        assertEquals(true to "droiddeck-env DD_DIAG_ALL=1", DiagDefaults.decide(listOf("DD_DIAG_ALL=0", "DD_DIAG_ALL=1")))
        assertEquals(true to "build default", DiagDefaults.decide(listOf("DD_DIAG_ALL=maybe")))
    }

    @Test fun offTurnsTheRecordersOffAndSaysSo() {
        DiagDefaults.set(DiagDefaults.decide(listOf("DD_DIAG_ALL=0")))
        assertFalse(DiagDefaults.on)
        assertEquals("diag all: off (droiddeck-env DD_DIAG_ALL=0)", DiagDefaults.line())
        // the screenshots read the same value (the Setup switch alone cannot turn them on)
        val app = org.robolectric.RuntimeEnvironment.getApplication()
        assertFalse(com.droiddeck.launcher.session.SessionPrefs.diagScreenshots(app))
        DiagDefaults.set(DiagDefaults.decide(emptyList()))
        assertTrue(DiagDefaults.on)
        assertTrue(com.droiddeck.launcher.session.SessionPrefs.diagScreenshots(app))
    }
}
