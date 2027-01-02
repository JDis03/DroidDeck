package com.droiddeck.launcher.core

import com.droiddeck.launcher.session.ProtonExtras
import java.io.File
import java.net.InetAddress
import java.net.ServerSocket
import java.nio.file.Files
import java.util.concurrent.CopyOnWriteArrayList
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

/** DroidDeck's files on GitLab when its GitHub does not answer (from DroidDeck 0.9.1's DownloadBackupTest, plus the requests). */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class DownloadBackupTest {
    private val files = "https://gitlab.com/api/v4/projects/droiddeck%2FDroidDeck-Components/packages/generic/release-files"
    private val lists = "https://gitlab.com/droiddeck/DroidDeck-Components/-/raw/main"
    private val releases = "https://gitlab.com/droiddeck/DroidDeck-CI/-/raw/main/releases/DroidDeck-Proton"
    private val asset = "https://github.com/Droid-Deck/DroidDeck-Components/releases/download/a/b"

    private val body = "the file"
    private val asked = CopyOnWriteArrayList<String>()
    private val answers = HashMap<String, String?>()
    private lateinit var server: ServerSocket
    private lateinit var dir: File

    /** Every request goes to a local server, which answers with [answers] by host (null: 404) and notes the address asked for. */
    @Before fun setUp() {
        dir = Files.createTempDirectory("download-backup").toFile()
        server = ServerSocket(0, 50, InetAddress.getByName("127.0.0.1"))
        Thread {
            runCatching {
                while (true) server.accept().use { socket ->
                    val input = socket.getInputStream().bufferedReader()
                    val host = input.readLine().split(" ")[1].removePrefix("/")
                    while (!input.readLine().isNullOrEmpty()) Unit
                    val text = answers[host]
                    val head = if (text == null) "HTTP/1.1 404 Not Found\r\nContent-Length: 0" else "HTTP/1.1 200 OK\r\nContent-Length: ${text.length}"
                    socket.getOutputStream().write("$head\r\nConnection: close\r\n\r\n${text.orEmpty()}".toByteArray())
                }
            }
        }.apply { isDaemon = true; start() }
        Downloader.testRedirect = java.util.function.UnaryOperator { url ->
            // a download another test of this JVM left running may still ask for its own file
            if (url.endsWith("/a/b")) asked += url
            "http://127.0.0.1:${server.localPort}/" + java.net.URI(url).host
        }
        Downloader.policy = Downloader.SINGLE_TRY
    }

    @After fun tearDown() {
        Downloader.testRedirect = null
        Downloader.policy = Downloader.DEFAULT_POLICY
        server.close()
        dir.deleteRecursively()
    }

    @Test fun aProjectFileHasTheSameTagAndNameInTheBackup() {
        assertEquals("$files/fex-2612-r34/fex.tzst",
            DownloadSource.backup("https://github.com/Droid-Deck/DroidDeck-Components/releases/download/fex-2612-r34/fex.tzst"))
        assertEquals("$lists/components.json",
            DownloadSource.backup("https://raw.githubusercontent.com/Droid-Deck/DroidDeck-Components/main/components.json"))
    }

    @Test fun aReleaseLookupIsAFileInTheBackup() {
        val api = "https://api.github.com/repos/Droid-Deck/DroidDeck-Proton/releases"
        assertEquals("$releases/tags/DroidDeck-Proton-11-19.12.json", DownloadSource.backup("$api/tags/DroidDeck-Proton-11-19.12"))
        assertEquals("$releases/all.json", DownloadSource.backup("$api?per_page=15&page=1"))
        assertEquals("$releases/all.json", DownloadSource.backup("$api?per_page=100"))
        assertEquals("$releases/none.json", DownloadSource.backup("$api?per_page=15&page=2"))
    }

    @Test fun otherProjectsHaveNoBackup() {
        for (url in listOf(
            "https://github.com/GloriousEggroll/proton-ge-custom/releases/download/v1/a.tar.gz",
            "https://api.github.com/repos/CachyOS/proton-cachyos/releases",
            "https://api.github.com/repos/Droid-Deck/DroidDeck-Proton",
            "https://github.com/JDis03/ForeverTouch/releases/download/v1/ForeverTouch.zip",
            "https://github.com/Droid-Deck/DroidDeck/pull/1",
        )) assertNull(url, DownloadSource.backup(url))
    }

    @Test fun theBackupComesAfterTheProject() {
        val all = DownloadSource.candidates(asset)
        assertEquals(asset, all.first())
        assertEquals("$files/a/b", all.last())
        assertEquals(1, all.count(DownloadSource::isBackup))
        assertEquals(listOf(asset, "$files/a/b"), Downloader.sources(asset, null))
    }

    @Test fun aFileGitHubNoLongerHasComesFromTheBackupWithItsChecksumChecked() {
        answers["gitlab.com"] = body
        val good = File(dir, "good")
        assertTrue(Downloader.downloadFile(asset, good, true, sha256(body), null))
        assertEquals(body, good.readText())
        assertEquals(listOf(asset, "$files/a/b"), asked.toList())
        assertFalse(Downloader.downloadFile(asset, File(dir, "bad"), true, sha256("another file"), null))
        assertFalse(File(dir, "bad").exists())
    }

    @Test fun aReleaseLookupGitHubNoLongerAnswersComesFromTheBackup() {
        answers["gitlab.com"] = body
        val lookup = "https://api.github.com/repos/Droid-Deck/DroidDeck-Proton/releases/tags/x"
        assertEquals(body, Downloader.downloadString(lookup))
        assertEquals(body, Downloader.downloadDirect(asset))
    }

    @Test fun theBackupIsNotAskedWhileGitHubAnswers() {
        answers["github.com"] = body
        answers["gitlab.com"] = "the backup's"
        assertEquals(body, Downloader.downloadString(asset))
        assertEquals(listOf(asset), asked.toList())
    }

    @Test fun aFileNeitherHasFails() {
        assertNull(Downloader.downloadString(asset))
        assertFalse(Downloader.downloadFile(asset, File(dir, "none"), true, sha256(body), null))
    }

    @Test fun aReleaseIsOnlyWithdrawnWhileItsRepositoryAnswers() {
        val tool = ProtonExtras.tools.first { it.id == ProtonExtras.OWN }
        assertFalse(ProtonExtras.releaseGone(tool, "x") { true })
        assertTrue(ProtonExtras.releaseGone(tool, "x") { "/tags/" in it })
        assertFalse(ProtonExtras.releaseGone(tool, "x") { if ("/tags/" in it) true else null })
        assertFalse(ProtonExtras.releaseGone(tool, "x") { false })
    }

    private fun sha256(text: String) = java.security.MessageDigest.getInstance("SHA-256").digest(text.toByteArray())
        .joinToString("") { "%02x".format(it) }
}
