package com.droiddeck.launcher.session

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.os.Build
import android.util.AtomicFile
import android.util.Log
import com.droiddeck.launcher.R
import com.droiddeck.launcher.runtime.LinuxRuntime
import java.io.File
import org.json.JSONArray
import org.json.JSONObject

/**
 * KNOWN-GAME-PICK: a game in the known-games table (Resident Evil 5 -> DroidDeck-Proton 11-11.10) closed at start on a tool the
 * player picked herself, and the table's tool is installed (steam-compatibility known_pick_offer, compat-notice kind "known_pick").
 * Before, that was a session.log line only. It is one notification, the same kind as the install prompt so it shows above the
 * session, with [Use <tool>] and [Keep mine]; no Toast (it goes away and a player who looked away misses it). Nothing changes
 * without a tap:
 *  - [Use <tool>] writes known-pick-use.json in the guest's compat folder; the session script moves the game to that tool before
 *    its next launch and logs that the player chose it from the notice;
 *  - [Keep mine] adds (game, her tool) to known-pick-kept.json; the script never offers that pair again (another tool of hers
 *    that also fails is offered).
 */
object KnownPick {
    private const val TAG = "KnownPick"
    const val NOTIFICATION_ID = 1004
    const val ACTION_USE = "com.droiddeck.launcher.KNOWN_PICK_USE"
    const val ACTION_KEEP = "com.droiddeck.launcher.KNOWN_PICK_KEEP"
    private const val CHANNEL_ID = "compat-prompt"  // the install prompt's channel (SessionService.PROMPT_CHANNEL_ID)
    private const val EXTRA_APP = "knownPickApp"
    private const val EXTRA_MINE = "knownPickMine"
    private const val EXTRA_DIR = "knownPickDir"
    private const val EXTRA_VALVE = "knownPickValve"
    private const val COMPAT_GUEST = "root/.local/share/droiddeck-compat"
    const val USE_FILE = "known-pick-use.json"
    const val KEPT_FILE = "known-pick-kept.json"
    private val APP_ID = Regex("[1-9][0-9]{0,9}")

    /** [held]: the prefix guard kept the game off the table's tool and it showed no picture where it runs (ledger 403). */
    data class Offer(val app: String, val title: String, val mine: String, val tool: String, val dir: String, val valve: Boolean,
                     val held: Boolean = false)

    /** The compat-notice of kind "known_pick", or null for any other note or one that is not complete. */
    fun parse(text: String): Offer? {
        val note = runCatching { JSONObject(text) }.getOrNull() ?: return null
        if (note.optString("kind") != "known_pick") return null
        val app = note.optString("app").takeIf { APP_ID.matches(it) } ?: return null
        val clean = { key: String -> note.optString(key).replace(Regex("[\\r\\n]+"), " ").take(80) }
        val mine = clean("from").ifEmpty { return null }
        val tool = clean("to").ifEmpty { return null }
        val dir = note.optString("dir").takeIf { it.isNotEmpty() && !it.contains('/') && !it.contains('\n') } ?: return null
        return Offer(app, clean("title").ifEmpty { app }, mine, tool, dir, note.optBoolean("valve", false), note.optBoolean("held", false))
    }

    private fun compatDir(context: Context) = File(LinuxRuntime.rootDir(context), COMPAT_GUEST)

    fun notification(context: Context, offer: Offer): Notification {
        fun action(code: Int, name: String) = PendingIntent.getService(
            context, code, Intent(context, SessionService::class.java).setAction(name)
                .putExtra(EXTRA_APP, offer.app).putExtra(EXTRA_MINE, offer.mine)
                .putExtra(EXTRA_DIR, offer.dir).putExtra(EXTRA_VALVE, offer.valve),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT)
        val text = context.getString(if (offer.held) R.string.known_pick_held_text else R.string.known_pick_text, offer.title, offer.mine, offer.tool)
        return Notification.Builder(context, CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_stat_session)
            .setContentTitle(context.getString(R.string.app_name))
            .setContentText(text)
            .setStyle(Notification.BigTextStyle().bigText(text))
            .addAction(Notification.Action.Builder(null, context.getString(R.string.known_pick_use, offer.tool), action(12, ACTION_USE)).build())
            .addAction(Notification.Action.Builder(null, context.getString(R.string.known_pick_keep), action(13, ACTION_KEEP)).build())
            .setAutoCancel(true)
            .build()
    }

    /** Shows the offer; false when there is no way to (no manager, no notification permission). */
    fun show(context: Context, offer: Offer): Boolean {
        val manager = context.getSystemService(NotificationManager::class.java)
        if (manager == null) {
            Log.w(TAG, "no notification manager to offer ${offer.tool} for ${offer.app}")
            return false
        }
        if (Build.VERSION.SDK_INT >= 33 &&
            context.checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) {
            Log.w(TAG, "no permission to offer ${offer.tool} for ${offer.app}")
            return false
        }
        manager.createNotificationChannel(NotificationChannel(CHANNEL_ID, context.getString(R.string.compat_prompt_channel),
            NotificationManager.IMPORTANCE_HIGH))
        return runCatching { manager.notify(NOTIFICATION_ID, notification(context, offer)) }
            .onFailure { Log.w(TAG, "known-game offer", it) }.isSuccess
    }

    /** A tap on one of the two buttons (SessionService): the notification goes and the answer is written. */
    fun answer(context: Context, intent: Intent): Boolean {
        context.getSystemService(NotificationManager::class.java)?.cancel(NOTIFICATION_ID)
        val app = intent.getStringExtra(EXTRA_APP)?.takeIf { APP_ID.matches(it) } ?: return false
        return when (intent.action) {
            ACTION_USE -> use(context, app, intent.getStringExtra(EXTRA_DIR) ?: return false, intent.getBooleanExtra(EXTRA_VALVE, false))
            ACTION_KEEP -> keep(context, app, intent.getStringExtra(EXTRA_MINE) ?: return false)
            else -> false
        }
    }

    /** [Use <tool>]: the request the session script takes before the game's next launch. */
    fun use(context: Context, app: String, dir: String, valve: Boolean): Boolean {
        val json = JSONObject().put("version", 1).put("app", app).put("dir", dir).put("valve", valve)
        Log.i(TAG, "the player chose $dir for $app from the notice")
        return write(File(compatDir(context), USE_FILE), json.toString() + "\n")
    }

    /** [Keep mine]: (app, tool) is never offered again. */
    fun keep(context: Context, app: String, tool: String): Boolean {
        val file = File(compatDir(context), KEPT_FILE)
        val old = runCatching { JSONObject(file.readText()) }.getOrNull()?.takeIf { it.optInt("version") == 1 }
        val kept = old?.optJSONObject("kept") ?: JSONObject()
        val tools = kept.optJSONArray(app) ?: JSONArray()
        if ((0 until tools.length()).none { tools.optString(it) == tool }) tools.put(tool)
        kept.put(app, tools)
        Log.i(TAG, "the player keeps $tool for $app")
        return write(file, JSONObject().put("version", 1).put("kept", kept).toString() + "\n")
    }

    private fun write(file: File, text: String): Boolean = runCatching {
        file.parentFile?.mkdirs()
        val atomic = AtomicFile(file)
        val out = atomic.startWrite()
        try {
            out.write(text.toByteArray(Charsets.UTF_8))
            atomic.finishWrite(out)
        } catch (e: Exception) {
            atomic.failWrite(out)
            throw e
        }
    }.onFailure { Log.w(TAG, "could not write ${file.name}", it) }.isSuccess
}
