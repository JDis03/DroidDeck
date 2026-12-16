package com.droiddeck.launcher.core

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/** 11-29 (FEX dumps): diagnostic hex runs and our own session ids must survive the device log
 *  writer; real secrets must still go. RED on 71bb475 for the first three tests. */
class LogRedactorHexDiagTest {
    private val hex96 = "48895c2408574883ec20488bd9e8c4ffffff488bcb33d2e8aaaaaaaa4c8d0d11223344488b4b10" + "4883c4205fc3cccccccccccccc"
    private val hex128 = (hex96 + "0123456789abcdef0123456789abcdef").take(128)

    @Test fun fexBytesDumpKept() {
        val line = "E 184 MBAV tid 184 rip 6FF7B60F89 rw 0 addr 149C1F79C90 prot 20/20 bytes@6FF7B60F29 $hex96"
        assertEquals(line, LogRedactor.redact(line))
    }

    @Test fun fexStackDumpKept() {
        val line = "E 184 MBAV stack tid 184 @919F820 ${hex128.uppercase()}"
        assertEquals(line, LogRedactor.redact(line))
    }

    @Test fun ourSessionIdKept() {
        val line = "{\"t\":1795731678824,\"event\":\"session.created\",\"sessionId\":\"2026-11-29-01-steam\",\"mode\":\"steam\"}"
        assertEquals(line, LogRedactor.redact(line))
    }

    @Test fun unlabelledMixedTokenStillRedacted() {
        val tok = "AbCdEf0123456789_-QzXy" .repeat(5) // 110 chars, not pure hex
        assertTrue(LogRedactor.redact("got $tok end").contains("<redacted:token>"))
    }

    @Test fun steamSessionCookieStillRedacted() {
        val out = LogRedactor.redact("{\"sessionid\":\"a1b2c3d4e5f6a1b2c3d4e5f6\"}")
        assertFalse(out, out.contains("a1b2c3d4e5f6a1b2c3d4e5f6"))
    }

    @Test fun labelledHexTicketStillRedacted() {
        val out = LogRedactor.redact("ticket=$hex96")
        assertFalse(out, out.contains(hex96))
    }

    @Test fun bareLongHexWithoutDumpMarkerStillRedacted() {
        // no '@<address>' / dump marker before it: an unlabelled 96-hex blob stays treated as a possible secret
        val out = LogRedactor.redact("value $hex96")
        assertFalse(out, out.contains(hex96))
    }
}
