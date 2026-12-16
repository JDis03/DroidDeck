package com.droiddeck.launcher.session

import android.app.Application
import android.content.Context
import java.io.File
import java.io.IOException
import java.net.InetAddress
import java.net.ServerSocket
import java.util.concurrent.atomic.AtomicInteger
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

/** Send logs on networks that cannot reach the first host (players in mainland China: the old log host): the upload goes to the
 *  second host, a host that answered (429, 413) is never retried elsewhere, and an upload whose body was sent is never sent twice. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class LogUploadHostTest {
    private val app: Application get() = RuntimeEnvironment.getApplication()
    private val servers = mutableListOf<ServerSocket>()
    private val saved = LogUpload.endpoints
    private lateinit var zip: File

    /** A local host (plain sockets: no HTTP server class on the unit-test classpath) that counts its uploads and answers
     *  [status] after [delayMs]. */
    private fun host(status: Int, code: String = "ML-T777", delayMs: Long = 0): Pair<String, AtomicInteger> {
        val hits = AtomicInteger()
        val ss = ServerSocket(0, 8, InetAddress.getByName("127.0.0.1")); servers += ss
        Thread {
            while (!ss.isClosed) {
                val sock = runCatching { ss.accept() }.getOrNull() ?: break
                runCatching {
                    sock.use { k ->
                        val inp = k.getInputStream(); val head = StringBuilder()
                        while (!head.endsWith("\r\n\r\n")) { val b = inp.read(); if (b < 0) break; head.append(b.toChar()) }
                        val len = Regex("(?i)content-length: *(\\d+)").find(head)?.groupValues?.get(1)?.toInt() ?: 0
                        var left = len; val buf = ByteArray(4096)
                        while (left > 0) { val n = inp.read(buf, 0, minOf(left, buf.size)); if (n < 0) break; left -= n }
                        hits.incrementAndGet()
                        if (delayMs > 0) Thread.sleep(delayMs)
                        val body = if (status == 201) """{"code":"$code"}""" else """{"error":"x"}"""
                        k.getOutputStream().write("HTTP/1.1 $status X\r\nContent-Type: application/json\r\nContent-Length: ${body.length}\r\nConnection: close\r\n\r\n$body".toByteArray())
                        k.getOutputStream().flush()
                    }
                }
            }
        }.apply { isDaemon = true; start() }
        return "http://127.0.0.1:${ss.localPort}/v1/logs" to hits
    }

    /** A port nothing listens on (connection refused, like a blocked host). */
    private fun deadHost(): String = ServerSocket(0).use { "http://127.0.0.1:${it.localPort}/v1/logs" }

    @Before fun setUp() {
        app.getSharedPreferences("log_upload", Context.MODE_PRIVATE).edit().clear().commit()
        zip = File.createTempFile("logs", ".zip").apply { writeBytes(byteArrayOf(0x50, 0x4b, 3, 4) + ByteArray(60)) }
    }

    @After fun tearDown() {
        servers.forEach { runCatching { it.close() } }
        LogUpload.endpoints = saved; LogUpload.readTimeoutMs = 120_000; LogUpload.connectTimeoutMs = 15_000
        zip.delete()
    }

    @Test fun anUnreachableFirstHostFallsBackToTheSecondAndTheSecondGoesFirstNextTime() {
        val dead = deadHost()
        val (second, hits) = host(201)
        LogUpload.endpoints = listOf(dead, second)
        assertEquals("ML-T777", LogUpload.upload(app, zip, ""))
        assertEquals(1, hits.get())
        assertEquals(listOf(second, dead), LogUpload.orderedEndpoints(app))
        assertEquals("ML-T777", LogUpload.upload(app, zip, ""))
        assertEquals(2, hits.get())
    }

    @Test fun aHostThatAnswersIsNeverRetriedElsewhere() {
        val (first, firstHits) = host(429)
        val (second, secondHits) = host(201)
        LogUpload.endpoints = listOf(first, second)
        try { LogUpload.upload(app, zip, ""); fail("a 429 must reach the player as too many uploads") } catch (e: LogUpload.Refused) {
            assertEquals(429, e.status)
        }
        assertEquals(1, firstHits.get()); assertEquals(0, secondHits.get())
    }

    @Test fun anUploadWhoseBodyWasSentIsNotSentAgain() {
        val (slow, slowHits) = host(201, delayMs = 1500)
        val (second, secondHits) = host(201, code = "ML-T888")
        LogUpload.endpoints = listOf(slow, second); LogUpload.readTimeoutMs = 300
        try { LogUpload.upload(app, zip, ""); fail("a timeout after the body went out must fail, not upload twice") } catch (e: IOException) { }
        assertEquals(1, slowHits.get()); assertEquals(0, secondHits.get())
    }

    @Test fun theLineNamesTheHostThatWorked() {
        assertTrue(LogUpload.viaLine("https://logs.malibridge.com/v1/logs").contains("logs.malibridge.com"))
    }
}
