package com.droiddeck.launcher.storage

import com.droiddeck.launcher.runtime.LinuxRuntime
import com.droiddeck.launcher.session.SessionPrefs
import java.io.File
import java.nio.file.Files
import org.junit.Assert.assertEquals
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

/** The Storage page's "saves X now" under the prefix sharing switch: the sizes of manifest rows whose file is a link into the
 *  guest's store (droiddeck-pfxlinks.tsv beside each prefix), minus what the store itself takes. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class PrefixSharingSavedTest {
    @get:Rule val tmp = TemporaryFolder()
    private val shaA = "a".repeat(64)
    private val shaB = "b".repeat(64)

    private fun store(rootfs: File, home: String = "root") =
        File(rootfs, "$home/.local/share/droiddeck-pfxstore").apply { mkdirs() }

    private fun prefix(compatRoot: File, id: String, rows: List<Triple<String, String, Int>>, linkTo: String?): File {
        val compat = File(compatRoot, id)
        val lines = StringBuilder("# droiddeck-pfxlinks: path\tsha256\tsize\tkind\tmode\tmtime_ns\n")
        for ((rel, sha, size) in rows) {
            val file = File(compat, "pfx/$rel")
            file.parentFile!!.mkdirs()
            if (linkTo != null) Files.createSymbolicLink(file.toPath(), File("$linkTo/$sha").toPath())
            else file.writeBytes(ByteArray(size))
            lines.append("$rel\t$sha\t$size\tB\t644\t0\n")
        }
        File(compat, "droiddeck-pfxlinks.tsv").writeText(lines.toString())
        return compat
    }

    @Test fun linkedRowsMinusTheStore() {
        val rootfs = tmp.newFolder("rootfs")
        val s = store(rootfs)
        File(s, shaA).writeBytes(ByteArray(100_000))
        File(s, shaB).writeBytes(ByteArray(50_000))
        File(s, ".refs").mkdirs()
        val lib = tmp.newFolder("lib", "steamapps", "compatdata")
        val rows = listOf(Triple("drive_c/windows/system32/a.dll", shaA, 100_000), Triple("drive_c/windows/system32/b.dll", shaB, 50_000))
        prefix(lib, "1001", rows, "/root/.local/share/droiddeck-pfxstore")
        prefix(lib, "1002", rows, "/root/.local/share/droiddeck-pfxstore")
        prefix(lib, "1003", rows, null)  // made real again (reverted or before a launch): saves nothing
        assertEquals(150_000L, PrefixSharing.savedBytes(rootfs, listOf(lib)))
    }

    @Test fun nothingLinkedSavesNothing() {
        val rootfs = tmp.newFolder("rootfs")
        File(store(rootfs), shaA).writeBytes(ByteArray(100_000))  // a store only one prefix links to costs, never negative
        val lib = tmp.newFolder("lib", "steamapps", "compatdata")
        assertEquals(0L, PrefixSharing.savedBytes(rootfs, listOf(lib)))
        assertEquals(0L, PrefixSharing.savedBytes(tmp.newFolder("empty"), listOf(File(tmp.root, "missing"))))
    }

    @Test fun theX64ClientsStoreCountsToo() {
        val rootfs = tmp.newFolder("rootfs")
        File(store(rootfs, "root/.droiddeck-x64"), shaA).writeBytes(ByteArray(100_000))
        val lib = tmp.newFolder("lib", "steamapps", "compatdata")
        val rows = listOf(Triple("drive_c/windows/system32/a.dll", shaA, 100_000))
        for (id in listOf("1", "2", "3")) prefix(lib, id, rows, "/root/.droiddeck-x64/.local/share/droiddeck-pfxstore")
        assertEquals(200_000L, PrefixSharing.savedBytes(rootfs, listOf(lib)))
    }

    @Test fun theScanReportsIt() {
        val app = RuntimeEnvironment.getApplication()
        SessionPrefs.setGameStorage(app, SessionPrefs.GAME_STORAGE_OFF, "")
        val rootfs = LinuxRuntime.rootDir(app)
        File(store(rootfs), shaA).writeBytes(ByteArray(100_000))
        val arm = SessionPrefs.steamRoot(app, "arm64")
        File(arm, "steamapps/appmanifest_10.acf").apply { parentFile!!.mkdirs() }
            .writeText("\"appid\" \"10\"\n\"StateFlags\" \"4\"\n\"installdir\" \"Example\"\n")
        File(arm, "steamapps/appmanifest_20.acf").writeText("\"appid\" \"20\"\n\"StateFlags\" \"4\"\n\"installdir\" \"Other\"\n")
        val rows = listOf(Triple("drive_c/windows/system32/a.dll", shaA, 100_000))
        prefix(File(arm, "steamapps/compatdata"), "10", rows, "/root/.local/share/droiddeck-pfxstore")
        prefix(File(arm, "steamapps/compatdata"), "20", rows, "/root/.local/share/droiddeck-pfxstore")
        assertEquals(100_000L, StorageScan.scan(app).prefixSharingSaved)
    }
}
