package com.droiddeck.launcher.runtime

import android.content.Context
import android.os.Environment
import android.os.SystemClock
import android.util.Log
import com.droiddeck.launcher.core.Downloader
import com.droiddeck.launcher.core.Hashes
import com.droiddeck.launcher.core.WowOnly
import com.droiddeck.launcher.frontend.AutoComponents
import com.droiddeck.launcher.session.OfflineMode
import com.droiddeck.launcher.session.SessionState
import org.apache.commons.compress.archivers.zip.ZipFile
import org.json.JSONObject
import java.io.File
import java.io.IOException
import java.time.Instant
import java.time.LocalDateTime
import java.time.ZoneOffset
import java.time.format.DateTimeFormatter
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Nexus: keeps the ForeverTouch addon at the newest release of [REPO]. It only replaces a ForeverTouch folder that is already in
 * a WoW Forever client, never while a session runs, and touches no other addon.
 */
object ForeverTouchUpdater {
    private const val TAG = "ForeverTouch"
    const val REPO = "JDis03/ForeverTouch"
    const val ADDON = "ForeverTouch"
    internal const val ASSET = "$ADDON.zip"
    private const val DOWNLOADS = "https://github.com/$REPO/releases/download/"
    internal const val MAX_BYTES = 32L * 1024 * 1024
    private const val INTERVAL_MS = 15 * 60_000L
    private const val RETRY_MS = 2 * 60_000L
    /** Where the user's WoW Forever is when Battle.net does not know it (ForeverPlusBundle, and the addon's own deploy.sh). */
    private const val SHARED_WOW = "wow/World of Warcraft"

    internal class Release(val version: String, val url: String, val sha256: String, val publishedAt: Long)

    private val busy = AtomicBoolean(false)
    @Volatile private var nextCheckAt = 0L

    /** Called whenever Nexus comes to the front. [onUpdated] runs on the worker thread with the installed version. */
    fun checkOnOpen(context: Context, onUpdated: (String) -> Unit) {
        if (!WowOnly.on || SessionState.running || SystemClock.elapsedRealtime() < nextCheckAt) return
        if (!busy.compareAndSet(false, true)) return
        val app = context.applicationContext
        Thread({
            try {
                check(app)?.let(onUpdated)
            } catch (e: Exception) {
                Log.w(TAG, "update: ${e.message}")
                nextCheckAt = SystemClock.elapsedRealtime() + RETRY_MS
            } finally {
                busy.set(false)
            }
        }, "forevertouch-update").start()
    }

    private fun check(context: Context): String? {
        val targets = targets(context)
        targets.forEach { WowAddons.recover(it, ADDON) }
        val present = targets.filter { WowAddons.folder(it.addOns, ADDON) != null }
        if (present.isEmpty() || OfflineMode.enabled(context) || !AutoComponents.isOnline(context)) return null
        val body = Downloader.downloadString("https://api.github.com/repos/$REPO/releases/latest")
        nextCheckAt = SystemClock.elapsedRealtime() + if (body == null) RETRY_MS else INTERVAL_MS
        val release = body?.let(::parse) ?: return null
        val due = present.filter { due(WowAddons.tocVersion(it, ADDON), release) }
        if (due.isEmpty()) return null
        val zip = File(File(context.cacheDir, "wowaddons").apply { mkdirs() }, "download-forevertouch.zip")
        try {
            if (!Downloader.downloadFile(release.url, zip, false, release.sha256) {}) throw IOException("${release.version} could not be downloaded")
            val done = due.count { install(zip, release, it) }
            if (done < due.size) nextCheckAt = 0L
            Log.i(TAG, "${release.version} installed in $done of ${due.size} folders")
            return release.version.takeIf { done > 0 }
        } finally {
            zip.delete()
        }
    }

    private fun targets(context: Context): List<WowAddons.Target> {
        val title = BattleNet.title("wow_forever") ?: return emptyList()
        val folders = runCatching { BattleNet.games(context) }.getOrDefault(emptyList()).filter { it.code == title.code }.map { it.folder } +
            File(Environment.getExternalStorageDirectory(), SHARED_WOW)
        return folders.flatMap { WowAddons.targets(title, it) }.distinctBy { it.addOns.canonicalPath }
    }

    /** The release in GitHub's answer, or null when it is not one Nexus can check: another file, no SHA-256 or an odd version. */
    internal fun parse(json: String): Release? {
        val o = runCatching { JSONObject(json) }.getOrNull() ?: return null
        if (o.optBoolean("draft") || o.optBoolean("prerelease")) return null
        val version = o.optString("tag_name").removePrefix("v").takeIf { VERSION.matches(it) } ?: return null
        val published = runCatching { Instant.parse(o.optString("published_at")).toEpochMilli() }.getOrNull() ?: return null
        val assets = o.optJSONArray("assets") ?: return null
        val asset = (0 until assets.length()).mapNotNull { assets.optJSONObject(it) }.singleOrNull { it.optString("name") == ASSET } ?: return null
        val url = asset.optString("browser_download_url").takeIf { it.startsWith(DOWNLOADS) } ?: return null
        val sha256 = Hashes.githubSha256(asset.optString("digest")) ?: return null
        if (asset.optLong("size") !in 1..MAX_BYTES) return null
        return Release(version, url, sha256, published)
    }

    private val VERSION = Regex("""\d+\.\d+\.\d+""")
    private val TEST_COPY = Regex("""(\d+\.\d+\.\d+)-dev\.(\d{12})""")
    private val STAMP = DateTimeFormatter.ofPattern("yyyyMMddHHmm")

    /** A test copy (deploy.sh: "0.2.0-dev.<UTC time>") gives way only to a release published after it that is not an older version. */
    internal fun due(installed: String?, release: Release): Boolean {
        val have = installed?.trim() ?: return false
        val test = TEST_COPY.matchEntire(have) ?: return WowAddonCatalog.newer(have, release.version) == true
        val (base, stamp) = test.destructured
        val made = runCatching { LocalDateTime.parse(stamp, STAMP).toInstant(ZoneOffset.UTC).toEpochMilli() }.getOrNull() ?: return false
        return release.publishedAt > made && WowAddonCatalog.newer(release.version, base) == false
    }

    internal fun install(zip: File, release: Release, target: WowAddons.Target): Boolean {
        if (!holdsOnly(zip, release.version)) throw IOException("$ASSET is not $ADDON ${release.version} alone")
        return WowAddons.import(zip, target, onlyIdle = true) == listOf(ADDON)
    }

    /** Whether [zip] has this addon alone and at [version]: another version would be installed again on every check. */
    internal fun holdsOnly(zip: File, version: String): Boolean = ZipFile.builder().setFile(zip).get().use { archive ->
        val files = archive.entries.toList().filter { !it.isDirectory }
        if (WowAddons.addons(files.map { it.name }).map { it.name to it.root } != listOf(ADDON to "$ADDON/")) return false
        val toc = files.firstOrNull { it.name == "$ADDON/$ADDON.toc" } ?: return false
        archive.getInputStream(toc).bufferedReader().useLines { WowAddons.tocFields(it) }["Version"] == version
    }
}
