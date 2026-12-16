package com.droiddeck.launcher.files

import com.droiddeck.launcher.session.SessionPrefs
import com.droiddeck.launcher.storage.SteamStorage
import com.droiddeck.launcher.storage.StorageScan
import java.io.File
import java.nio.file.Files
import java.nio.file.LinkOption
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
 * Folders whose names are not text, as found in the guest's Steam root on a Galaxy Tab S10+ (bytes 9d 85 1d 07, not UTF-8;
 * and w l 0x17 3 v, UTF-8 with a control character). java.io.File.list() made the first one with NewStringUTF: a
 * debuggable build aborted (CheckJNI) when the Storage page opened, a player build gets a name that names no file.
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class GuestFilesTest {
    @get:Rule val tmp = TemporaryFolder()

    private val bad = "9d851d07"
    private val ctrl = "776c173376"
    private val ctrlName = "wl\u00173v"
    private val big = 1_000_000

    /** Makes [parent]/<hex bytes>/<file> with [size] bytes in it (the host filesystem takes any byte but / and NUL). */
    private fun byteNamed(parent: File, hex: String, file: String? = null, size: Int = 0) {
        val script = "import os,sys\n" +
            "d=os.path.join(os.fsencode(sys.argv[1]),bytes.fromhex(sys.argv[2]))\n" +
            "os.mkdir(d)\n" +
            "if sys.argv[3]: open(os.path.join(d,os.fsencode(sys.argv[3])),'wb').write(b'x'*int(sys.argv[4]))\n"
        val p = ProcessBuilder("python3", "-c", script, parent.path, hex, file ?: "", size.toString()).redirectErrorStream(true).start()
        val out = p.inputStream.readBytes().decodeToString()
        assertEquals("fixture: $out", 0, p.waitFor())
    }

    /** a.bin (4096 B), <bad>/inside.bin (1 MB), <ctrl>/y.bin (5000 B). */
    private fun tree(name: String = "tree"): File {
        val dir = tmp.newFolder(name)
        File(dir, "a.bin").writeBytes(ByteArray(4096))
        byteNamed(dir, bad, "inside.bin", big)
        byteNamed(dir, ctrl, "y.bin", 5000)
        return dir
    }

    @Test fun theScanCountsEveryByteOfAFolderWithNamesThatAreNotText() {
        val dir = tree()
        val bytes = StorageScan.measure(dir)
        assertTrue("measured $bytes, the 1 MB under the byte-named folder is missing", bytes >= big + 4096 + 5000)
    }

    @Test fun theListingNamesWhatAFileCanNameAndKeepsTheRestAsBytes() {
        val dir = tree()
        val listing = GuestFiles.list(dir)!!
        assertEquals(setOf("a.bin", ctrlName), listing.files.map { it.name }.toSet())
        assertEquals(1, listing.unnamed.size)
        assertTrue(Files.isDirectory(listing.unnamed.single(), LinkOption.NOFOLLOW_LINKS))
    }

    @Test fun deletingAFolderRemovesByteNamedEntriesToo() {
        val dir = tree()
        assertTrue(FileOps.delete(dir))
        assertFalse(dir.exists())
    }

    @Test fun totalSizeCountsByteNamedEntries() {
        assertEquals(4096L + big + 5000, FileOps.totalSize(tree()))
    }

    @Test fun copyCarriesByteNamedEntries() {
        val src = tree()
        val dst = File(tmp.root, "copy")
        assertTrue(FileOps.copyWithProgress(src, dst, null))
        assertEquals(4096L + big + 5000, FileOps.totalSize(dst))
    }

    @Test fun aWalkSeesTextNamesAndReportsTheOthers() {
        val dir = tree()
        val unnamed = ArrayList<java.nio.file.Path>()
        val files = GuestFiles.walk(dir, onUnnamed = { unnamed.add(it) }).filter { it.isFile }.map { it.name }.toSet()
        assertEquals(setOf("a.bin", "y.bin"), files)
        assertEquals(1, unnamed.size)
    }

    /** A prefix that holds anything the walk cannot name is not a stub, so it is never removed as a "safe" leftover. */
    @Test fun aPrefixWithAByteNamedFolderIsNotAStub() {
        val prefix = tmp.newFolder("compat-10")
        File(prefix, "steam_autocloud.vdf").writeText("x")
        byteNamed(prefix, bad, "save.dat", 10)
        assertFalse(SteamStorage.isStubPrefix(prefix))
    }

    @Test fun theStoragePageCountsUnreadableNamesInTheSteamRoot() {
        val app = RuntimeEnvironment.getApplication()
        SessionPrefs.setGameStorage(app, SessionPrefs.GAME_STORAGE_OFF, "")
        val steam = SessionPrefs.steamRoot(app, "arm64").apply { mkdirs() }
        File(steam, "steamapps").mkdirs()
        byteNamed(steam, bad)
        byteNamed(steam, ctrl)
        val report = StorageScan.scan(app)
        assertEquals(1, report.unreadableNames)
    }
}
