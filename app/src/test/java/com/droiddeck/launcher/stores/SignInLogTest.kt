package com.droiddeck.launcher.stores

import com.droiddeck.launcher.core.LogRedactor
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * a player's a player log (11-10): two sessions, no game, and nothing anywhere saying whether the Epic sign-in worked. The web sign-in
 * (StoreLoginActivity: Epic, GOG, Amazon, the Epic launcher's own sign-in) told only logcat about failures and nothing about a
 * success or a closed window. Each attempt now leaves one line in the stores log (which the Send logs zip carries).
 */
class SignInLogTest {
    private val lines = ArrayList<Pair<String, Boolean>>()
    private fun attempt(label: String = "Epic Games") = SignInAttempt(label) { line, warn -> lines.add(line to warn) }

    @Test fun successIsOneLineAndClosingAfterItAddsNothing() {
        val a = attempt()
        a.signedIn()
        a.closed()
        assertEquals(listOf("Epic Games: signed in" to false), lines)
    }

    @Test fun aFailureIsAWarningWithItsReasonAndAWindowClosedAfterItSaysSo() {
        val a = attempt()
        a.failed("code exchange failed (invalid_grant)")
        a.closed()
        assertEquals(
            listOf("Epic Games: sign-in failed: code exchange failed (invalid_grant)" to true, "Epic Games: sign-in closed before it finished" to false),
            lines,
        )
    }

    @Test fun aRetryAfterAFailureThatWorksEndsSignedIn() {
        val a = attempt("GOG")
        a.failed("no access token in the redirect")
        a.signedIn()
        a.closed()
        assertEquals(listOf("GOG: sign-in failed: no access token in the redirect", "GOG: signed in"), lines.map { it.first })
    }

    @Test fun closingWithoutAnyResultIsCancelled() {
        attempt("Amazon Games").closed()
        assertEquals(listOf("Amazon Games: sign-in closed before it finished" to false), lines)
    }

    @Test fun closedIsWrittenOnce() {
        val a = attempt()
        a.closed(); a.closed()
        assertEquals(1, lines.size)
    }

    @Test fun pageErrorsAndStartFailuresAreWarnings() {
        val a = attempt()
        a.pageError("http 403")
        assertEquals("Epic Games: sign-in page error: http 403" to true, lines.last())
        val b = attempt("Amazon Games")
        b.couldNotStart("the store engine is missing")
        b.closed()
        assertEquals(listOf("Amazon Games: sign-in could not start: the store engine is missing" to true), lines.drop(1))
    }

    @Test fun aFailureWithoutAReasonStillSaysFailed() {
        attempt().failed(null)
        assertEquals("Epic Games: sign-in failed: no reason given" to true, lines.single())
    }

    @Test fun reasonsCarryCategoriesOnlyNeverAccountText() {
        assertEquals("invalid_grant", SignInLog.reason("invalid_grant"))
        assertEquals("net::ERR_NAME_NOT_RESOLVED", SignInLog.reason("net::ERR_NAME_NOT_RESOLVED"))
        assertEquals("unreadable", SignInLog.reason("user mail@example.com not found"))
        assertEquals("unreadable", SignInLog.reason("x".repeat(200)))
        assertEquals("no reason given", SignInLog.reason(" "))
    }

    /** L9: the scrubber must keep every one of these lines as written, for every store. */
    @Test fun theZipScrubberKeepsEveryLineWhole() {
        for (store in Store.entries) {
            val a = SignInAttempt(store.label) { line, warn -> lines.add(line to warn) }
            a.failed("code exchange failed (invalid_grant)")
            a.pageError("http 403")
            a.pageError("net::ERR_INTERNET_DISCONNECTED (-2)")
            a.couldNotStart("the store engine is missing")
            a.closed()
            a.signedIn()
        }
        for ((line, _) in lines) {
            assertEquals(line, StoreLog.redactLine(line))
            assertEquals(line, LogRedactor.redactForShare(line))
        }
    }
}
