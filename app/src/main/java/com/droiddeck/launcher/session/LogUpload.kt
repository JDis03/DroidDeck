package com.droiddeck.launcher.session

import android.app.Activity
import android.app.AlertDialog
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.graphics.Typeface
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.text.InputFilter
import android.text.InputType
import android.util.Log
import android.util.TypedValue
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import com.droiddeck.launcher.BuildConfig
import com.droiddeck.launcher.FrontEndActivity
import com.droiddeck.launcher.R
import com.droiddeck.launcher.core.DeviceSupport
import com.droiddeck.launcher.core.WowOnly
import java.io.File
import java.io.IOException
import java.lang.ref.WeakReference
import java.net.HttpURLConnection
import java.net.URL
import java.net.URLEncoder
import java.util.UUID

/* "Send logs to MaliBridge": the same scrubbed zip Share logs makes, uploaded to the MaliBridge log
 * service (a Cloudflare Worker; the zip is kept 90 days and the developer gets a note in a private
 * channel). The player gets a short code (a player log) to paste into a GitHub issue or on Discord
 * instead of attaching the file. Asked once before the first upload; a note is optional.
 *
 * The upload and its result live in the process, not in the screen that started it: an upload can
 * take most of a minute on a slow link, and the player may stop the session, rotate or switch apps
 * meanwhile. The code is saved before anything is shown; the screen in front (attach/detach from
 * onResume/onPause) shows it. The notification has it too whenever the upload outlived the screen it
 * was sent from (no screen open, or the session was stopped and the main screen is in front), or when
 * the screen goes while it still shows the code (Stop pressed just as the upload ended), until the
 * player closes or copies it; a code the player hasn't closed yet comes back on the next screen. The last code also stays under Send logs.
 * LogUploadService holds the process in the foreground meanwhile: without it Android 16 cuts the app's
 * network ~5 s after it leaves the screen, and the upload failed with no code. */
object LogUpload {
    /** The log service on our own domain (it also answers networks that cannot reach the old log host). Builds up to 0.5.7's
     *  test builds sent to the old log host first; it keeps answering them. */
    private const val ENDPOINT = "https://logs.malibridge.com/v1/logs"
    /** The longest note kept (500 was too short). The Worker takes up to the same number of characters. */
    internal const val NOTE_MAX = 4000
    /** The X-MB-Note header holds the note URI-encoded, cut to this many bytes: proxies refuse very long header values, and 4000
     *  non-Latin characters would be 36 KB encoded. The whole note also goes into the zip as note.txt, which has no such limit. */
    internal const val NOTE_HEADER_MAX_BYTES = 6000
    private const val CHANNEL = "logsend"
    internal const val NOTIFICATION_ID = 0x4C4F47
    internal const val EXTRA_CODE = "code"
    private val main = Handler(Looper.getMainLooper())
    /** Nexus is not MaliBridge: its logs never go to MaliBridge's developer. Share logs makes the same zip for the player to send. */
    val offered: Boolean get() = !WowOnly.on

    private fun prefs(context: Context) = context.getSharedPreferences("log_upload", Context.MODE_PRIVATE)

    /** A random id made once, so the service can limit uploads per phone. Nothing else is in it. */
    internal fun installId(context: Context): String {
        val p = prefs(context)
        return p.getString("install", null) ?: UUID.randomUUID().toString().also { p.edit().putString("install", it).apply() }
    }

    /** The last code the service gave this phone, kept until the next upload. [seen] turns true once
     * the player closed or copied it from the code dialog. */
    internal object LastCode {
        private const val CODE = "last_code"
        private const val AT = "last_code_at"
        private const val SEEN = "last_code_seen"

        fun save(context: Context, code: String, at: Long = System.currentTimeMillis()) {
            // commit, not apply: the process may be gone soon after (the player stopped the session).
            prefs(context).edit().putString(CODE, code).putLong(AT, at).putBoolean(SEEN, false).putInt(LEFT, 0).commit()
        }

        fun read(context: Context): String? = prefs(context).getString(CODE, null)
        fun at(context: Context): Long = prefs(context).getLong(AT, 0L)
        /** When an upload last failed (no code): a library report waiting for its log is then sent without it. */
        fun failedAt(context: Context): Long = prefs(context).getLong(FAILED_AT, 0L)
        fun saveFailed(context: Context, at: Long = System.currentTimeMillis()) { prefs(context).edit().putLong(FAILED_AT, at).commit() }
        private const val FAILED_AT = "last_failed_at"
        fun unseen(context: Context): Boolean = read(context) != null && !prefs(context).getBoolean(SEEN, true)
        fun markSeen(context: Context) { prefs(context).edit().putBoolean(SEEN, true).apply() }

        /* T75 staledialog: how often the code's dialog went with its screen still open (Stop, Home, a session started from the
         * main screen). The next screen shows it once more; the second time it is seen (it stays the last code and in its
         * notification). Returns whether it is still unseen. */
        private const val LEFT = "last_code_left_open"
        fun leftOpen(context: Context): Boolean {
            val left = prefs(context).getInt(LEFT, 0) + 1
            prefs(context).edit().putInt(LEFT, left).apply()
            if (left >= LEFT_OPEN_MAX) markSeen(context)
            return left < LEFT_OPEN_MAX
        }
        private const val LEFT_OPEN_MAX = 2
    }

    /** Run (on a background thread) after an upload ends either way: the MaliBridge tab's outbox sends a report waiting for this code. */
    @Volatile internal var afterUpload: ((Context) -> Unit)? = null

    /** When the current upload started (elapsedRealtime), or null when none is running. */
    var sendingSince by mutableStateOf<Long?>(null)
        private set

    /** Whole seconds since [sendingSince], ticking once a second while an upload runs. */
    var sendingSeconds by mutableStateOf(0)
        private set

    private var codeState by mutableStateOf<String?>(null)
    private var codeLoaded = false

    /** The last code, for the Send logs rows (Compose reads it as state). */
    fun lastCode(context: Context): String? {
        if (!offered) return null
        if (!codeLoaded) { codeLoaded = true; codeState = LastCode.read(context) }
        return codeState
    }

    private var host: WeakReference<Activity>? = null
    /** The screen the running upload was sent from. An upload that outlives it (the session was
     * stopped, the player left or rotated) also puts its result in the notification. */
    private var origin: WeakReference<Activity>? = null
    private var appContext: Context? = null
    private var progressDialog: AlertDialog? = null
    private var codeDialog: AlertDialog? = null
    private var progressHidden = false

    private val tick = object : Runnable {
        override fun run() {
            val since = sendingSince ?: return
            sendingSeconds = ((SystemClock.elapsedRealtime() - since) / 1000).toInt()
            progressDialog?.let { it.setMessage(progressText(it.context)) }
            appContext?.let { LogUploadService.tick(it, sendingSeconds) }
            main.postDelayed(this, 1000)
        }
    }

    private fun liveHost(): Activity? = host?.get()?.takeIf { !it.isFinishing && !it.isDestroyed }

    /** From onResume: this screen shows the upload's progress or a code the player hasn't closed yet. [showWaitingCode] false
     *  (the session's screen): a code that is waiting is not brought back over the game or the next session's start (T75
     *  staledialog: seen 5 times); a code that comes while the screen is open is still shown, and the main screen shows a waiting one. */
    fun attach(activity: Activity, showWaitingCode: Boolean = true) {
        host = WeakReference(activity)
        if (sendingSince != null) { if (!progressHidden) showProgress(activity) }
        else if (showWaitingCode && LastCode.unseen(activity)) LastCode.read(activity)?.let { showCode(activity, it) }
    }

    /** From onPause: the dialogs go with the screen; the upload and the code don't. A code still open
     * on the screen as it goes (Stop or Home pressed just as the upload ended) also goes to the
     * notification, as if the upload had outlived the screen. A rotation brings the dialog back
     * on the new screen instead. */
    fun detach(activity: Activity) {
        if (host?.get() !== activity) return
        host = null
        progressDialog?.let { runCatching { it.dismiss() } }
        progressDialog = null
        val openCode = codeDialog?.takeIf { it.isShowing }?.let { LastCode.read(activity) }
        codeDialog?.let { runCatching { it.dismiss() } }
        codeDialog = null
        if (openCode != null && !activity.isChangingConfigurations && LastCode.unseen(activity)) {
            notifyCode(activity.applicationContext, openCode)
            LastCode.leftOpen(activity)
        }
    }

    /** From a button: asks (once), takes a note, packages [folder]'s logs and sends them. */
    /** Tests only: takes the place of the upload. */
    @Volatile internal var sendHook: ((Activity, () -> File?, String) -> Unit)? = null

    fun start(activity: Activity, folder: () -> File?) = start(activity, folder, null)

    /**
     * [presetNote] non-null: the note was already written (the after-play report sheet): no second note dialog, the
     * upload starts at once with it. The one-time consent is still asked first when it was never given; no consent, no upload.
     */
    fun start(activity: Activity, folder: () -> File?, presetNote: String?) {
        if (!offered) return
        host = WeakReference(activity)
        if (sendingSince != null) { progressHidden = false; showProgress(activity); return }
        if (SessionLogShare.progress != null) return
        val next = { if (presetNote != null) sendNow(activity, folder, clipNote(presetNote.trim())) else askNote(activity, folder) }
        if (prefs(activity).getBoolean("consented", false)) next()
        else AlertDialog.Builder(activity)
            .setTitle(R.string.logsend_consent_title)
            .setMessage(R.string.logsend_consent_body)
            .setPositiveButton(R.string.logsend_consent_ok) { _, _ ->
                prefs(activity).edit().putBoolean("consented", true).apply()
                next()
            }
            .setNegativeButton(android.R.string.cancel, null)
            .show()
    }

    private fun askNote(activity: Activity, folder: () -> File?) {
        val note = EditText(activity).apply {
            hint = activity.getString(R.string.logsend_note_hint)
            inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_MULTI_LINE or InputType.TYPE_TEXT_FLAG_CAP_SENTENCES
            maxLines = 6
            filters = arrayOf(InputFilter.LengthFilter(NOTE_MAX))
            isVerticalScrollBarEnabled = true
        }
        val pad = (20 * activity.resources.displayMetrics.density).toInt()
        val box = FrameLayout(activity).apply { setPadding(pad, pad / 2, pad, 0); addView(note) }
        AlertDialog.Builder(activity)
            .setTitle(R.string.logsend_title)
            .apply { scopeText(activity, folder)?.let { setMessage(it) } }
            .setView(box)
            .setPositiveButton(R.string.logsend_send) { _, _ -> sendNow(activity, folder, clipNote(note.text.toString().trim())) }
            .setNegativeButton(android.R.string.cancel, null)
            .show()
    }

    /* What this Send carries (LOG-DESIGN G8, LOG-REVIEW P3): how many earlier sessions come along and about how much, and a
     * word when the phone is on mobile data. Planned on file sizes only (no packing). */
    private fun scopeText(activity: Activity, folder: () -> File?): String? {
        val dir = runCatching { folder() }.getOrNull() ?: return null
        val (earlier, raw) = SessionLogShare.scope(activity, dir) ?: return null
        val mb = String.format(java.util.Locale.getDefault(), "%.1f", raw / 1048576.0)
        val text = if (earlier > 0) activity.getString(R.string.logsend_scope_more, earlier, mb) else activity.getString(R.string.logsend_scope, mb)
        val metered = runCatching { activity.getSystemService(android.net.ConnectivityManager::class.java)?.isActiveNetworkMetered }.getOrNull() == true
        // test builds (DIAG-EVERYTHING R3): the player is told the game screenshots come along, and where to turn them off
        val shots = if (SessionPrefs.diagScreenshots(activity) && SessionPrefs.logsEnabled(activity)) " " + activity.getString(R.string.logsend_shots_included) else ""
        return (if (metered) text + " " + activity.getString(R.string.logsend_metered) else text) + shots
    }

    private fun sendNow(activity: Activity, folder: () -> File?, note: String) {
        sendHook?.let { it(activity, folder, note); return }
        Log.i("LogUpload", "send logs: starting (note ${if (note.isEmpty()) "empty" else "${note.length} chars"})")
        send(activity, folder, note)
    }

    private fun send(activity: Activity, folder: () -> File?, note: String) {
        val app = activity.applicationContext
        // prepare() does nothing while Share logs is packing, and then the upload would never end.
        if (SessionLogShare.progress != null || !begin()) return
        appContext = app
        // Keeps the process (and its network) alive if the player leaves the app or stops the session.
        LogUploadService.start(app)
        liveHost()?.let { showProgress(it) }
        SessionLogShare.prepare(app, folder) { zip ->
            if (zip == null) {
                finished(app, Result.failure(Archive()))
                return@prepare
            }
            Thread({
                runCatching { android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_BACKGROUND) }
                val result = runCatching { upload(app, zip, note) }
                    .onFailure { Log.w("LogUpload", "upload failed", it) }
                // Saved here, before the main thread hears of it: the code survives the screen and the process.
                result.onSuccess { LastCode.save(app, it); LogSent.mark(app, zip.lastModified(), zip.nameWithoutExtension) }
                main.post { finished(app, result) }
            }, "send-logs").start()
        }
    }

    /** Marks an upload as running. False when one already is. */
    internal fun begin(now: Long = SystemClock.elapsedRealtime()): Boolean {
        if (sendingSince != null) return false
        sendingSince = now
        sendingSeconds = 0
        progressHidden = false
        origin = host?.get()?.let { WeakReference(it) }
        main.removeCallbacks(tick)
        main.postDelayed(tick, 1000)
        return true
    }

    /** On the main thread when the upload ends; [result] is the code or why it failed. */
    internal fun finished(context: Context, result: Result<String>) {
        val app = context.applicationContext
        sendingSince = null
        main.removeCallbacks(tick)
        // The service leaves its "Sending logs" notification behind; it becomes the result's, or goes.
        LogUploadService.stop()
        progressDialog?.let { runCatching { it.dismiss() } }
        progressDialog = null
        val screen = liveHost()
        // Still on the screen it was sent from: the dialog (or toast) there is enough. Otherwise
        // (after a session stop the main screen is in front) the notification gets it too.
        val away = screen == null || screen !== origin?.get()
        origin = null
        result.fold({ code ->
            if (LastCode.read(app) != code) LastCode.save(app, code)
            codeLoaded = true
            codeState = code
            if (!(away && notifyCode(app, code))) cancelNotification(app)
            if (screen != null) showCode(screen, code)
        }, { e ->
            LastCode.saveFailed(app)
            if (!(away && notifyFailed(app, e))) cancelNotification(app)
            failed(screen ?: app, e)
        })
        afterUpload?.let { hook -> Thread({ runCatching { hook(app) }.onFailure { Log.w("LogUpload", "after-upload hook failed", it) } }, "send-logs-after").start() }
    }

    private fun cancelNotification(context: Context) {
        runCatching { context.getSystemService(NotificationManager::class.java)?.cancel(NOTIFICATION_ID) }
    }

    internal class Refused(val status: Int) : Exception("HTTP $status")
    private class Archive : Exception("could not package the logs")

    /** Upload hosts in order (tests set their own). */
    internal var endpoints: List<String> = listOf(ENDPOINT)
    internal var connectTimeoutMs = 15_000
    internal var readTimeoutMs = 120_000

    /** Failed before any byte of the zip went out (DNS, connect, TLS): safe to try the next host. */
    private class NotSent(cause: IOException) : IOException(cause.toString(), cause)

    /** The code the service gave this upload. The first host that can be reached takes it; a host that answered (429, 413, ...) or
     *  that got the whole zip is never retried elsewhere (no double uploads). The host that worked goes first next time. */
    internal fun upload(context: Context, zip: File, note: String): String {
        // A note goes along twice: in the header (up to 6 KB encoded; all an older Worker reads) and whole in the zip as note.txt.
        val withNote = if (note.isEmpty()) null else withNoteFile(zip, note)
        try {
            return uploadAny(context, withNote ?: zip, note)
        } finally {
            withNote?.delete()
        }
    }

    private fun uploadAny(context: Context, zip: File, note: String): String {
        val list = orderedEndpoints(context)
        var last: IOException? = null
        for ((i, url) in list.withIndex()) {
            try {
                val code = uploadTo(context, url, zip, note)
                Log.i("LogUpload", viaLine(url))
                prefs(context).edit().putString("host_ok", url).apply()
                return code
            } catch (e: NotSent) {
                last = e.cause as? IOException ?: e
                if (i + 1 < list.size) Log.w("LogUpload", "send logs: ${hostOf(url)} not reached (${e.cause?.javaClass?.simpleName}), trying ${hostOf(list[i + 1])}")
            }
        }
        val e = last ?: IOException("no upload host")
        Log.w("LogUpload", failureLine(e))
        throw e
    }

    internal fun orderedEndpoints(context: Context): List<String> {
        val ok = prefs(context).getString("host_ok", null)
        return if (ok != null && ok in endpoints) listOf(ok) + (endpoints - ok) else endpoints
    }

    private fun hostOf(url: String) = runCatching { URL(url).authority }.getOrDefault(url)

    internal fun viaLine(endpoint: String) = "send logs: sent via ${hostOf(endpoint)}"

    private fun uploadTo(context: Context, endpoint: String, zip: File, note: String): String {
        val c = URL(endpoint).openConnection() as HttpURLConnection
        try {
            c.requestMethod = "POST"
            c.doOutput = true
            c.connectTimeout = connectTimeoutMs
            c.readTimeout = readTimeoutMs
            c.setFixedLengthStreamingMode(zip.length())
            c.setRequestProperty("Content-Type", "application/zip")
            c.setRequestProperty("X-MB-Install", installId(context))
            c.setRequestProperty("X-MB-Device", enc("${Build.MANUFACTURER} ${Build.MODEL}"))
            c.setRequestProperty("X-MB-Gpu", enc(DeviceSupport.chipLabel(context)))
            c.setRequestProperty("X-MB-Version", enc(BuildConfig.MALIBRIDGE_VERSION.ifEmpty { BuildConfig.VERSION_NAME }))
            if (note.isNotEmpty()) c.setRequestProperty("X-MB-Note", noteHeader(note))
            try { c.connect() } catch (e: IOException) { throw NotSent(e) }
            c.outputStream.use { o -> zip.inputStream().use { it.copyTo(o) } }
            val status = c.responseCode
            if (status != 201) throw Refused(status)
            val body = c.inputStream.bufferedReader().use { it.readText() }
            val code = codeIn(body)
            Log.i("LogUpload", successLine(status, code))
            return code ?: throw Refused(status)
        } catch (e: Exception) {
            if (e !is NotSent && (e !is Refused || e.status != 201)) Log.w("LogUpload", failureLine(e))
            throw e
        } finally {
            c.disconnect()
        }
    }

    internal fun successLine(status: Int, code: String?) = "send logs: HTTP $status, code ${code ?: "none in the reply"}"

    internal fun failureLine(e: Exception) =
        "send logs: ${if (e is Refused) e.message else "error " + e.javaClass.simpleName + ": " + e.message}"

    internal fun codeIn(body: String): String? = CODE.find(body)?.value

    /** [note] cut to NOTE_MAX characters (never in the middle of a surrogate pair). */
    internal fun clipNote(note: String): String {
        if (note.length <= NOTE_MAX) return note
        val end = if (note[NOTE_MAX - 1].isHighSurrogate()) NOTE_MAX - 1 else NOTE_MAX
        return note.substring(0, end)
    }

    /** The X-MB-Note value: [note] URI-encoded, cut (on a character) so the value stays within NOTE_HEADER_MAX_BYTES. */
    internal fun noteHeader(note: String): String {
        val whole = enc(note)
        if (whole.length <= NOTE_HEADER_MAX_BYTES) return whole
        var end = 0
        var bytes = 0
        while (end < note.length) {
            val n = Character.charCount(note.codePointAt(end))
            val e = enc(note.substring(end, end + n)).length
            if (bytes + e > NOTE_HEADER_MAX_BYTES) break
            bytes += e
            end += n
        }
        return enc(note.substring(0, end))
    }

    /** A copy of [zip] with the whole note added as note.txt, next to it; null when the zip cannot be read or written (the plain zip
     *  is sent then, with the header note only). The caller deletes it. */
    internal fun withNoteFile(zip: File, note: String): File? {
        val out = File(zip.parentFile, zip.nameWithoutExtension + "-note.zip")
        return try {
            java.util.zip.ZipFile(zip).use { zf ->
                java.util.zip.ZipOutputStream(out.outputStream().buffered()).use { z ->
                    z.putNextEntry(java.util.zip.ZipEntry("note.txt"))
                    z.write(note.toByteArray(Charsets.UTF_8))
                    z.closeEntry()
                    for (e in zf.entries()) {
                        if (e.name == "note.txt") continue
                        z.putNextEntry(java.util.zip.ZipEntry(e.name).also { it.time = e.time })
                        if (!e.isDirectory) zf.getInputStream(e).use { it.copyTo(z) }
                        z.closeEntry()
                    }
                }
            }
            out
        } catch (e: Exception) {
            Log.w("LogUpload", "note.txt not added to the zip (${e.javaClass.simpleName}); the header carries the note")
            out.delete()
            null
        }
    }

    private fun enc(s: String) = URLEncoder.encode(s, "UTF-8").replace("+", "%20")

    private fun progressText(context: Context) =
        context.getString(R.string.logsend_sending_elapsed, sendingSeconds) + "\n\n" + context.getString(R.string.logsend_sending_note)

    private fun showProgress(activity: Activity) {
        if (activity.isFinishing || activity.isDestroyed) return
        progressDialog?.let { if (it.isShowing && it.ownerActivity === activity) return; runCatching { it.dismiss() } }
        progressDialog = AlertDialog.Builder(activity)
            .setTitle(R.string.logsend_title)
            .setMessage(progressText(activity))
            .setCancelable(false)
            .setPositiveButton(R.string.logsend_hide) { _, _ -> progressHidden = true; progressDialog = null }
            .create().apply {
                setCanceledOnTouchOutside(false)
                setOwnerActivity(activity)
                show()
            }
    }

    private fun showCode(activity: Activity, code: String) {
        if (activity.isFinishing || activity.isDestroyed) return
        codeDialog?.let { runCatching { it.dismiss() } }
        val density = activity.resources.displayMetrics.density
        val pad = (24 * density).toInt()
        val big = TextView(activity).apply {
            text = code
            setTextIsSelectable(true)
            typeface = Typeface.MONOSPACE
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 28f)
            setPadding(0, (8 * density).toInt(), 0, (8 * density).toInt())
        }
        val body = TextView(activity).apply {
            setText(R.string.logsend_done_body)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 15f)
        }
        val box = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, pad / 2, pad, 0)
            addView(big); addView(body)
            addView(siteLink(activity, density))
        }
        codeDialog = AlertDialog.Builder(activity)
            .setTitle(R.string.logsend_done_title)
            .setView(box)
            .setPositiveButton(R.string.logsend_copy) { _, _ -> seen(activity); copy(activity, code) }
            .setNegativeButton(R.string.logsend_close) { _, _ -> seen(activity) }
            .setOnCancelListener { seen(activity) }
            .create().apply {
                setCanceledOnTouchOutside(false)
                setOnDismissListener { if (codeDialog === this) codeDialog = null }
                show()
            }
    }

    private const val SITE = "https://malibridge.com/"

    /** A tappable line under the code that opens the MaliBridge site in the browser. */
    private fun siteLink(activity: Activity, density: Float) = TextView(activity).apply {
        tag = "site-link"
        setText(R.string.logsend_site_link)
        setTextSize(TypedValue.COMPLEX_UNIT_SP, 15f)
        setTextColor(android.graphics.Color.rgb(0x4A, 0x9E, 0xFF))
        paintFlags = paintFlags or android.graphics.Paint.UNDERLINE_TEXT_FLAG
        setPadding(0, (14 * density).toInt(), 0, (8 * density).toInt())
        isClickable = true
        setOnClickListener { openSite(activity) }
    }

    /** No browser (or one that fails) logs a warning and leaves the dialog as it was. */
    internal fun openSite(context: Context) {
        try {
            context.applicationContext.startActivity(Intent(Intent.ACTION_VIEW, android.net.Uri.parse(SITE)).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
        } catch (e: Exception) {
            Log.w("LogUpload", "could not open $SITE", e)
        }
    }

    /** The player closed or copied the code: it doesn't come back, and its notification goes. */
    private fun seen(context: Context) {
        LastCode.markSeen(context)
        cancelNotification(context)
    }

    /** Puts [code] on the clipboard. */
    fun copy(context: Context, code: String) {
        context.getSystemService(ClipboardManager::class.java)?.setPrimaryClip(ClipData.newPlainText("MaliBridge log code", code))
        Toast.makeText(context, context.getString(R.string.logsend_copied, code), Toast.LENGTH_SHORT).show()
    }

    /** The result's notification channel, or null when the app may not post notifications. */
    private fun resultChannel(context: Context): NotificationManager? {
        val nm = context.getSystemService(NotificationManager::class.java) ?: return null
        if (Build.VERSION.SDK_INT >= 33 &&
            context.checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) return null
        if (nm.getNotificationChannel(CHANNEL) == null)
            nm.createNotificationChannel(NotificationChannel(CHANNEL, context.getString(R.string.logsend_channel), NotificationManager.IMPORTANCE_DEFAULT))
        return nm
    }

    private fun openApp(context: Context) = PendingIntent.getActivity(context, NOTIFICATION_ID,
        Intent(context, FrontEndActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_SINGLE_TOP),
        PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT)

    /** No screen open when the upload failed: says so in the notification, since a toast may go unseen. */
    internal fun notifyFailed(context: Context, e: Throwable): Boolean {
        val nm = resultChannel(context) ?: return false
        val text = context.getString(failureText(e))
        val n = Notification.Builder(context, CHANNEL).setSmallIcon(R.drawable.ic_stat_session)
            .setContentTitle(context.getString(R.string.logsend_title))
            .setContentText(text)
            .setStyle(Notification.BigTextStyle().bigText(text))
            .setContentIntent(openApp(context))
            .setAutoCancel(true)
            .build()
        return runCatching { nm.notify(NOTIFICATION_ID, n) }.onFailure { Log.w("LogUpload", "failure notification failed", it) }.isSuccess
    }

    /** No screen open when the code came: a notification with the code and a Copy button. False when none could be posted. */
    internal fun notifyCode(context: Context, code: String): Boolean {
        val nm = resultChannel(context) ?: return false
        val flags = PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        val open = openApp(context)
        val copy = PendingIntent.getBroadcast(context, NOTIFICATION_ID + 1,
            Intent(context, CopyReceiver::class.java).putExtra(EXTRA_CODE, code), flags)
        val text = context.getString(R.string.logsend_notify_text, code)
        val n = Notification.Builder(context, CHANNEL).setSmallIcon(R.drawable.ic_stat_session)
            .setContentTitle(context.getString(R.string.logsend_done_title))
            .setContentText(text)
            .setStyle(Notification.BigTextStyle().bigText(text))
            .setContentIntent(open)
            .addAction(Notification.Action.Builder(null, context.getString(R.string.logsend_copy), copy).build())
            .setAutoCancel(false)
            .setOnlyAlertOnce(true)
            .build()
        return runCatching { nm.notify(NOTIFICATION_ID, n) }.onFailure { Log.w("LogUpload", "code notification failed", it) }.isSuccess
    }

    /** The notification's Copy button. */
    class CopyReceiver : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            val code = intent.getStringExtra(EXTRA_CODE) ?: LastCode.read(context) ?: return
            copy(context, code)
            LastCode.markSeen(context)
            context.getSystemService(NotificationManager::class.java)?.cancel(NOTIFICATION_ID)
        }
    }

    private fun failureText(e: Throwable) = when {
        e is Archive -> R.string.session_logs_archive_failed
        (e as? Refused)?.status == 429 -> R.string.logsend_too_many
        (e as? Refused)?.status == 413 -> R.string.logsend_too_big
        else -> R.string.logsend_failed
    }

    private fun failed(context: Context, e: Throwable) {
        Toast.makeText(context, failureText(e), Toast.LENGTH_LONG).show()
    }

    private val CODE = Regex("ML-[0-9A-Z]{4}")
}
