package com.droiddeck.launcher.stores

import com.droiddeck.launcher.core.LogRedactor
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * The Epic launch line ("launch requested -> exchange code or why not") now also goes to the stores log, and the zip scrubber
 * must keep it whole. Before: 'epic launch id=<32 hex> ...' lost the game to '<redacted:key>' in every shared app.log
 * (redactForShare takes a 32-hex id for a key), so a log never said WHICH game's launch had no code.
 */
class EpicLaunchLineScrubTest {
    private val hexId = "c4763f236d08423eb47b4c3008779c84"

    @Test fun theLaunchLineNamesTheGameAndSurvivesTheScrubber() {
        val ok = StoreLaunch.epicLogLine(hexId, StoreLaunch.CodeResult(true, "ok", "yes", 312, 32), "Borderlands 2")
        assertEquals("epic launch \"Borderlands 2\" code=yes reason=ok ms=312 len=32 ovt=yes", ok)
        assertEquals(ok, LogRedactor.redactForShare(ok))
        assertEquals(ok, StoreLog.redactLine(ok))
        val no = StoreLaunch.epicLogLine(hexId, StoreLaunch.CodeResult(false, "signed-out", ms = 4), "Borderlands 2")
        assertEquals(no, LogRedactor.redactForShare(no))
        assertTrue(no.contains("reason=signed-out"))
        assertFalse(ok.contains("AUTH_PASSWORD"))
    }

    @Test fun withoutATitleTheIdIsGivenAsBefore() {
        val r = StoreLaunch.CodeResult(false, "not-installed")
        assertEquals("epic launch id=Fortnite code=no reason=not-installed ms=0", StoreLaunch.epicLogLine("Fortnite", r, null))
    }
}
