package com.droiddeck.launcher.ui

import android.content.Context
import android.os.Build
import android.provider.Settings
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import android.util.Log
import com.droiddeck.launcher.BuildConfig
import com.droiddeck.launcher.core.DeviceSupport
import com.droiddeck.launcher.gpu.VulkanInfo
import com.droiddeck.launcher.mblibrary.Filter
import com.droiddeck.launcher.mblibrary.LogProof
import com.droiddeck.launcher.mblibrary.MbLaunchIdentity
import com.droiddeck.launcher.mblibrary.MbLibrarySync
import com.droiddeck.launcher.mblibrary.MbOutbox
import com.droiddeck.launcher.mblibrary.MbSnapshotSource
import com.droiddeck.launcher.mblibrary.MbSyncConfig
import com.droiddeck.launcher.mblibrary.MbSyncStatus
import com.droiddeck.launcher.mblibrary.MbUrlHttp
import com.droiddeck.launcher.mblibrary.SnapFrom
import com.droiddeck.launcher.runtime.LinuxRuntime
import com.droiddeck.launcher.session.LogUpload
import com.droiddeck.launcher.session.SessionPaths
import java.io.File
import kotlinx.coroutines.sync.Mutex
import com.droiddeck.launcher.mblibrary.MbMatch
import com.droiddeck.launcher.mblibrary.MyDevice
import com.droiddeck.launcher.mblibrary.Snapshot
import com.droiddeck.launcher.mblibrary.Sort
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

/**
 * The Library tab's data: the newest valid copy (downloaded or the APK's), read on the first open, off the main thread; then a
 * check with the malibridge-app Worker at most every 6 h on a tab open, never while a game runs (LIBRARY-SYNC-DESIGN s1). Every
 * problem is shown (loadError, status) and logged; nothing falls back silently.
 */
internal object MbLibraryStore {
    var snapshot by mutableStateOf<Snapshot?>(null)
        private set
    var device by mutableStateOf<MyDevice?>(null)
        private set
    /** Neither copy could be read: the page shows this with Retry, not "Loading…". */
    var loadError by mutableStateOf<String?>(null)
        private set
    var status by mutableStateOf<MbSyncStatus?>(null)
        private set
    var checking by mutableStateOf(false)
        private set
    /** Reports in the outbox not sent yet, and unsent ones dropped by the 20/30-day caps (shown once, then cleared). */
    var reportsWaiting by mutableStateOf(0)
        private set
    var reportsDropped by mutableStateOf(0)
        private set
    private var from: SnapFrom? = null
    private var bundledGames = 0
    private var bundledVersion: String? = null
    private var deviceFinal = false
    private val syncLock = Mutex()

    fun dir(context: Context) = MbLaunchIdentity.libraryDir(context)
    private fun syncer(context: Context) = MbLibrarySync(dir(context), File(LinuxRuntime.logDir(context), SessionPaths.TOOLS_DIR + "/library-sync.json"), MbUrlHttp)
    // one per process: its @Synchronized methods then keep the tab, the session end and the Send logs hook from sending at once
    @Volatile private var box: MbOutbox? = null
    @Synchronized fun outbox(context: Context): MbOutbox = box ?: MbOutbox(File(dir(context), "outbox.json")).also { box = it }

    suspend fun load(context: Context, sessionRunning: Boolean) = withContext(Dispatchers.IO) {
        val app = context.applicationContext
        val snap = snapshot ?: run {
            val bundledText = try { app.assets.open("malibridge-library/snapshot.json").bufferedReader().use { it.readText() } }
                catch (e: Exception) { Log.e(MbSyncConfig.TAG, "library: bundled snapshot unreadable: ${e.javaClass.simpleName}: ${e.message}"); null }
            val d = dir(app)
            val downloaded = File(d, MbSnapshotSource.FILE).takeIf { it.isFile }?.let { f ->
                try { f.readText() } catch (e: Exception) { Log.w(MbSyncConfig.TAG, "library: downloaded copy unreadable: ${e.javaClass.simpleName}"); null }
            }
            val over = File(d, MbSnapshotSource.FOR_FILE).takeIf { it.isFile }?.let { runCatching { it.readText().trim() }.getOrNull() }
            val loaded = MbSnapshotSource.pick(bundledText, downloaded, over)
            loaded.problems.forEach { Log.w(MbSyncConfig.TAG, "library: $it") }
            bundledText?.let { t -> runCatching { Snapshot.parse(t) }.getOrNull() }?.let { bundledGames = it.games.size; bundledVersion = it.version }
            val s = loaded.snapshot
            if (s == null) {
                loadError = loaded.problems.joinToString("; ").ifEmpty { "no results file" }
                return@withContext
            }
            Log.i(MbSyncConfig.TAG, "library: using the ${loaded.from!!.name.lowercase()} copy v=${s.version} d=${s.generated} games=${s.games.size}")
            from = loaded.from
            snapshot = s
            status = syncer(app).status(loaded.from, s)
            s
        }
        refreshReports(app)
        if (device != null && deviceFinal) return@withContext
        // The driver version needs a native Vulkan query, the same one the Setup page makes. Not while a game runs: the name alone
        // is still enough to show results, and the next open with no session running reads it.
        val info = VulkanInfo.cachedOrNull() ?: if (!sessionRunning) runCatching { VulkanInfo.query() }.getOrNull() else null
        device = myDevice(app, snap, info?.get("driver_info"))
        deviceFinal = info != null
    }

    private var driverText: String? = null
    private fun myDevice(app: Context, snap: Snapshot, driver: String?): MyDevice {
        if (driver != null) driverText = driver
        val deviceName = runCatching { Settings.Global.getString(app.contentResolver, "device_name") }.getOrNull()
        val model = Build.MODEL ?: ""
        return MbMatch.myDevice(model, listOfNotNull(deviceName, "${Build.MANUFACTURER} $model"), DeviceSupport.gpuName(app), driverText, snap)
    }

    /** Retry after a load error: read both copies again. */
    suspend fun retry(context: Context, sessionRunning: Boolean) {
        loadError = null
        snapshot = null
        load(context, sessionRunning)
    }

    /** On a tab open ([force] = "Check now"): the 6 h rule, never while a game runs, never two at once. Then the outbox. */
    suspend fun sync(context: Context, sessionRunning: Boolean, force: Boolean) = withContext(Dispatchers.IO) {
        val app = context.applicationContext
        val current = snapshot ?: return@withContext
        if (sessionRunning || !syncLock.tryLock()) return@withContext
        try {
            checking = force
            val r = syncer(app).check(current, bundledGames, MbLibraryNet.online(app), sessionRunning, force, MbLibraryNet.headers(app), bundledVersion)
            r.snapshot?.let { fresh ->
                from = SnapFrom.DOWNLOADED
                snapshot = fresh
                device = myDevice(app, fresh, null)
            }
            snapshot?.let { s -> from?.let { f -> status = syncer(app).status(f, s) } }
        } finally {
            checking = false
            syncLock.unlock()
        }
        flushReports(app, sessionRunning)
    }

    /** Sends what the outbox holds when there is a network; never while a game runs. */
    fun flushReports(context: Context, sessionRunning: Boolean) {
        if (sessionRunning) return
        val app = context.applicationContext
        val box = outbox(app)
        if (box.entries().isEmpty()) return
        box.flush(MbUrlHttp, MbLibraryNet.headers(app), MbLibraryNet.online(app), MbLibraryNet.logProof(app))
        box.problem?.let { Log.w(MbSyncConfig.TAG, it) }
        syncer(app).writeReports(box.summary())
        refreshReports(app)
    }

    fun refreshReports(context: Context) {
        val box = outbox(context)
        reportsWaiting = box.waitingCount()
        reportsDropped = box.dropped()
    }

    fun clearDropped(context: Context) {
        outbox(context).clearDropped()
        reportsDropped = 0
    }
}

/** The network facts the sync and the outbox need, and the headers both send (the same install id as Send logs). */
internal object MbLibraryNet {
    fun online(context: Context): Boolean = try {
        val cm = context.getSystemService(ConnectivityManager::class.java)
        val caps = cm?.getNetworkCapabilities(cm.activeNetwork)
        caps?.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET) == true
    } catch (e: Exception) {
        Log.w(MbSyncConfig.TAG, "library: network state unreadable (${e.javaClass.simpleName}); trying anyway")
        true
    }

    fun metered(context: Context): Boolean = runCatching { context.getSystemService(ConnectivityManager::class.java)?.isActiveNetworkMetered }.getOrNull() == true

    fun headers(context: Context): Map<String, String> = mapOf(
        "X-MB-Install" to LogUpload.installId(context),
        "X-MB-Version" to BuildConfig.MALIBRIDGE_VERSION.ifEmpty { BuildConfig.VERSION_NAME },
    )

    /** A report waiting for its log: the code of a Send logs that finished after the report was made, or that it failed. */
    fun logProof(context: Context): (Long) -> LogProof = { since ->
        val code = LogUpload.LastCode.read(context)
        when {
            code != null && LogUpload.LastCode.at(context) >= since -> LogProof.Code(code)
            LogUpload.LastCode.failedAt(context) >= since -> LogProof.Failed
            else -> LogProof.Pending
        }
    }
}

/** The filter, the sort and the Want to try list, remembered between opens. */
internal class MbLibraryPrefs(context: Context) {
    private val prefs = context.applicationContext.getSharedPreferences("malibridge_library", Context.MODE_PRIVATE)

    var sort: Sort
        get() = Sort.of(prefs.getString("sort", null))
        set(v) { prefs.edit().putString("sort", v.key).apply() }
    var filter: Filter
        get() = Filter.of(prefs.getString("filter", null))
        set(v) { prefs.edit().putString("filter", v.key).apply() }
    var want: Set<String>
        get() = prefs.getStringSet("want", emptySet()).orEmpty()
        set(v) { prefs.edit().putStringSet("want", v).apply() }
    var listView: Boolean
        get() = prefs.getBoolean("list", false)
        set(v) { prefs.edit().putBoolean("list", v).apply() }
    var reportAsk: Boolean
        get() = prefs.getBoolean("reportAsk", true)
        set(v) { prefs.edit().putBoolean("reportAsk", v).apply() }
}

/** Cross-page request: the Games page opens the Library on one game. */
internal object MbLibraryNav {
    var openGame by mutableStateOf<Int?>(null)
}
