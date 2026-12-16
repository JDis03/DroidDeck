package com.droiddeck.launcher.core

import com.droiddeck.launcher.session.SessionEvents
import java.io.File
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class LogDurabilityTest {
    @get:Rule val tmp = TemporaryFolder()
    private val synced = java.util.concurrent.CopyOnWriteArrayList<String>()
    private val realSyncer = LogDurability.syncer

    @After fun reset() { LogDurability.onSync = null; LogDurability.syncer = realSyncer }

    @Test fun anEventIsSyncedToStorageWithTheSessionLog() {
        val dir = tmp.newFolder("2026-11-07-01-steam")
        File(dir, "session.log").writeText("step\n")
        LogDurability.onSync = { synced.add(it.name) }
        SessionEvents.record("steam.starting", emptyMap(), dir)
        LogDurability.awaitIdle()
        assertTrue(synced.toString(), synced.contains("events.jsonl"))
        assertTrue(synced.toString(), synced.contains("session.log"))
        assertTrue(File(dir, "events.jsonl").readText().contains("steam.starting"))
    }

    @Test fun aClockTickIsWrittenAndSynced() {
        val f = tmp.newFile("vkbridge-clocks.log")
        LogDurability.onSync = { synced.add(it.name) }
        LogDurability.appendAndSync(f, "12:00:00 p0 1800/2000\n")
        LogDurability.appendAndSync(f, "12:00:02 p0 1800/2000\n")
        assertEquals(listOf("vkbridge-clocks.log", "vkbridge-clocks.log"), synced)
        assertEquals(2, f.readLines().size)
    }

    @Test fun aMissingFileIsNotAnError() {
        LogDurability.syncAsync(File(tmp.root, "nothing-here"))
        LogDurability.awaitIdle()
    }

    @Test fun recordDoesNotWaitForASlowSync() {
        val dir = tmp.newFolder("2026-11-07-02-steam")
        val gate = java.util.concurrent.CountDownLatch(1)
        LogDurability.syncer = { gate.await(10, java.util.concurrent.TimeUnit.SECONDS) }
        try {
            val t0 = System.nanoTime()
            repeat(20) { SessionEvents.record("steam.starting", emptyMap(), dir) }
            val ms = (System.nanoTime() - t0) / 1_000_000
            assertTrue("record() took $ms ms with a blocked sync", ms < 2000)
            assertEquals(20, File(dir, "events.jsonl").readLines().size)
        } finally {
            gate.countDown()
            LogDurability.awaitIdle()
            LogDurability.syncer = realSyncer
        }
    }

    @Test fun aSyncAlreadyWaitingForTheSameFileIsNotQueuedAgain() {
        val f = tmp.newFile("events.jsonl")
        val gate = java.util.concurrent.CountDownLatch(1)
        val count = java.util.concurrent.atomic.AtomicInteger()
        LogDurability.syncer = { gate.await(10, java.util.concurrent.TimeUnit.SECONDS); count.incrementAndGet() }
        try {
            repeat(50) { LogDurability.syncAsync(f) }
        } finally {
            gate.countDown()
            LogDurability.awaitIdle()
            LogDurability.syncer = realSyncer
        }
        assertTrue("ran ${count.get()} syncs", count.get() in 1..2)
    }

    @Test fun onlyEarlyEventsAndStepEventsAreSynced() {
        val late = LogDurability.EARLY_MS + 1
        assertTrue(LogDurability.shouldSyncEvent("focus.changed", 5_000))
        assertTrue(LogDurability.shouldSyncEvent("keyboard.changed", LogDurability.EARLY_MS - 1))
        assertFalse(LogDurability.shouldSyncEvent("focus.changed", late))
        assertFalse(LogDurability.shouldSyncEvent("keyboard.requested", late))
        assertFalse(LogDurability.shouldSyncEvent("ime.changed", late))
        assertFalse(LogDurability.shouldSyncEvent("achievement.unlocked", late))
        for (e in listOf("runtime.ready", "proton.ready", "compositor.started", "guest.exited", "steam.starting",
            "session.failed", "steamvr.device_lost", "frame.first")) assertTrue(e, LogDurability.shouldSyncEvent(e, late))
    }

    @Test fun theClocksLogIsSyncedEveryTickEarlyThenEveryTenSeconds() {
        assertTrue(LogDurability.clockSyncDue(2_000, 2_000))
        assertTrue(LogDurability.clockSyncDue(LogDurability.EARLY_MS - 1, 0))
        assertFalse(LogDurability.clockSyncDue(LogDurability.EARLY_MS + 1, 2_000))
        assertFalse(LogDurability.clockSyncDue(300_000, 9_999))
        assertTrue(LogDurability.clockSyncDue(300_000, 10_000))
    }
}
