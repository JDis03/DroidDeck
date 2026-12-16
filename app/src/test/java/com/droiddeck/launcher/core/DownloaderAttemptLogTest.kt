package com.droiddeck.launcher.core

import java.io.File
import java.net.ServerSocket
import java.nio.file.Files
import org.junit.After
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

/**
 * Every download try says what happened, whoever started it (a player log: the desktop package failed
 * twice with only "download failed" and no host, HTTP status or exception anywhere; the attempt lines existed
 * only while the Linux runtime installed). The line is scrubbed: the host only, never the path or query (tokens).
 */
class DownloaderAttemptLogTest {
    private lateinit var server: ServerSocket
    private lateinit var dir: File

    @Before fun setUp() {
        dir = Files.createTempDirectory("downloader-attempt").toFile()
        server = ServerSocket(0)
        Thread {
            try {
                while (!server.isClosed) {
                    server.accept().use { s ->
                        val input = s.getInputStream().bufferedReader(Charsets.ISO_8859_1)
                        while (true) { val l = input.readLine() ?: break; if (l.isEmpty()) break }
                        s.getOutputStream().write("HTTP/1.1 404 X\r\nContent-Length: 0\r\nConnection: close\r\n\r\n".toByteArray())
                    }
                }
            } catch (_: Exception) {
            }
        }.apply { isDaemon = true; start() }
        Downloader.policy = Downloader.SINGLE_TRY
        Downloader.attemptSink = null
    }

    @After fun tearDown() {
        Downloader.policy = Downloader.DEFAULT_POLICY
        server.close()
        dir.deleteRecursively()
    }

    @Test fun theLineNamesHostStatusErrorAndBytesButNoPathOrToken() {
        val a = Downloader.Attempt("https://user:tok123@cdn.example.com/dl/desk.tzst?sig=SECRET42", "https://user:tok123@cdn.example.com/dl/desk.tzst?sig=SECRET42")
        a.httpStatus = 403
        a.error = "java.io.FileNotFoundException: https://cdn.example.com/dl/desk.tzst?sig=SECRET42"
        a.bytes = 10
        a.total = 100
        a.outcome = "FAILED"
        val line = Downloader.attemptLine(a)
        assertTrue(line, line.contains("host cdn.example.com"))
        assertTrue(line, line.contains("HTTP 403"))
        assertTrue(line, line.contains("FileNotFoundException"))
        assertTrue(line, line.contains("received 10 of 100 bytes"))
        assertFalse(line, line.contains("SECRET42"))
        assertFalse(line, line.contains("tok123"))
        assertFalse(line, line.contains("/dl/desk.tzst"))
    }

    @Test fun aFailedDownloadWithNoSinkLeavesItsSummaryOnTheCallingThread() {
        val ok = Downloader.downloadFile("http://127.0.0.1:${server.localPort}/desk.tzst", File(dir, "desk.tzst"), false, null)
        assertFalse(ok)
        val summary = Downloader.lastAttemptSummary()
        assertNotNull(summary)
        assertTrue(summary!!, summary.contains("host 127.0.0.1"))
        assertTrue(summary, summary.contains("HTTP 404"))
    }
}
