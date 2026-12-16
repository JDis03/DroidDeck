package com.droiddeck.launcher.session

import android.content.Context
import androidx.test.core.app.ApplicationProvider
import java.io.File
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

/** ComponentUpdater.applyStored runs on the session start: it must never wait for ensure() (catalog and downloads), must not rewrite
 *  updates.json when nothing changed, must leave hand picks alone and must not throw on a damaged state. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class ApplyStoredBehaviourTest {
    private val context: Context = ApplicationProvider.getApplicationContext()
    private val updates get() = File(File(context.filesDir, "components").apply { mkdirs() }, "updates.json")

    private fun followerProton() {
        val dir = File(context.filesDir, "linuxfs/root/.local/share/Steam/compatibilitytools.d/DroidDeck-Proton-11-11.10")
        File(dir, "files/lib/wine/dxvk/aarch64-windows").mkdirs()
        File(dir, "files/lib/wine/vkd3d-proton/aarch64-windows").mkdirs()
        File(dir, "proton").writeText("#!/bin/sh\n")
        File(dir, "version").writeText("1 11-11.10\n")
    }

    private fun withinOneSecond(block: () -> Unit): Boolean {
        val done = CountDownLatch(1)
        val t = Thread { runCatching(block); done.countDown() }.also { it.isDaemon = true; it.start() }
        return done.await(1, TimeUnit.SECONDS).also { if (!it) t.interrupt() }
    }

    @Test fun aSessionStartDoesNotWaitForAnEnsureThatIsBusyOnTheNetwork() {
        followerProton()
        updates.writeText("""{"lines":{}}""")
        val held = CountDownLatch(1)
        val release = CountDownLatch(1)
        val holder = Thread { ComponentUpdater.underLockForTest { held.countDown(); release.await(10, TimeUnit.SECONDS) } }.also { it.start() }
        assertTrue(held.await(5, TimeUnit.SECONDS))
        val returned = withinOneSecond { ComponentUpdater.applyStored(context) }
        release.countDown()
        holder.join()
        assertTrue("applyStored waited for ensure()", returned)
    }

    @Test fun nothingDueWritesNothing() {
        followerProton()
        updates.writeText("""{"lines":{}}""")
        updates.setLastModified(1_000_000L)
        val before = updates.readBytes()
        assertEquals(emptyList<String>(), ComponentUpdater.applyStored(context))
        assertArrayEquals(before, updates.readBytes())
        assertEquals(1_000_000L, updates.lastModified())
    }

    @Test fun aHandPickedComponentIsNotTouchedOrSaved() {
        followerProton()
        for (comp in ComponentsManager.COMPONENTS) SessionPrefs.setComponentMode(context, comp, ComponentUpdates.MANUAL)
        updates.writeText("""{"lines":{"k":{"current":"x.wcp"}}}""")
        updates.setLastModified(1_000_000L)
        val before = updates.readBytes()
        assertEquals(emptyList<String>(), ComponentUpdater.applyStored(context))
        assertArrayEquals(before, updates.readBytes())
        assertEquals(1_000_000L, updates.lastModified())
        assertFalse(File(context.filesDir, "components/packages").listFiles().orEmpty().isNotEmpty())
    }

    @Test fun aDamagedStateOrStoredPackageDoesNotThrow() {
        followerProton()
        updates.writeText("{ not json")
        ComponentUpdater.applyStored(context)
        updates.writeText("""{"lines":{"dxvk|x":{"current":"DD-dxvk-arm64ec-9.wcp","owned":"oops"},"bad":5}}""")
        File(context.filesDir, "components/packages").apply { mkdirs() }.let { File(it, "DD-dxvk-arm64ec-9.wcp").writeBytes(byteArrayOf(1, 2, 3)) }
        ComponentUpdater.applyStored(context)
    }
}
