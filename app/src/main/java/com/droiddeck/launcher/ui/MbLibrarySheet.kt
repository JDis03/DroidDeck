package com.droiddeck.launcher.ui

import android.os.Build
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.clickable
import androidx.compose.foundation.hoverable
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Checkbox
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.Shadow
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.text.TextStyle
import coil.compose.AsyncImage
import com.droiddeck.launcher.mblibrary.MbStarSky
import com.droiddeck.launcher.R
import android.util.Log
import androidx.compose.runtime.rememberCoroutineScope
import com.droiddeck.launcher.BuildConfig
import com.droiddeck.launcher.core.DeviceSupport
import com.droiddeck.launcher.mblibrary.MbAfterPlay
import com.droiddeck.launcher.mblibrary.MbAfterPlayFlag
import com.droiddeck.launcher.mblibrary.MbLibrary
import com.droiddeck.launcher.mblibrary.MbReportPayload
import com.droiddeck.launcher.mblibrary.ReportGame
import com.droiddeck.launcher.mblibrary.MbSyncConfig
import com.droiddeck.launcher.mblibrary.OutState
import com.droiddeck.launcher.mblibrary.ReportDevice
import com.droiddeck.launcher.session.LogUpload
import com.droiddeck.launcher.session.SessionPaths
import com.droiddeck.launcher.session.SessionState
import kotlinx.coroutines.launch
import java.io.File
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

private class AfterPlay(val found: MbAfterPlay.Found, val dir: File, val art: Any? = null) {
    val name get() = found.game.name
    val measured get() = found.measured
}

/** What Send did: sent (pending review), queued for later, refused with a reason, waiting for the log, or failed to save. */
private sealed class SendResult {
    object Sent : SendResult()
    class Queued(val why: String?) : SendResult()
    class Refused(val why: String) : SendResult()
    object WithLog : SendResult()
    class Failed(val why: String) : SendResult()
}

/**
 * Shows the report sheet once, after a game session of at least 60 seconds ended, from what the session already recorded.
 * "A session ran" is kept on disk (MbAfterPlayFlag), so a killed app still asks on its next start. Any game with a recorded
 * identity gets it (Epic, GOG, added), not only Steam ones. Nexus never asks: the answer goes to MaliBridge's server, with the log.
 */
@Composable
internal fun MbAfterPlayHost(s: FrontEndState) {
    if (!MbLibrary.ENABLED || com.droiddeck.launcher.core.WowOnly.on) return
    val ctx = LocalContext.current
    var report by remember { mutableStateOf<AfterPlay?>(null) }
    LaunchedEffect(s.sessionRunning) {
        val flag = MbAfterPlayFlag(ctx)
        if (s.sessionRunning) {
            withContext(Dispatchers.IO) { flag.mark(SessionState.logDirectory ?: SessionPaths.current(), System.currentTimeMillis()) }
            return@LaunchedEffect
        }
        val pending = withContext(Dispatchers.IO) { flag.take(System.currentTimeMillis()) } ?: return@LaunchedEffect
        // a session just ended: no game runs now, so the outbox may send
        withContext(Dispatchers.IO) { MbLibraryStore.flushReports(ctx, sessionRunning = false) }
        if (!MbLibraryPrefs(ctx).reportAsk) return@LaunchedEffect
        report = withContext(Dispatchers.IO) {
            val dir = SessionPaths.lastEnded() ?: pending.takeIf { it.isNotEmpty() }?.let(::File)?.takeIf { it.isDirectory }
            if (dir == null) { Log.i(MbSyncConfig.TAG, "after-play: no session folder to read (pending '$pending')"); return@withContext null }
            // the snapshot for the catalog match; sessionRunning = true here only skips the native Vulkan driver query (not needed)
            MbLibraryStore.load(ctx, sessionRunning = true)
            val found = MbAfterPlay.resolve(dir, s.steamGames, MbLibraryStore.snapshot)
            if (found == null) Log.i(MbSyncConfig.TAG, "after-play: no sheet for ${dir.name} (under 60 s of frames, or no game identity)")
            found?.let { f ->
                // the game's art for the sheet's banner: the catalog's hero, else the Steam library's own art
                val snapGame = f.game.catalogId?.let { id -> MbLibraryStore.snapshot?.games?.firstOrNull { it.id == id } }
                    ?: f.game.steamAppId?.let { MbLibraryStore.snapshot?.gameByAppId?.get(it) }
                val steam = f.game.steamAppId?.let { a -> s.steamGames.firstOrNull { it.appId == a } }
                AfterPlay(f, dir, snapGame?.hero ?: snapGame?.capsule ?: steam?.hero ?: steam?.art)
            }
        }
    }
    val current = report ?: return
    MbAccent { Sheet(current) { report = null } }
}

@Composable
private fun Sheet(r: AfterPlay, onClose: () -> Unit) {
    val ctx = LocalContext.current
    val config = LocalConfiguration.current
    val short = config.screenHeightDp < 420
    val small = minOf(config.screenWidthDp, config.screenHeightDp) <= 480
    val dims = remember(small, short) { MbDims(small, small && short) }
    val colors = MaterialTheme.colorScheme
    val pal = LocalPalette.current
    var rating by remember { mutableStateOf<Int?>(null) }
    var note by remember { mutableStateOf("") }
    // ticked on Wi-Fi, unticked on mobile data: it runs a full Send logs (Q8)
    var attachLog by remember { mutableStateOf(!MbLibraryNet.metered(ctx)) }
    var showWhat by remember { mutableStateOf(false) }
    var result by remember { mutableStateOf<SendResult?>(null) }
    var sending by remember { mutableStateOf(false) }
    val scope = rememberCoroutineScope()
    // closing after "attach the log": Send logs on that session's folder starts at once with the sheet's note (only the one-time consent may still ask)
    val close: () -> Unit = {
        if (result == SendResult.WithLog) {
            val act = ctx.findActivity()
            if (act != null) {
                LogUpload.afterUpload = { c -> MbLibraryStore.flushReports(c, SessionState.running) }
                // the sheet's note is the Send logs note: the upload starts now, no second note dialog;
                // the one-time consent is still asked first if it was never given
                LogUpload.start(act, { r.dir }, presetNote = note)
            } else Log.w(MbSyncConfig.TAG, "after-play: no screen to start Send logs from; the report goes without the code in 30 min")
        }
        onClose()
    }
    val pad = if (small) 13.dp else if (short) 14.dp else 20.dp
    val weak = rememberWeakTier()
    val powerSave = rememberPowerSave()
    Dialog(onDismissRequest = close, properties = DialogProperties(usePlatformDefaultWidth = false)) {
        // the game page behind is blurred where the system can (Android 12+, cross-window blur on, not a weak device, no battery
        // saver), else only dimmed as before
        val blurred = rememberBlurBehind(!weak && !powerSave, 10)
        Box(Modifier.fillMaxSize().background(colors.background.copy(alpha = if (blurred) 0.5f else 0.72f)), contentAlignment = Alignment.Center) {
            val shape = RoundedCornerShape(18.dp)
            Column(
                Modifier.padding(10.dp).widthIn(max = 680.dp).fillMaxWidth().clip(shape).background(colors.surface).verticalScroll(rememberScrollState()),
            ) {
                val done = result
                if (done != null) {
                    val (title, body) = when (done) {
                        SendResult.Sent -> stringResource(R.string.library_report_sent) to stringResource(R.string.library_report_sent_note)
                        is SendResult.Queued -> stringResource(R.string.library_report_saved) to stringResource(R.string.library_report_queued_note)
                        is SendResult.Refused -> stringResource(R.string.library_report_refused) to stringResource(R.string.library_report_refused_note, done.why)
                        SendResult.WithLog -> stringResource(R.string.library_report_saved) to stringResource(R.string.library_report_with_log)
                        is SendResult.Failed -> stringResource(R.string.library_report_not_saved) to stringResource(R.string.library_report_not_saved_note, done.why)
                    }
                    Column(Modifier.fillMaxWidth().padding(26.dp), horizontalAlignment = Alignment.CenterHorizontally, verticalArrangement = Arrangement.spacedBy(8.dp)) {
                        Text(title, fontSize = 20.sp, fontWeight = FontWeight.SemiBold, color = colors.onBackground)
                        Text(body, fontSize = 14.sp, color = colors.onSurfaceVariant)
                        MbButton(stringResource(R.string.library_report_done), true, dims.buttonH, dims.buttonSp, onClick = close)
                    }
                    return@Column
                }
                val heading: @Composable (Boolean) -> Unit = { onArt ->
                    Column(Modifier.padding(horizontal = pad, vertical = if (onArt) 0.dp else if (short) 8.dp else 14.dp).padding(bottom = if (onArt) (if (short) 6.dp else 10.dp) else 0.dp)) {
                        Text(stringResource(R.string.library_report_how, r.name), fontSize = if (small) 15.sp else if (short) 16.sp else 21.sp, fontWeight = FontWeight.SemiBold, color = colors.onBackground,
                            style = if (onArt && colors.background.luminance() <= 0.5f) TextStyle(shadow = Shadow(Color.Black.copy(alpha = 0.7f), Offset(0f, 2f), 10f)) else TextStyle.Default)
                        if (!short) Text(stringResource(R.string.library_report_sub), fontSize = if (small) 11.sp else 13.sp, color = if (onArt) colors.onBackground.copy(alpha = 0.82f) else colors.onSurfaceVariant)
                    }
                }
                if (r.art != null) {
                    // the game's art across the top with the same stars drifting over it (approved prototype 11-13)
                    val surface = colors.surface
                    Box(Modifier.fillMaxWidth().height(if (short) 84.dp else if (small) 104.dp else 132.dp)) {
                        AsyncImage(model = r.art, contentDescription = null, contentScale = ContentScale.Crop, modifier = Modifier.matchParentSize())
                        Box(Modifier.matchParentSize().background(Brush.verticalGradient(0.3f to Color.Transparent, 0.72f to surface.copy(alpha = 0.75f), 1f to surface)))
                        StarCanvas(running = !SessionState.running, key = r.dir, spec = MbStarSky.POPUP, modifier = Modifier.matchParentSize())
                        Box(Modifier.align(Alignment.BottomStart)) { heading(true) }
                    }
                } else heading(false)
                Row(Modifier.fillMaxWidth().padding(horizontal = pad), horizontalArrangement = Arrangement.spacedBy(18.dp), verticalAlignment = Alignment.CenterVertically) {
                    Stat(stringResource(R.string.library_report_median), "%.0f".format(r.measured.fpsP50), short || small)
                    Stat(stringResource(R.string.library_report_played), stringResource(R.string.library_report_minutes, (r.measured.seconds / 60).toInt().coerceAtLeast(1)), short || small)
                    Stat(stringResource(R.string.library_report_stutters), r.measured.hitches.toString(), short || small)
                    Buckets(r.measured.buckets, short || small, Modifier.weight(1f))
                }
                Row(Modifier.fillMaxWidth().padding(horizontal = pad, vertical = if (short) 8.dp else 14.dp), horizontalArrangement = Arrangement.spacedBy(if (small) 4.dp else 6.dp)) {
                    for (n in 1..10) ScoreChoice(n, rating == n) { rating = n }
                }
                Text(stringResource(R.string.library_report_scale), fontSize = if (small) 11.sp else 12.5.sp, color = colors.onSurfaceVariant, modifier = Modifier.padding(start = pad, end = pad, bottom = 6.dp))
                Box(Modifier.padding(horizontal = pad)) {
                    AdbTextField(
                        value = note, onValueChange = { note = it }, label = "", keyboardType = KeyboardType.Text, imeAction = ImeAction.Done,
                        placeholder = stringResource(R.string.library_report_note_hint), compact = true, showLabel = false,
                    )
                }
                Row(Modifier.fillMaxWidth().padding(horizontal = pad - 8.dp), verticalAlignment = Alignment.CenterVertically) {
                    Checkbox(checked = attachLog, onCheckedChange = { attachLog = it })
                    Text(stringResource(R.string.library_report_attach), fontSize = 13.sp, fontWeight = FontWeight.SemiBold, color = colors.onBackground, modifier = Modifier.weight(1f))
                    MbButton(stringResource(R.string.library_report_what), false, dims.applyH, dims.applySp) { showWhat = !showWhat }
                }
                if (showWhat) Text(stringResource(R.string.library_report_info), fontSize = 12.5.sp, color = colors.onSurfaceVariant, modifier = Modifier.padding(horizontal = pad, vertical = 4.dp))
                Text(stringResource(R.string.library_report_note), fontSize = 12.5.sp, color = colors.onSurfaceVariant, modifier = Modifier.padding(horizontal = pad))
                Row(
                    Modifier.fillMaxWidth().padding(horizontal = pad, vertical = if (short) 6.dp else 12.dp),
                    horizontalArrangement = Arrangement.spacedBy(8.dp), verticalAlignment = Alignment.CenterVertically,
                ) {
                    MbButton(stringResource(R.string.library_report_never), false, dims.buttonH, dims.buttonSp) { MbLibraryPrefs(ctx).reportAsk = false; onClose() }
                    Box(Modifier.weight(1f))
                    MbButton(stringResource(R.string.library_report_not_now), false, dims.buttonH, dims.buttonSp, onClick = onClose)
                    MbButton(stringResource(R.string.library_report_send), true, dims.buttonH, dims.buttonSp, enabled = rating != null && !sending) {
                        val pick = rating ?: return@MbButton
                        sending = true
                        scope.launch {
                            result = withContext(Dispatchers.IO) { submit(ctx, r, pick, note, attachLog) }
                            sending = false
                            // with the log: saved, and the upload starts straight away with this note (its progress and code dialogs follow)
                            if (result == SendResult.WithLog) close()
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun RowStatLabel(label: String) {
    Text(label, fontSize = 11.5.sp, color = MaterialTheme.colorScheme.onSurfaceVariant, fontWeight = FontWeight.SemiBold)
}

@Composable
private fun Stat(label: String, value: String, short: Boolean) {
    Column {
        RowStatLabel(label)
        Text(value, fontSize = if (short) 16.sp else 21.sp, fontWeight = FontWeight.SemiBold, color = MaterialTheme.colorScheme.onBackground)
    }
}

/** Seconds spent in each fps band (<10, 10-20, 20-30, 30-45, 45-60, 60+): the frames files keep bands, not a timeline. */
@Composable
private fun Buckets(buckets: IntArray, short: Boolean, modifier: Modifier) {
    val pal = LocalPalette.current
    val max = (buckets.maxOrNull() ?: 0).coerceAtLeast(1)
    Canvas(modifier.height(if (short) 26.dp else 42.dp)) {
        val gap = 3.dp.toPx()
        val w = (size.width - gap * (buckets.size - 1)) / buckets.size
        buckets.forEachIndexed { i, v ->
            val h = (v.toFloat() / max) * size.height
            drawRoundRect(pal.signal.copy(alpha = 0.55f), Offset(i * (w + gap), size.height - h), Size(w, h.coerceAtLeast(2.dp.toPx())), CornerRadius(2.dp.toPx()))
        }
    }
}

@Composable
private fun androidx.compose.foundation.layout.RowScope.ScoreChoice(n: Int, on: Boolean, onClick: () -> Unit) {
    val colors = MaterialTheme.colorScheme
    val pal = LocalPalette.current
    val ink = when (com.droiddeck.launcher.mblibrary.MbMatch.scoreBand(n)) { 3 -> pal.good; 2 -> androidx.compose.ui.graphics.Color(0xFF9BE27A); 1 -> androidx.compose.ui.graphics.Color(0xFFFFC24D); 0 -> androidx.compose.ui.graphics.Color(0xFFFFA366); else -> androidx.compose.ui.graphics.Color(0xFFFF8A80) }
    val small = minOf(LocalConfiguration.current.screenWidthDp, LocalConfiguration.current.screenHeightDp) <= 480
    val src = remember { androidx.compose.foundation.interaction.MutableInteractionSource() }
    val hot = rememberHot(src)
    val shape = RoundedCornerShape(9.dp)
    Box(
        contentAlignment = Alignment.Center,
        modifier = Modifier.weight(1f).touchExtend(if (small) 32.dp else 44.dp)
            .hoverable(src).clickable(interactionSource = src, indication = null, role = androidx.compose.ui.semantics.Role.Button, onClick = onClick)
            .controllerConfirm(onClick = onClick),
    ) {
        Box(
            contentAlignment = Alignment.Center,
            modifier = Modifier.fillMaxWidth().heightIn(min = if (small) 32.dp else 44.dp).clip(shape).background(if (on) ink.copy(alpha = 0.18f) else colors.surfaceVariant)
                .glideBorder(hot, shape, pal.signal, if (on) ink else pal.line),
        ) {
            Text("$n", fontSize = if (small) 12.sp else 14.sp, fontWeight = FontWeight.SemiBold, color = if (on) ink else colors.onSurfaceVariant, maxLines = 1)
        }
    }
}

/** Into the outbox, then (without the log) sent right away when there is a network. Every failure is shown and logged. */
private fun submit(ctx: android.content.Context, r: AfterPlay, score: Int, note: String, attachLog: Boolean): SendResult {
    return try {
        val my = MbLibraryStore.device
        val device = ReportDevice(my?.deviceId, "${Build.MANUFACTURER} ${Build.MODEL}", my?.gpu ?: DeviceSupport.gpuName(ctx), my?.driver)
        val version = BuildConfig.MALIBRIDGE_VERSION.ifEmpty { BuildConfig.VERSION_NAME }
        val payload = MbReportPayload.build("", r.found.game, device, version, r.measured, score, note, protonName(ctx, r.found.profileKey), modeOf(ctx, r.dir), null, launchOptionsOf(ctx, r.found.game))
        val box = MbLibraryStore.outbox(ctx)
        val entry = box.add(payload, waitForLog = attachLog)
        // a write that failed means the report is not on disk; an unreadable old outbox (kept aside, logged) does not stop this one
        box.problem?.takeIf { it.startsWith("report outbox not saved") }?.let { throw java.io.IOException(it) }
        if (attachLog) return SendResult.WithLog
        MbLibraryStore.flushReports(ctx, sessionRunning = false)
        val now = MbLibraryStore.outbox(ctx).entries().firstOrNull { it.id == entry.id }
        MbLibraryStore.refreshReports(ctx)
        when (now?.state) {
            OutState.SENT -> SendResult.Sent
            OutState.REFUSED -> SendResult.Refused(now.lastError.orEmpty())
            else -> SendResult.Queued(now?.lastError)
        }
    } catch (e: Exception) {
        Log.w(MbSyncConfig.TAG, "after-play: report not saved", e)
        SendResult.Failed("${e.javaClass.simpleName}: ${e.message?.take(120)}")
    }
}

/** The Proton this game starts with: its own choice, else the app's default (the session just used it). */
private fun protonName(ctx: android.content.Context, profileKey: String?): String? = try {
    val protons = com.droiddeck.launcher.session.ComponentsManager.protons(ctx)
    val id = profileKey?.let { com.droiddeck.launcher.session.ProtonDefault.gameSelectedId(ctx, it, protons) }
        ?: com.droiddeck.launcher.session.ProtonDefault.selectedId(ctx, protons)
    protons.firstOrNull { it.id == id }?.name
} catch (e: Exception) {
    Log.w(MbSyncConfig.TAG, "after-play: Proton name unknown: ${e.javaClass.simpleName}")
    null
}

/**
 * The Steam game's launch options (results record them): the whole field, env words included, from Steam's own config
 * (the session has ended, so this is a file read, no wait on Steam). Other stores: none. Runs on the IO thread with submit().
 */
private fun launchOptionsOf(ctx: android.content.Context, game: ReportGame): String? {
    val appId = game.steamAppId?.takeIf { it > 0 && game.source == com.droiddeck.launcher.frontend.Library.SOURCE_STEAM } ?: return null
    return try {
        com.droiddeck.launcher.frontend.SteamLaunchOptions.current(ctx, appId)
    } catch (e: Exception) {
        Log.w(MbSyncConfig.TAG, "after-play: launch options unknown: ${e.javaClass.simpleName}")
        null
    }
}

/** The mode the session ran in (its report's first line), else the app setting. */
private fun modeOf(ctx: android.content.Context, dir: File): String? {
    val f = File(dir, "malibridge-report.md")
    val fromReport = if (f.isFile) runCatching { f.bufferedReader().use { it.readLine().orEmpty() } }.getOrNull()?.let(MbAfterPlay::modeIn) else null
    return fromReport ?: runCatching { com.droiddeck.launcher.session.SessionPrefs.vkBridgeMode(ctx) }.getOrNull()
}

/**
 * Blurs what is behind this dialog's window by [radiusDp] when [wanted] and the system allows it (Android 12+ with cross-window
 * blur enabled; off in battery saver and on some devices). Returns whether the blur is on, so the caller can dim less.
 */
@Composable
private fun rememberBlurBehind(wanted: Boolean, radiusDp: Int): Boolean {
    val view = androidx.compose.ui.platform.LocalView.current
    val density = androidx.compose.ui.platform.LocalDensity.current.density
    var on by remember { mutableStateOf(false) }
    androidx.compose.runtime.DisposableEffect(wanted, view) {
        val window = (view.parent as? androidx.compose.ui.window.DialogWindowProvider)?.window
        val listener = java.util.function.Consumer<Boolean> { enabled -> on = wanted && enabled }
        if (wanted && window != null && Build.VERSION.SDK_INT >= 31) {
            window.addFlags(android.view.WindowManager.LayoutParams.FLAG_BLUR_BEHIND)
            window.attributes = window.attributes.also { it.blurBehindRadius = (radiusDp * density).toInt() }
            runCatching { window.windowManager.addCrossWindowBlurEnabledListener(listener) }.onFailure { on = window.windowManager.isCrossWindowBlurEnabled }
        } else on = false
        onDispose {
            if (window != null && Build.VERSION.SDK_INT >= 31) runCatching { window.windowManager.removeCrossWindowBlurEnabledListener(listener) }
        }
    }
    return on
}
