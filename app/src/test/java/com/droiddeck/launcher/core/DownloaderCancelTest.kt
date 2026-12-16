package com.droiddeck.launcher.core

import java.io.InputStream
import java.net.HttpURLConnection
import java.net.URL
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.CountDownLatch
import java.util.concurrent.ExecutorService
import java.util.concurrent.ThreadPoolExecutor
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

/**
 * a player log: cancelling a download killed the app. Cancellation.cancel() closed the body stream on the download-cancel thread
 * while the download thread still read it; Android's okhttp threw IllegalStateException ("Unbalanced enter/exit") from
 * close(), only IOException was caught, and the uncaught exception ended the process. Nothing thrown on the cancel thread may
 * escape it, and with a connection attached the stream is not closed from there (disconnect() is the abort).
 */
class DownloaderCancelTest {
    private val escaped = CopyOnWriteArrayList<Throwable>()
    private var previous: Thread.UncaughtExceptionHandler? = null

    @Before fun catchUncaught() {
        previous = Thread.getDefaultUncaughtExceptionHandler()
        Thread.setDefaultUncaughtExceptionHandler { t, e -> if (t.name == "download-cancel") escaped += e else previous?.uncaughtException(t, e) }
    }

    @After fun restore() = Thread.setDefaultUncaughtExceptionHandler(previous)

    private class Unbalanced : InputStream() {
        val closed = CountDownLatch(1)
        val closes = AtomicInteger()
        override fun read() = -1
        override fun close() { closes.incrementAndGet(); closed.countDown(); throw IllegalStateException("Unbalanced enter/exit") }
    }

    private class Connection : HttpURLConnection(URL("http://127.0.0.1/")) {
        val gone = CountDownLatch(1)
        override fun disconnect() { gone.countDown(); throw IllegalStateException("Unbalanced enter/exit") }
        override fun usingProxy() = false
        override fun connect() {}
    }

    /** Until no download-cancel thread is running a task (idle in the pool, or ended after its uncaught exception was handled). */
    private fun cancelThreadsIdle() {
        val until = System.nanoTime() + TimeUnit.SECONDS.toNanos(5)
        while (System.nanoTime() < until) {
            val busy = Thread.getAllStackTraces().keys.any {
                it.name == "download-cancel" && it.state != Thread.State.WAITING && it.state != Thread.State.TIMED_WAITING
            }
            if (!busy) return
            Thread.sleep(10)
        }
    }

    @Test fun aStreamThatThrowsIllegalStateOnCloseDoesNotEscapeTheCancelThread() {
        val token = Downloader.Cancellation()
        val stream = Unbalanced()
        token.attach(stream)
        token.cancel()
        assertTrue(stream.closed.await(5, TimeUnit.SECONDS))
        cancelThreadsIdle()
        assertEquals(emptyList<Throwable>(), escaped.toList())
    }

    @Test fun withAConnectionAttachedTheStreamIsLeftToItsReaderAndADisconnectThatThrowsStaysOnTheCancelThread() {
        val token = Downloader.Cancellation()
        val connection = Connection()
        val stream = Unbalanced()
        token.attach(connection)
        token.attach(stream)
        token.cancel()
        assertTrue(connection.gone.await(5, TimeUnit.SECONDS))
        cancelThreadsIdle()
        assertEquals(0, stream.closes.get())
        assertEquals(emptyList<Throwable>(), escaped.toList())
    }

    private val previousHandler = Thread.getDefaultUncaughtExceptionHandler()
    private val uncaught = CopyOnWriteArrayList<Throwable>()

    @After fun restoreUpstreamHandler() {
        Thread.setDefaultUncaughtExceptionHandler(previousHandler)
    }

    private val cancelExecutor: ExecutorService
        get() = Downloader::class.java.getDeclaredField("CANCEL_EXECUTOR")
            .apply { isAccessible = true }
            .get(null) as ExecutorService

    private fun cancelWhileClosingThrows(failure: RuntimeException): Thread {
        Thread.setDefaultUncaughtExceptionHandler { _, error -> uncaught += error }
        val closed = CountDownLatch(1)
        var closer: Thread? = null
        val stream = object : InputStream() {
            override fun read(): Int = -1
            override fun close() {
                closer = Thread.currentThread()
                closed.countDown()
                throw failure
            }
        }
        val cancellation = Downloader.Cancellation()
        Downloader.Cancellation::class.java.getDeclaredMethod("attach", InputStream::class.java)
            .apply { isAccessible = true }
            .invoke(cancellation, stream)

        cancellation.cancel()

        assertTrue(closed.await(5, TimeUnit.SECONDS))
        return closer!!
    }

    private fun survivesItsTask(closer: Thread): Boolean {
        val pool = cancelExecutor as ThreadPoolExecutor
        val deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(5)
        while (System.nanoTime() < deadline) {
            if (!closer.isAlive) return false
            if (pool.activeCount == 0 && closer.state == Thread.State.TIMED_WAITING) return true
            Thread.sleep(5)
        }
        error("the cancel thread neither ended nor went back to waiting for work")
    }

    @Test fun unbalancedTimeoutOnCancelDoesNotCrash() {
        val closer = cancelWhileClosingThrows(IllegalStateException("Unbalanced enter/exit"))

        assertTrue(survivesItsTask(closer))
        assertEquals(emptyList<Throwable>(), uncaught.toList())
    }

    // Upstream let other RuntimeExceptions escape (and end the app); MaliBridge keeps every one on the cancel thread (a player log).
    @Test fun otherCloseFailuresStayOnTheCancelThreadToo() {
        val closer = cancelWhileClosingThrows(UnsupportedOperationException("close"))

        assertTrue(survivesItsTask(closer))
        assertEquals(emptyList<Throwable>(), uncaught.toList())
    }
}
