package com.droiddeck.launcher.stores.download

import android.app.NotificationManager
import android.content.Intent
import android.os.Looper
import com.droiddeck.launcher.stores.Store
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.Robolectric
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.Shadows.shadowOf
import org.robolectric.annotation.Config

/**
 * Player (Xiaomi 15T, TRIAGE-20261110-15T 7(i)): "Borderlands 2 · Installing 100%" stayed an hour after the Epic install
 * finished (stores log: 'installed "Borderlands 2"' 23:38:56, nothing after), and Cancel then brought up a "Preparing…"
 * notification. The service decided to stop from StoresState.latestDownloads, which the main thread updates later than
 * the download thread finishes (DownloadQueue.publishLocked posts it), so finish() saw the row still RUNNING, refreshed
 * instead of stopping, and nothing stopped it afterwards; Cancel's 10 s timer then re-posted the notification after the
 * service had stopped.
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class StoreDownloadServiceStopTest {
    private val app get() = RuntimeEnvironment.getApplication()
    private val nm get() = shadowOf(app.getSystemService(NotificationManager::class.java))
    /** The service's own notification id (StoreDownloadService.ID). */
    private fun ours() = nm.getNotification(9102)

    @After fun cleanRows() { DownloadQueue.dismissFinished(); shadowOf(Looper.getMainLooper()).idle() }

    private fun awaitWorkerDone(key: String) {
        val until = System.nanoTime() + TimeUnit.SECONDS.toNanos(10)
        while (System.nanoTime() < until) {
            val alive = Thread.getAllStackTraces().keys.any { it.name == "store-dl-$key" && it.isAlive }
            if (!alive && DownloadQueue.entry(key)?.isActive == false) return
            Thread.sleep(10)
        }
        fail("download thread still running: ${DownloadQueue.entry(key)}")
    }

    /** Enqueues a job that holds in its INSTALL stage until [release] and then reports the install path. */
    private fun enqueueHeld(id: String, release: CountDownLatch, inInstall: CountDownLatch): DownloadEntry {
        val entry = DownloadEntry(Store.EPIC, id, "Held $id", bytesTotal = 1000)
        DownloadQueue.enqueue(app, entry) {
            object : DownloadQueue.DownloadJob {
                override fun run(handle: DownloadQueue.JobHandle): String? {
                    handle.stage(DownloadStage.INSTALL)
                    handle.stageProgress(10, 10)
                    inInstall.countDown()
                    check(release.await(10, TimeUnit.SECONDS))
                    return app.filesDir.path + "/games/$id"
                }
                override fun cancel(deleteFiles: Boolean) {}
            }
        }
        return entry
    }

    @Test fun aFinishedInstallRemovesTheNotificationAndStopsTheService() {
        val release = CountDownLatch(1)
        val inInstall = CountDownLatch(1)
        val controller = Robolectric.buildService(StoreDownloadService::class.java).create()
        val entry = enqueueHeld("stuck-100", release, inInstall)
        assertTrue(inInstall.await(10, TimeUnit.SECONDS))
        shadowOf(Looper.getMainLooper()).idle()
        controller.startCommand(0, 1)
        val service = controller.get()
        assertTrue("the progress notification is up while installing", ours() != null)
        assertFalse(shadowOf(service).isStoppedBySelf)

        // The install ends on the download thread while the main thread has not yet taken the final list in.
        release.countDown()
        awaitWorkerDone(entry.key)
        assertEquals(DownloadState.INSTALLED, DownloadQueue.entry(entry.key)?.state)
        shadowOf(Looper.getMainLooper()).idle()
        shadowOf(Looper.getMainLooper()).idleFor(5, TimeUnit.SECONDS)

        assertTrue("the service stops once nothing runs", shadowOf(service).isStoppedBySelf)
        assertEquals("no 'Installing 100%' left behind", null, ours())
    }

    @Test fun cancelOnAFinishedDownloadChangesNothingAndLeavesNoNotification() {
        val release = CountDownLatch(1)
        val inInstall = CountDownLatch(1)
        val entry = enqueueHeld("cancel-after", release, inInstall)
        assertTrue(inInstall.await(10, TimeUnit.SECONDS))
        release.countDown()
        awaitWorkerDone(entry.key)
        shadowOf(Looper.getMainLooper()).idle()

        // A Cancel press on the old notification after the install finished (the player's second notification).
        val controller = Robolectric.buildService(StoreDownloadService::class.java).create()
        val cancel = Intent(app, StoreDownloadService::class.java).setAction("droiddeck.stores.CANCEL").putExtra("key", entry.key)
        controller.withIntent(cancel).startCommand(0, 1)
        shadowOf(Looper.getMainLooper()).idle()
        // the confirm window is timed on the wall clock (System.currentTimeMillis), which the paused looper does not move
        Thread.sleep(10_300)
        shadowOf(Looper.getMainLooper()).idleFor(15, TimeUnit.SECONDS)

        assertTrue(shadowOf(controller.get()).isStoppedBySelf)
        assertEquals("nothing is cancelled or deleted", DownloadState.INSTALLED, DownloadQueue.entry(entry.key)?.state)
        assertEquals("no 'Preparing…' left behind after the confirm window", null, ours())
    }

    @Test fun aRefreshAfterTheServiceStoppedPostsNothing() {
        val controller = Robolectric.buildService(StoreDownloadService::class.java).create()
        controller.startCommand(0, 1)
        shadowOf(Looper.getMainLooper()).idle()
        assertTrue("nothing to do: stopped at once", shadowOf(controller.get()).isStoppedBySelf)
        StoreDownloadService.tick()
        StoreDownloadService.sync(app)
        shadowOf(Looper.getMainLooper()).idle()
        assertEquals(null, ours())
    }
}
