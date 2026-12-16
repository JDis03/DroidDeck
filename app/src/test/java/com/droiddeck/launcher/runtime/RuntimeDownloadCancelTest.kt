package com.droiddeck.launcher.runtime

import android.app.Application
import android.content.Context
import android.content.ContextWrapper
import com.droiddeck.launcher.BuildConfig
import com.droiddeck.launcher.core.AddonPack
import java.io.File
import java.net.ServerSocket
import java.net.Socket
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong
import java.util.function.BooleanSupplier
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

/**
 * A Galaxy A17 (11-08): Cancel on the "Starting the desktop" screen during the first runtime download did not stop it; the
 * runtime kept downloading (291 MB) and installed in the background. The runtime job is shared (the session's thread, the
 * notification service, the Setup tab), so a cancel stops it only when every caller that wants it has cancelled.
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], application = Application::class)
class RuntimeDownloadCancelTest {
    @get:Rule val tmp = TemporaryFolder()
    private val servers = CopyOnWriteArrayList<Body>()
    private val workers = CopyOnWriteArrayList<Thread>()

    @After fun cleanUp() {
        servers.forEach { it.close() }
        // The runtime job is process-wide: the next test may only start once this one's job has ended.
        workers.forEach { it.join(60_000) }
    }

    /** Serves [total] bytes with a strong ETag, [chunk] bytes every [paceMs] ms; with [stallAfter] it goes silent after that many. */
    private inner class Body(val total: Long, val chunk: Int = 1 shl 16, val paceMs: Long = 5, val stallAfter: Long = Long.MAX_VALUE) {
        val server = ServerSocket(0)
        val sent = AtomicLong()
        val sockets = CopyOnWriteArrayList<Socket>()
        val closed = AtomicBoolean()
        val url = "http://127.0.0.1:${server.localPort}/runtime.tar.zst"

        init {
            servers += this
            Thread {
                runCatching {
                    while (!closed.get()) {
                        val socket = server.accept()
                        sockets += socket
                        Thread { runCatching { serve(socket) } }.apply { isDaemon = true; start() }
                    }
                }
            }.apply { isDaemon = true; start() }
        }

        private fun serve(socket: Socket) = socket.use {
            val input = socket.getInputStream().bufferedReader(Charsets.ISO_8859_1)
            while (true) {
                val line = input.readLine() ?: return
                if (line.isEmpty()) break
            }
            val out = socket.getOutputStream()
            out.write("HTTP/1.1 200 OK\r\nContent-Length: $total\r\nETag: \"synthetic-1\"\r\nConnection: close\r\n\r\n".toByteArray())
            val block = ByteArray(chunk) { (it * 31).toByte() }
            var written = 0L
            while (written < total && !closed.get()) {
                if (written >= stallAfter) { Thread.sleep(50); continue }
                val n = minOf(chunk.toLong(), total - written).toInt()
                out.write(block, 0, n)
                out.flush()
                written += n
                sent.addAndGet(n.toLong())
                Thread.sleep(paceMs)
            }
        }

        fun awaitSent(bytes: Long) {
            val until = System.nanoTime() + TimeUnit.SECONDS.toNanos(20)
            while (sent.get() < bytes && System.nanoTime() < until) Thread.sleep(10)
            assertTrue("the server sent only ${sent.get()} bytes", sent.get() >= bytes)
        }

        fun close() {
            closed.set(true)
            runCatching { server.close() }
            sockets.forEach { runCatching { it.close() } }
        }
    }

    private fun context(): Context {
        val files = tmp.newFolder("files")
        val cache = tmp.newFolder("cache")
        val context = object : ContextWrapper(RuntimeEnvironment.getApplication()) {
            override fun getFilesDir(): File = files
            override fun getCacheDir(): File = cache
            override fun getApplicationContext(): Context = this
        }
        for ((pack, pin, required) in listOf(
            Triple(AddonPack.PROOT, BuildConfig.PACK_PROOT_SHA256, listOf("libproot.so", "libproot-loader.so")),
            Triple(AddonPack.DIRECTAUDIO, BuildConfig.PACK_DIRECTAUDIO_SHA256,
                listOf("linux-wine11/version.txt", "linux-wine11-systhread/version.txt")),
        )) {
            val version = pin.ifEmpty { "0".repeat(64) }
            val directory = File(files, "addons/${pack.name}/$version")
            for (name in required + AddonPack.COMPLETE) File(directory, name).apply { checkNotNull(parentFile).mkdirs(); writeText(version) }
        }
        return context
    }

    private class Run(val thread: Thread, val result: AtomicBoolean, val joined: CountDownLatch)

    private fun run(name: String, work: (LinuxRuntimeInstaller.ProgressListener) -> Boolean): Run {
        val result = AtomicBoolean()
        val joined = CountDownLatch(1)
        val listener = LinuxRuntimeInstaller.ProgressListener { _, _ -> joined.countDown() }
        val thread = Thread({ result.set(work(listener)) }, name).apply { isDaemon = true; start() }
        workers += thread
        return Run(thread, result, joined)
    }

    private fun release(body: Body) = LinuxRuntimeInstaller.Release("synthetic", body.url, "ab".repeat(32), body.total)

    @Test fun aCancelDuringTheRuntimeDownloadStopsItAndKeepsThePartialForResume() {
        val context = context()
        val body = Body(total = 64L shl 20)
        val release = release(body)
        val cancel = AtomicBoolean()
        // The notification service may win the race and own the job; it only mirrors it.
        val follower = run("service") { LinuxRuntimeInstaller.follow(context, release, it) }
        body.awaitSent(1L shl 20)
        val session = run("session") { LinuxRuntimeInstaller.install(context, release, it, BooleanSupplier { cancel.get() }) }
        assertTrue(session.joined.await(5, TimeUnit.SECONDS))
        body.awaitSent(2L shl 20)
        cancel.set(true)
        session.thread.join(3_000)
        assertFalse("the runtime download kept going after Cancel (${body.sent.get()} of ${body.total} bytes sent)", session.thread.isAlive)
        follower.thread.join(3_000)
        assertFalse(follower.thread.isAlive)
        assertFalse(session.result.get())
        assertTrue("the whole body was sent", body.sent.get() < body.total)
        val archive = File(context.cacheDir, LinuxRuntimeInstaller.archiveName(release))
        assertTrue("the partial archive was not kept for the next start", archive.isFile && archive.length() > 0)
        assertTrue("the resume marker was not kept", File(archive.path + ".resume.properties").isFile)
    }

    /*
     * On Android, cancelIfUnwanted's disconnect() aborts the blocked read at once (okhttp closes the socket). The JVM's
     * HttpURLConnection leaves a blocked read alone, so here the read ends at the 15 s stall timeout; what this test holds on
     * the host is that the cancel then ends the install instead of retrying the source (red: a second request after a backoff).
     */
    @Test fun aCancelDuringAStalledRuntimeDownloadEndsItWithoutAnotherTry() {
        val context = context()
        val body = Body(total = 64L shl 20, stallAfter = 256L shl 10)
        val release = release(body)
        val cancel = AtomicBoolean()
        val session = run("session") { LinuxRuntimeInstaller.install(context, release, it, BooleanSupplier { cancel.get() }) }
        body.awaitSent(256L shl 10)
        Thread.sleep(300)
        cancel.set(true)
        LinuxRuntimeInstaller.cancelIfUnwanted()
        session.thread.join(20_000)
        assertFalse("a stalled runtime download was not ended by Cancel", session.thread.isAlive)
        assertFalse(session.result.get())
        assertEquals("the cancelled download was tried again", 1, body.sockets.size)
    }

    @Test fun aCancelBySomeCallersDoesNotStopAnInstallAnotherCallerStillWants() {
        val context = context()
        val body = Body(total = 8L shl 20, paceMs = 10)
        val release = release(body)
        val setup = run("setup") { LinuxRuntimeInstaller.install(context, release, it) }
        body.awaitSent(1L shl 20)
        val session = run("session") { LinuxRuntimeInstaller.install(context, release, it, BooleanSupplier { true }) }
        assertTrue(session.joined.await(5, TimeUnit.SECONDS))
        LinuxRuntimeInstaller.cancelIfUnwanted()
        setup.thread.join(30_000)
        session.thread.join(5_000)
        assertFalse(setup.thread.isAlive)
        assertEquals("the download wanted by the Setup tab was stopped", body.total, body.sent.get())
    }
}
