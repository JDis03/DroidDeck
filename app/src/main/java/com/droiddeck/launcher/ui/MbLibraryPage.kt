package com.droiddeck.launcher.ui

import android.view.KeyEvent
import android.util.Log
import android.widget.Toast
import androidx.activity.compose.BackHandler
import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.Spring
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.Image
import androidx.compose.foundation.LocalIndication
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.focusGroup
import androidx.compose.foundation.focusable
import androidx.compose.foundation.hoverable
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.interaction.collectIsFocusedAsState
import androidx.compose.foundation.interaction.collectIsPressedAsState
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.IntrinsicSize
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.RowScope
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.lazy.grid.GridCells
import androidx.compose.foundation.lazy.grid.GridItemSpan
import androidx.compose.foundation.lazy.grid.LazyGridState
import androidx.compose.foundation.lazy.grid.LazyVerticalGrid
import androidx.compose.foundation.lazy.grid.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Close
import androidx.compose.material.icons.filled.Favorite
import androidx.compose.material.icons.filled.FavoriteBorder
import androidx.compose.material.icons.filled.GridView
import androidx.compose.material.icons.filled.FilterList
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material.icons.filled.KeyboardArrowDown
import androidx.compose.material.icons.filled.PlayArrow
import androidx.compose.material.icons.filled.Sort
import androidx.compose.material.icons.filled.ViewList
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.key
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.runtime.withFrameNanos
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.layout.layout
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.drawBehind
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.PathEffect
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.input.InputMode
import androidx.compose.ui.input.key.onPreviewKeyEvent
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.layout.boundsInRoot
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalInputModeManager
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.res.pluralStringResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.drawText
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.rememberTextMeasurer
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import coil.compose.AsyncImage
import com.droiddeck.launcher.R
import com.droiddeck.launcher.frontend.Library
import com.droiddeck.launcher.frontend.SteamLaunchOptions
import com.droiddeck.launcher.mblibrary.Badge
import com.droiddeck.launcher.mblibrary.Filter
import com.droiddeck.launcher.mblibrary.Game
import com.droiddeck.launcher.mblibrary.GameView
import com.droiddeck.launcher.mblibrary.MbFilters
import com.droiddeck.launcher.mblibrary.MbHero
import com.droiddeck.launcher.mblibrary.MbSyncChip
import com.droiddeck.launcher.mblibrary.MbLayout
import com.droiddeck.launcher.mblibrary.MbRecommend
import com.droiddeck.launcher.mblibrary.MbOneTap
import com.droiddeck.launcher.mblibrary.MbOneTapStore
import com.droiddeck.launcher.mblibrary.MbSyncConfig
import com.droiddeck.launcher.mblibrary.MbMatch
import com.droiddeck.launcher.mblibrary.MbPageState
import com.droiddeck.launcher.mblibrary.MbStatusKind
import com.droiddeck.launcher.mblibrary.MyDevice
import com.droiddeck.launcher.mblibrary.Recent
import com.droiddeck.launcher.mblibrary.Result
import com.droiddeck.launcher.mblibrary.Snapshot
import com.droiddeck.launcher.mblibrary.Sort
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

internal val MB_ACCENT = Color(0xFFF2A33A)
private val MB_ACCENT2 = Color(0xFFDB7A1E)
private val MB_ON_ACCENT = Color(0xFF1C1003)

private val ShapeCard = RoundedCornerShape(10.dp)
private val FILTERS = MbFilters.ALL_IN_ORDER

internal val LocalMbLayout = staticCompositionLocalOf { MbLayout.of(1180, 738) }

/** Sizes inside the tab: phones and handhelds (short side 480 or less) smaller, short screens smaller again. */
internal class MbDims(val small: Boolean, val compact: Boolean) {
    private fun pick(normal: Float, smallV: Float, compactV: Float = smallV) = if (compact) compactV else if (small) smallV else normal
    val titleSp = pick(22f, 17f, 14f).sp
    val countSp = pick(13f, 11.5f, 10f).sp
    val logo = pick(26f, 20f, 17f).dp
    val iconButton = pick(32f, 28f).dp
    val search = pick(40f, 28f).dp
    val headerMin = pick(44f, 34f, 28f).dp
    val pillH = pick(40f, 28f, 22f).dp
    val pillSp = pick(13f, 11.5f, 10f).sp
    val pillPadH = pick(14f, 10f, 9f).dp
    val artW = pick(30f, 26f, 20f).dp
    val artH = pick(45f, 39f, 30f).dp
    val rowNameSp = pick(14f, 12f, 11f).sp
    val rowMetaSp = pick(12f, 10.5f, 9.5f).sp
    val rowChipSp = pick(9f, 8.5f, 7.5f).sp
    val rowPadV = pick(5f, 4f, 3f).dp
    val sectionSp = pick(12f, 10f).sp
    val tileW = pick(150f, 118f, 92f).dp
    val pagePadH = pick(18f, 10f, 8f).dp
    val pagePadTop = pick(14f, 8f, 5f).dp
    val gap = pick(10f, 7f, 5f).dp
    val heroTitleSp = pick(32f, 17f, 15f).sp
    val eyebrowSp = pick(12f, 10f, 8.5f).sp
    val buttonH = pick(48f, 32f, 26f).dp
    val buttonSp = pick(15f, 11.5f, 10.5f).sp
    val applyH = pick(44f, 30f, 22f).dp
    val applySp = pick(13f, 11f, 9.5f).sp
    val headSp = pick(15f, 12.5f, 10.5f).sp
    val chipSp = pick(11f, 9.5f, 8f).sp
    val labelSp = pick(13f, 10.5f, 9f).sp
    val ratingSp = pick(23f, 15f, 13f).sp
    val scoreSp = pick(30f, 20f, 17f).sp
    val fpsSp = pick(30f, 17f, 14f).sp
    val setSp = pick(13f, 11f, 9.5f).sp
    val resultSp = pick(13f, 11.5f, 9.5f).sp
    val resultH = pick(32f, 23f, 18f).dp
    val cellPadH = pick(16f, 10f, 9f).dp
    val cellPadV = pick(13f, 7f, 5f).dp
    val meterH = pick(24f, 18f, 16f).dp
    val tileSp = pick(11f, 10f, 8.5f).sp
}

internal val LocalMbDims = staticCompositionLocalOf { MbDims(small = false, compact = false) }

/** Lays a control out at its [visible] height while its touch area (this node and what is inside) stays [target] tall. */
internal fun Modifier.touchExtend(visible: Dp, target: Dp = 40.dp): Modifier = this.then(Modifier.layout { measurable, constraints ->
    val t = target.roundToPx().coerceAtMost(if (constraints.hasBoundedHeight) maxOf(constraints.maxHeight, target.roundToPx()) else Int.MAX_VALUE)
    val p = measurable.measure(constraints.copy(minHeight = t, maxHeight = maxOf(t, constraints.maxHeight)))
    val shown = if (p.height > t) p.height else maxOf(visible.roundToPx(), constraints.minHeight)
    layout(p.width, shown) { p.place(0, (shown - p.height) / 2) }
})

/** The tab's small buttons for phones: the app's button look (gradient fill for primary) at the sizes asked for. */
@Composable
internal fun MbButton(
    text: String?, primary: Boolean, height: Dp, fontSize: androidx.compose.ui.unit.TextUnit, modifier: Modifier = Modifier, enabled: Boolean = true,
    icon: ImageVector? = null, iconTint: Color? = null, description: String? = null, onClick: () -> Unit,
) {
    val colors = MaterialTheme.colorScheme
    val pal = LocalPalette.current
    val src = remember { MutableInteractionSource() }
    val hot = rememberHot(src) && enabled
    val shape = RoundedCornerShape(if (height < 34.dp) 8.dp else 10.dp)
    Box(
        contentAlignment = Alignment.Center,
        modifier = modifier.paneItem("mb:btn:" + (text ?: description.orEmpty())).touchExtend(height)
            .hoverable(src).clickable(role = Role.Button, interactionSource = src, indication = null, enabled = enabled, onClick = onClick)
            .controllerConfirm(enabled = enabled, onClick = onClick)
            .then(if (description != null) Modifier.semantics { contentDescription = description } else Modifier),
    ) {
        Row(
            verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(5.dp),
            modifier = Modifier.heightIn(min = height).clip(shape)
                .background(if (primary && enabled) Brush.linearGradient(listOf(colors.primary, pal.primary2)) else androidx.compose.ui.graphics.SolidColor(if (!enabled) com.droiddeck.launcher.mblibrary.MbButtonLook.disabledFill(colors.onBackground) else if (hot) pal.signal.copy(alpha = 0.14f) else Color.White.copy(alpha = 0.03f)))
                .then(if (primary && enabled) Modifier else Modifier.border(1.dp, pal.line2, shape))
                .glideBorder(hot, shape, pal.signal, hotFillAlpha = 0f)
                .padding(horizontal = if (text == null) 8.dp else if (height < 34.dp) 10.dp else 12.dp),
        ) {
            if (icon != null) Icon(icon, null, tint = iconTint ?: com.droiddeck.launcher.mblibrary.MbButtonLook.ink(primary, enabled, colors.onPrimary, colors.onBackground), modifier = Modifier.size(if (height < 34.dp) 14.dp else 15.dp))
            if (text != null) Text(text, fontSize = fontSize, fontWeight = FontWeight.Medium, letterSpacing = 0.2.sp, color = com.droiddeck.launcher.mblibrary.MbButtonLook.ink(primary, enabled, colors.onPrimary, colors.onBackground), maxLines = 1)
        }
    }
}

/** The tab's own accent, orange in place of the theme's blue signal, only inside this tab and the report sheet. */
@Composable
internal fun MbAccent(content: @Composable () -> Unit) {
    val pal = LocalPalette.current
    val palette = remember(pal) { pal.withSignal(MB_ACCENT, MB_ACCENT2, MB_ON_ACCENT) }
    val colors = MaterialTheme.colorScheme
    MaterialTheme(colorScheme = colors.copy(primary = MB_ACCENT, onPrimary = MB_ON_ACCENT)) {
        CompositionLocalProvider(LocalPalette provides palette, content = content)
    }
}

private fun fmt(v: Double): String = if (v == v.toLong().toDouble()) v.toLong().toString() else "%.1f".format(v)

@Composable
private fun fpsText(r: Result): String {
    val lo = r.fpsMin ?: return "–"
    val hi = r.fpsMax ?: lo
    return if (lo == hi) (if (r.approx) stringResource(R.string.library_about, fmt(lo)) else fmt(lo)) else "${fmt(lo)}-${fmt(hi)}"
}

@Composable
private fun ratingName(r: Result): String {
    val name = r.rating ?: return if (r.fpsMin != null) stringResource(R.string.library_unrated) else "–"
    return stringResource(when (name) {
        "excellent" -> R.string.library_rating_excellent
        "very_playable" -> R.string.library_rating_very_playable
        "playable" -> R.string.library_rating_playable
        "kinda_playable" -> R.string.library_rating_kinda_playable
        "barely_runs" -> R.string.library_rating_barely_runs
        "menu_only" -> R.string.library_rating_menu_only
        else -> R.string.library_rating_doesnt_run
    })
}

private fun scoreColor(score: Int, good: Color): Color = when (MbMatch.scoreBand(score)) {
    3 -> good
    2 -> Color(0xFF9BE27A)
    1 -> Color(0xFFFFC24D)
    0 -> Color(0xFFFFA366)
    else -> Color(0xFFFF8A80)
}

/** "8/10": the number in its tone (plain on other GPUs), then a muted "/10". */
@Composable
private fun ScoreText(score: Int?, size: androidx.compose.ui.unit.TextUnit, neutral: Boolean = false, onArt: Boolean = false) {
    val colors = MaterialTheme.colorScheme
    val pal = LocalPalette.current
    if (score == null) return
    Row(verticalAlignment = Alignment.Bottom) {
        Text("$score", fontSize = size, lineHeight = size * 1.1f, fontWeight = FontWeight.SemiBold, color = if (neutral) (if (onArt) Color.White else colors.onBackground) else scoreColor(score, pal.good), maxLines = 1)
        Text("/10", fontSize = size * 0.85f, lineHeight = size * 1.1f, fontWeight = FontWeight.Medium, color = if (onArt) Color.White.copy(alpha = 0.7f) else colors.onSurfaceVariant, maxLines = 1, modifier = Modifier.padding(bottom = (size.value * 0.08f).dp))
    }
}

@Composable
private fun evidenceName(e: String): String = stringResource(when (e) {
    "verified" -> R.string.library_ev_verified
    "owner" -> R.string.library_ev_owner
    else -> R.string.library_ev_player
})

/** A row's status line in plain text: "10/10  87-124 fps"; similar GPU adds a muted label; others show only a muted label. */
@Composable
private fun RowStatus(v: GameView, size: androidx.compose.ui.unit.TextUnit, onArt: Boolean = false) {
    val muted = if (onArt) Color.White.copy(alpha = 0.75f) else MaterialTheme.colorScheme.onSurfaceVariant
    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(5.dp)) {
        when (v.badge) {
            Badge.YOURS, Badge.SIMILAR -> {
                val b = v.best
                ScoreText(MbMatch.score(b), size, onArt = onArt)
                if (b?.fpsMin != null && !b.menu) Text(stringResource(R.string.library_fps_value, fpsText(b)), fontSize = size, color = if (onArt) Color.White else muted, maxLines = 1)
                if (v.badge == Badge.SIMILAR) Text(stringResource(R.string.library_tag_similar), fontSize = size, color = muted, maxLines = 1, overflow = TextOverflow.Ellipsis)
            }
            Badge.ELSEWHERE -> Text(stringResource(R.string.library_tag_other), fontSize = size, color = muted, maxLines = 1)
            Badge.UNTESTED -> Text(stringResource(R.string.library_filter_untested), fontSize = size, color = muted, maxLines = 1)
        }
    }
}




private fun Modifier.dashedBorder(color: Color, corner: Dp, width: Dp = 1.dp): Modifier = drawBehind {
    val px = width.toPx()
    drawRoundRect(color, Offset(px / 2, px / 2), Size(size.width - px, size.height - px), CornerRadius(corner.toPx()),
        style = Stroke(px, pathEffect = PathEffect.dashPathEffect(floatArrayOf(5.dp.toPx(), 3.dp.toPx()))))
}



@Composable
internal fun MbLibraryPage(s: FrontEndState, a: FrontEndActions, onSelect: (String) -> Unit, modifier: Modifier) {
    val ctx = LocalContext.current
    val scope = rememberCoroutineScope()
    LaunchedEffect(s.sessionRunning) {
        MbLibraryStore.load(ctx, s.sessionRunning)
        // the read sync and the outbox: on a tab open, at most every 6 h, never while a game runs (nothing runs in the background)
        if (!s.sessionRunning) MbLibraryStore.sync(ctx, sessionRunning = false, force = false)
    }
    val snapshot = MbLibraryStore.snapshot
    val device = MbLibraryStore.device
    val error = MbLibraryStore.loadError
    when (MbPageState.of(snapshot, device, error)) {
        MbPageState.LOADING -> Box(modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
            Text(stringResource(R.string.library_loading), fontSize = 14.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
        }
        MbPageState.ERROR -> Box(modifier.fillMaxSize().testTag("mb-library-error"), contentAlignment = Alignment.Center) {
            Column(horizontalAlignment = Alignment.CenterHorizontally, verticalArrangement = Arrangement.spacedBy(10.dp), modifier = Modifier.padding(24.dp)) {
                Text(stringResource(R.string.library_load_failed, error ?: stringResource(R.string.library_load_no_games)), fontSize = 14.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                MbAccent { MbButton(stringResource(R.string.library_retry), true, 40.dp, 14.sp) { scope.launch { MbLibraryStore.retry(ctx, s.sessionRunning) } } }
            }
        }
        MbPageState.READY -> MbAccent { Page(s, a, onSelect, modifier, snapshot!!, device!!) }
    }
}

@Composable
private fun Page(s: FrontEndState, a: FrontEndActions, onSelect: (String) -> Unit, modifier: Modifier, snap: Snapshot, my: MyDevice) {
    val ctx = LocalContext.current
    val prefs = remember { MbLibraryPrefs(ctx) }
    // A fresh open lands on Last played (MbFilters.start), not the last saved filter; a pick holds while the page is open.
    var chosen by remember { mutableStateOf<Filter?>(null) }
    var sort by remember { mutableStateOf(prefs.sort) }
    var listMode by remember { mutableStateOf(prefs.listView) }
    var query by remember { mutableStateOf("") }
    var openId by remember { mutableStateOf<String?>(null) }
    var selectedId by remember { mutableStateOf<String?>(null) }
    val want = remember { mutableStateMapOf<String, Boolean>().apply { prefs.want.forEach { put(it, true) } } }
    val wantKeys = want.keys.toSet()
    val installed = remember(s.steamGames) { s.steamGames.filter { it.source == Library.SOURCE_STEAM && it.library != Library.ADDED }.map { it.appId }.toSet() }
    val views = remember(snap, my) { MbMatch.views(snap, my) }
    val viewById = remember(views) { views.associateBy { it.game.id } }
    val filter = chosen ?: MbFilters.start(views, installed)
    val lastPlayed = remember(s.steamGames) { s.steamGames.filter { it.source == Library.SOURCE_STEAM && it.library != Library.ADDED }.associate { it.appId to it.lastPlayed } }
    val shown = remember(views, filter, sort, query, installed, wantKeys, lastPlayed) {
        val kept = MbMatch.filter(views, filter, query, installed, wantKeys, lastPlayed)
        if (filter == Filter.RECENT) MbMatch.recentOrder(kept, lastPlayed) else MbMatch.sort(kept, sort)
    }
    val nav = MbLibraryNav.openGame
    LaunchedEffect(nav) {
        val appId = nav ?: return@LaunchedEffect
        snap.gameByAppId[appId]?.let { g ->
            if (shown.none { it.game.id == g.id }) { chosen = Filter.ALL; query = "" }
            selectedId = g.id
            openId = g.id
        }
        MbLibraryNav.openGame = null
    }
    val setFilter: (Filter) -> Unit = { chosen = it }
    val stepFilter: (Int) -> Unit = { dir -> setFilter(FILTERS[(FILTERS.indexOf(filter) + dir + FILTERS.size) % FILTERS.size]) }
    val cycleSort: () -> Unit = {
        val next = Sort.entries[(Sort.entries.indexOf(sort) + 1) % Sort.entries.size]
        sort = next; prefs.sort = next
    }
    val focusManager = androidx.compose.ui.platform.LocalFocusManager.current
    val inputMode = LocalInputModeManager.current
    val ff = LocalFrontFocus.current
    val lead = remember { FocusRequester() }
    var lastOpened by remember { mutableStateOf<String?>(null) }
    val closing = remember { booleanArrayOf(false) }
    LaunchedEffect(openId) {
        val open = openId
        if (open != null) { lastOpened = open; closing[0] = true }
        if (inputMode.inputMode != InputMode.Keyboard || ff == null) return@LaunchedEffect
        if (open != null) {
            repeat(30) { withFrameNanos { }; if (runCatching { lead.requestFocus() }.isSuccess) return@LaunchedEffect }
        } else if (closing[0]) {
            closing[0] = false
            val id = lastOpened?.let { "card:mb:$it" } ?: return@LaunchedEffect
            repeat(30) {
                withFrameNanos { }
                val req = ff.items[id]?.takeIf { (ff.attached[id] ?: 0) > 0 }
                if (req != null && runCatching { req.requestFocus() }.isSuccess) return@LaunchedEffect
            }
        }
    }
    BackHandler(enabled = openId != null) { openId = null }
    BackHandler(enabled = openId == null && query.isNotEmpty()) { query = "" }
    val grid = remember { LazyGridState() }
    val twoPaneNow = remember { booleanArrayOf(false) }
    LaunchedEffect(filter, sort, listMode) { grid.scrollToItem(0) }
    BoxWithConstraints(modifier.fillMaxSize().onPreviewKeyEvent { event ->
        val k = event.nativeKeyEvent
        if (openId != null && !twoPaneNow[0]) return@onPreviewKeyEvent false
        if (k.action != KeyEvent.ACTION_DOWN || k.repeatCount != 0) return@onPreviewKeyEvent false
        when (k.keyCode) {
            KeyEvent.KEYCODE_BUTTON_L1 -> { stepFilter(-1); true }
            KeyEvent.KEYCODE_BUTTON_R1 -> { stepFilter(1); true }
            KeyEvent.KEYCODE_BUTTON_Y -> { cycleSort(); true }
            else -> false
        }
    }.testTag("mb-library")) {
        val config = LocalConfiguration.current
        val layout = remember(config.screenWidthDp, config.screenHeightDp, maxWidth) {
            MbLayout.of(config.screenWidthDp, config.screenHeightDp, paneWidthDp = maxWidth.value.toInt())
        }
        twoPaneNow[0] = layout.twoPane
        CompositionLocalProvider(LocalMbLayout provides layout, LocalMbDims provides remember(layout) { MbDims(layout.small, layout.compact) }) {
            val selected = shown.firstOrNull { it.game.id == selectedId } ?: selectedId?.let { viewById[it] } ?: shown.firstOrNull() ?: views.first()
            val toggleWant: (String) -> Unit = { id ->
                if (want.remove(id) == null) want[id] = true
                prefs.want = want.keys.toSet()
            }
            val list: @Composable (Modifier) -> Unit = { m ->
                ListPage(
                    m, my, shown, filter, setFilter, sort, { sort = it; prefs.sort = it }, query, { query = it }, listMode,
                    { listMode = !listMode; prefs.listView = listMode }, grid, wantKeys,
                    selectedId = if (layout.twoPane) selected.game.id else null,
                    onFocusPick = { id -> if (layout.twoPane) selectedId = id },
                    onOpen = { id -> if (layout.twoPane) selectedId = id else { focusManager.clearFocus(force = true); openId = id } },
                    running = s.sessionRunning,
                )
            }
            if (layout.twoPane) Row(Modifier.fillMaxSize()) {
                list(Modifier.width(layout.listWidthDp.dp).fillMaxHeight())
                VLine()
                Box(Modifier.weight(1f).fillMaxHeight()) {
                    key(selected.game.id) { DetailPage(selected, snap, my, s, a, onSelect, lead, selected.game.id in wantKeys, onBack = null, onOpen = { selectedId = it }) { toggleWant(selected.game.id) } }
                }
            } else {
                val open = openId?.let { viewById[it] }
                if (open != null) key(open.game.id) {
                    DetailPage(open, snap, my, s, a, onSelect, lead, open.game.id in wantKeys, onBack = { openId = null }, onOpen = { openId = it }) { toggleWant(open.game.id) }
                } else list(Modifier.fillMaxSize())
            }
        }
    }
}

@OptIn(androidx.compose.foundation.layout.ExperimentalLayoutApi::class)
@Composable
private fun ListPage(
    modifier: Modifier, my: MyDevice, shown: List<GameView>, filter: Filter, setFilter: (Filter) -> Unit, sort: Sort, onSort: (Sort) -> Unit,
    query: String, onQuery: (String) -> Unit, listMode: Boolean, toggleView: () -> Unit, grid: LazyGridState, want: Set<String>,
    selectedId: String?, onFocusPick: (String) -> Unit, onOpen: (String) -> Unit, running: Boolean,
) {
    val colors = MaterialTheme.colorScheme
    val layout = LocalMbLayout.current
    val focus = LocalFrontFocus.current
    val scope = rememberCoroutineScope()
    val density = LocalDensity.current
    var columns by remember { mutableIntStateOf(1) }
    val rows = layout.twoPane || listMode
    // Items before the first game: header, filters.
    val headerItems = 2
    val tile: @Composable (GameView) -> Unit = { v ->
        val index = shown.indexOfFirst { it.game.id == v.game.id }
        val first = if (selectedId != null) v.game.id == selectedId else index == 0
        val navigation = if (focus == null) Modifier else Modifier.onPreviewKeyEvent { event ->
            val key = event.nativeKeyEvent
            val direction = when (key.keyCode) { KeyEvent.KEYCODE_DPAD_DOWN -> 1; KeyEvent.KEYCODE_DPAD_UP -> -1; else -> 0 }
            val next = storeGridNeighbor(index, shown.size, if (rows) 1 else columns, direction, 0)
            when {
                direction == 0 || index < 0 -> false
                next == null -> direction > 0
                else -> {
                    if (key.action == KeyEvent.ACTION_DOWN) {
                        val target = "card:mb:${shown[next].game.id}"
                        val targetIndex = headerItems + next
                        val visible = grid.layoutInfo.visibleItemsInfo.any { it.index == targetIndex }
                        if (!visible || (focus.attached[target] ?: 0) == 0 || runCatching { focus.items.getValue(target).requestFocus() }.isFailure) scope.launch {
                            launch { grid.revealRow(headerItems + index, targetIndex, direction, with(density) { 10.dp.toPx() }) }
                            focusWithinFrames({ focus.last == target }) { focus.items[target] ?: FocusRequester.Default }
                        }
                    }
                    true
                }
            }
        }
        if (rows) GameRow(v, v.game.id in want, first, v.game.id == selectedId, navigation, onFocusPick, onOpen)
        else GameCard(v, v.game.id in want, first, navigation, onOpen)
    }
    val dims = LocalMbDims.current
    val sidePad = if (layout.compact) 6.dp else if (layout.small) 8.dp else if (layout.twoPane) 16.dp else 14.dp
    LazyVerticalGrid(
        columns = if (rows) GridCells.Fixed(1) else GridCells.Adaptive(if (layout.small) 120.dp else LibraryCardWidth), state = grid,
        modifier = modifier.padding(horizontal = sidePad).focusGroup().onSizeChanged {
            val gap = with(density) { 10.dp.roundToPx() }
            val minimum = with(density) { LibraryCardWidth.roundToPx() }
            columns = if (rows) 1 else ((it.width + gap) / (minimum + gap)).coerceAtLeast(1)
        },
        horizontalArrangement = Arrangement.spacedBy(10.dp), verticalArrangement = Arrangement.spacedBy(if (rows) 2.dp else 10.dp),
        contentPadding = PaddingValues(top = if (layout.short) 6.dp else 12.dp, bottom = 16.dp),
    ) {
        item(key = "header", span = { GridItemSpan(maxLineSpan) }) {
            Rise(0) { Header(shown.size, sort, onSort, query, onQuery, listMode, toggleView) }
        }
        // No "N games · device" line; Last played + All as pills, the other filters in one menu, and the sync status
        // as one chip that checks when tapped, all in one row (two lines where the list is narrow).
        item(key = "filters", span = { GridItemSpan(maxLineSpan) }) {
            Rise(1) {
                val gap = if (layout.small) 5.dp else 8.dp
                val pills: @Composable () -> Unit = {
                    for (f in MbFilters.PILLS) MbPill(filterLabel(f), f == filter) { setFilter(f) }
                }
                val rest: @Composable () -> Unit = {
                    FilterMenu(filter, setFilter)
                    SyncChip(running)
                }
                Column(Modifier.fillMaxWidth().padding(top = 2.dp, bottom = 4.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                    if (layout.filterRowLines == 1) androidx.compose.foundation.layout.FlowRow(horizontalArrangement = Arrangement.spacedBy(gap), verticalArrangement = Arrangement.spacedBy(6.dp)) { pills(); rest() }
                    else {
                        // Pixel 10 Pro XL (landscape list pane): a plain Row squeezed the pills, and a pill whose touch
                        // size is larger than what is left is centred over its neighbour, so labels drew on top of each other
                        // ("In my library" over "Check now"). Each line now scrolls sideways, so every pill keeps its own width.
                        Row(Modifier.fillMaxWidth().horizontalScroll(rememberScrollState()), horizontalArrangement = Arrangement.spacedBy(gap), verticalAlignment = Alignment.CenterVertically) { pills() }
                        Row(Modifier.fillMaxWidth().horizontalScroll(rememberScrollState()), horizontalArrangement = Arrangement.spacedBy(gap), verticalAlignment = Alignment.CenterVertically) { rest() }
                    }
                    SyncNotes()
                }
            }
        }
        if (shown.isEmpty()) item(key = "empty", span = { GridItemSpan(maxLineSpan) }) {
            Box(Modifier.padding(vertical = 32.dp).fillMaxWidth(), contentAlignment = Alignment.Center) {
                Text(stringResource(R.string.library_empty), fontSize = 13.sp, color = colors.onSurfaceVariant)
            }
        }
        items(shown, key = { "game:" + it.game.id }, contentType = { "game" }) { tile(it) }
    }
}

/** One chip for the sync: "Updated today" / "Offline: results from …" / "Couldn't update (…)" / "Using the results in this version (…)"; a tap checks now. */
@Composable
private fun SyncChip(running: Boolean) {
    val ctx = LocalContext.current
    val colors = MaterialTheme.colorScheme
    val pal = LocalPalette.current
    val dims = LocalMbDims.current
    val scope = rememberCoroutineScope()
    val st = MbLibraryStore.status
    val chip = MbSyncChip.of(MbLibraryStore.checking, st?.kind, running)
    val text = when (chip.shows) {
        MbSyncChip.Shows.NOTHING -> return
        MbSyncChip.Shows.CHECKING -> stringResource(R.string.library_sync_checking)
        MbSyncChip.Shows.STATUS -> when (st!!.kind) {
            MbStatusKind.UPDATED -> if (android.text.format.DateUtils.isToday(st.okAt)) stringResource(R.string.library_sync_updated_today)
                else stringResource(R.string.library_sync_updated, dayText(st.okAt))
            MbStatusKind.OFFLINE -> stringResource(R.string.library_sync_offline, st.dataDate)
            MbStatusKind.FAILED -> stringResource(R.string.library_sync_failed, st.detail.orEmpty(), st.dataDate)
            MbStatusKind.BUNDLED -> stringResource(R.string.library_sync_bundled, st.dataDate)
            MbStatusKind.NEWER_APP -> stringResource(R.string.library_sync_newer_app)
        }
    }
    val check = { if (chip.tappable) { scope.launch { MbLibraryStore.sync(ctx, sessionRunning = false, force = true) }; Unit } }
    val src = remember { MutableInteractionSource() }
    val hot = rememberHot(src) && chip.tappable
    val shape = RoundedCornerShape(99.dp)
    val ink = if (chip.warn) pal.vMeh else colors.onSurfaceVariant
    Box(
        contentAlignment = Alignment.Center,
        modifier = Modifier.paneItem("mb:sync").testTag("mb-sync-line").touchExtend(dims.pillH).widthIn(max = if (dims.small) 210.dp else 300.dp)
            .hoverable(src).clickable(interactionSource = src, indication = null, enabled = chip.tappable, role = Role.Button,
                onClickLabel = stringResource(R.string.library_sync_check_now), onClick = check)
            .controllerConfirm(onClick = check),
    ) {
        Row(
            verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(5.dp),
            modifier = Modifier.heightIn(min = dims.pillH).clip(shape).background(colors.surface)
                .glideBorder(hot, shape, pal.signal, pal.line).padding(horizontal = dims.pillPadH),
        ) {
            if (chip.tappable) Icon(Icons.Filled.Refresh, null, tint = ink, modifier = Modifier.size(if (dims.small) 12.dp else 15.dp))
            Text(text, fontSize = dims.pillSp, color = ink, maxLines = 1, overflow = TextOverflow.Ellipsis)
        }
    }
}

/** The outbox lines under the filter row: reports waiting to be sent, reports the server removed. */
@Composable
private fun SyncNotes() {
    val ctx = LocalContext.current
    val colors = MaterialTheme.colorScheme
    val layout = LocalMbLayout.current
    val dims = LocalMbDims.current
    val scope = rememberCoroutineScope()
    val sp = if (layout.small) 10.5.sp else 12.sp
    val waiting = MbLibraryStore.reportsWaiting
    if (waiting > 0) Text(pluralStringResource(R.plurals.library_reports_waiting, waiting, waiting), fontSize = sp, color = colors.onSurfaceVariant, maxLines = 1, overflow = TextOverflow.Ellipsis, modifier = Modifier.padding(start = 2.dp))
    val dropped = MbLibraryStore.reportsDropped
    if (dropped > 0) Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp), modifier = Modifier.padding(start = 2.dp)) {
        Text(pluralStringResource(R.plurals.library_reports_dropped, dropped, dropped), fontSize = sp, color = LocalPalette.current.vMeh, maxLines = 2, overflow = TextOverflow.Ellipsis, modifier = Modifier.weight(1f, fill = false))
        MbButton(stringResource(R.string.library_report_done), false, dims.applyH, dims.applySp) { scope.launch(Dispatchers.IO) { MbLibraryStore.clearDropped(ctx) } }
    }
}

/** The other filters (Installed, Runs on yours, 60+ fps, Not tested, Want to try) in one menu; shows the chosen one when it is from here. */
@Composable
private fun FilterMenu(filter: Filter, onFilter: (Filter) -> Unit) {
    val pal = LocalPalette.current
    val title = stringResource(R.string.library_filter_more)
    var at by remember { mutableStateOf<Rect?>(null) }
    val chosen = MbFilters.inMenu(filter)
    val labels = MbFilters.MENU.map { filterLabel(it) }
    Box(Modifier.onGloballyPositioned { at = it.boundsInRoot() }) {
        MbPill(if (chosen) filterLabel(filter) else title, chosen, heart = filter == Filter.WANT, menu = true) {
            val from = at ?: return@MbPill
            Steps.ask(StepAsk(
                anchor = from, side = StepSide.Left, accent = pal.signal, pillCorner = 8.dp, items = MbFilters.MENU.size,
                handle = { Icon(Icons.Filled.FilterList, null, tint = pal.signal, modifier = Modifier.size(18.dp)) },
            ) {
                StepTitle(title)
                StepList {
                    MbFilters.MENU.forEachIndexed { i, option ->
                        StepChoice(
                            labels[i], selected = option == filter, enabled = open,
                            modifier = Modifier.fillMaxWidth().stepItem(i).then(if (option == filter || (!chosen && i == 0)) Modifier.focusRequester(first) else Modifier),
                        ) {
                            onFilter(option)
                            Steps.fold()
                        }
                    }
                }
            })
        }
    }
}

private fun dayText(at: Long): String = java.text.DateFormat.getDateInstance(java.text.DateFormat.MEDIUM).format(java.util.Date(at))

@Composable
private fun Header(count: Int, sort: Sort, onSort: (Sort) -> Unit, query: String, onQuery: (String) -> Unit, listMode: Boolean, toggleView: () -> Unit) {
    val colors = MaterialTheme.colorScheme
    val layout = LocalMbLayout.current
    val dims = LocalMbDims.current
    var searching by remember { mutableStateOf(query.isNotEmpty()) }
    val closeSearch = { searching = false; if (query.isNotEmpty()) onQuery("") }
    BackHandler(enabled = searching) { closeSearch() }
    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(6.dp), modifier = Modifier.fillMaxWidth().heightIn(min = dims.headerMin)) {
        if (searching) {
            Box(Modifier.weight(1f)) {
                AdbTextField(
                    value = query, onValueChange = onQuery, label = "", keyboardType = androidx.compose.ui.text.input.KeyboardType.Text, imeAction = androidx.compose.ui.text.input.ImeAction.Search,
                    placeholder = stringResource(R.string.library_search), compact = true, showLabel = false, focusOnShow = true,
                )
            }
            SmallIconButton(Icons.Filled.Close, stringResource(R.string.common_close), tint = colors.onSurfaceVariant, onClick = closeSearch)
        } else {
            Image(painterResource(R.drawable.ic_malibridge_logo), null, Modifier.size(dims.logo))
            Text(stringResource(R.string.rail_library), fontSize = dims.titleSp, fontWeight = FontWeight.SemiBold, color = colors.onBackground, maxLines = 1, softWrap = false)
            Spacer(Modifier.weight(1f))
            SearchIcon(stringResource(R.string.stores_search_open), size = dims.search) { searching = true }
        }
        SortMenu(sort, onSort, dims.iconButton)
        if (!layout.twoPane) HeaderIconButton(stringResource(if (listMode) R.string.stores_view_cards else R.string.stores_view_list), if (listMode) Icons.Filled.GridView else Icons.Filled.ViewList, "view", dims.iconButton, toggleView)
    }
}

@Composable
private fun SortMenu(sort: Sort, onSort: (Sort) -> Unit, size: Dp) {
    val pal = LocalPalette.current
    val title = stringResource(R.string.library_sort)
    var at by remember { mutableStateOf<Rect?>(null) }
    Box(Modifier.onGloballyPositioned { at = it.boundsInRoot() }) {
        HeaderIconButton(title, Icons.Filled.Sort, "mb-sort", size) {
            val from = at ?: return@HeaderIconButton
            Steps.ask(StepAsk(
                anchor = from, side = StepSide.Left, accent = pal.signal, pillCorner = 8.dp, items = Sort.entries.size,
                handle = { Icon(Icons.Filled.Sort, null, tint = pal.signal, modifier = Modifier.size(18.dp)) },
            ) {
                StepTitle(title)
                StepList {
                    Sort.entries.forEachIndexed { i, option ->
                        StepChoice(
                            sortLabel(option), selected = option == sort, enabled = open,
                            modifier = Modifier.fillMaxWidth().stepItem(i).then(if (option == sort) Modifier.focusRequester(first) else Modifier),
                        ) {
                            onSort(option)
                            Steps.fold()
                        }
                    }
                }
            })
        }
    }
}

@Composable
private fun filterLabel(f: Filter): String = stringResource(when (f) {
    Filter.RECENT -> R.string.library_filter_recent
    Filter.ALL -> R.string.library_filter_all
    Filter.MINE -> R.string.library_filter_mine
    Filter.WORKS -> R.string.library_filter_works
    Filter.F60 -> R.string.library_filter_f60
    Filter.UNTESTED -> R.string.library_filter_untested
    Filter.WANT -> R.string.library_filter_want
})

@Composable
private fun sortLabel(s: Sort): String = stringResource(when (s) {
    Sort.BEST -> R.string.library_sort_best
    Sort.FPS -> R.string.library_sort_fps
    Sort.NEW -> R.string.library_sort_new
    Sort.MOST -> R.string.library_sort_most
    Sort.AZ -> R.string.library_sort_az
})

/** The Library page's filter pill (40 high, 13 bold, selected = 16% accent with an accent border), smaller on phones. */
@Composable
internal fun MbPill(label: String, on: Boolean, heart: Boolean = false, menu: Boolean = false, onClick: () -> Unit) {
    val colors = MaterialTheme.colorScheme
    val pal = LocalPalette.current
    val dims = LocalMbDims.current
    val src = remember { MutableInteractionSource() }
    val hot = rememberHot(src)
    val shape = RoundedCornerShape(99.dp)
    Box(
        contentAlignment = Alignment.Center,
        modifier = Modifier.paneItem("mb:chip:$label").testTag("mb-pill-$label").touchExtend(dims.pillH)
            .hoverable(src).clickable(interactionSource = src, indication = null, role = Role.Tab, onClick = onClick)
            .controllerConfirm(onClick = onClick),
    ) {
        Row(
            verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(5.dp),
            modifier = Modifier.heightIn(min = dims.pillH).clip(shape)
                .background(if (on) pal.signal.copy(alpha = 0.16f) else colors.surface)
                .glideBorder(hot, shape, pal.signal, if (on) pal.signal else pal.line)
                .padding(horizontal = dims.pillPadH),
        ) {
            if (heart) Icon(Icons.Filled.Favorite, null, tint = pal.signal, modifier = Modifier.size(if (dims.small) 12.dp else 15.dp))
            Text(label, fontSize = dims.pillSp, fontWeight = FontWeight.SemiBold, color = if (on || hot) colors.onBackground else colors.onSurfaceVariant, maxLines = 1)
            if (menu) Icon(Icons.Filled.KeyboardArrowDown, null, tint = colors.onSurfaceVariant, modifier = Modifier.size(if (dims.small) 13.dp else 16.dp))
        }
    }
}

@Composable
private fun GameCard(v: GameView, want: Boolean, first: Boolean, navigation: Modifier, onOpen: (String) -> Unit) {
    val pal = LocalPalette.current
    val src = remember { MutableInteractionSource() }
    val hot = rememberHot(src)
    val pressed by src.collectIsPressedAsState()
    val scale by animateFloatAsState(if (pressed) 0.985f else 1f, Motion.sp(0.5f, Spring.StiffnessMedium), label = "mbTile")
    val open = { onOpen(v.game.id) }
    Column(
        modifier = Modifier.fillMaxWidth().then(navigation).paneItem("card:mb:${v.game.id}").then(if (first) Modifier.firstTile().paneEntry() else Modifier)
            .graphicsLayer { scaleX = scale; scaleY = scale }.clip(ShapeCard).glideBorder(hot, ShapeCard, pal.signal, pal.line)
            .hoverable(src).clickable(role = Role.Button, interactionSource = src, indication = LocalIndication.current, onClick = open)
            .controllerConfirm(onClick = open),
    ) {
        ArtCard(
            v.game.name, v.game.hero, v.game.capsule, null, hot, false, null,
            badge = {
                if (want) Icon(Icons.Filled.Favorite, stringResource(R.string.library_wanted), tint = pal.signal, modifier = Modifier.align(Alignment.TopEnd).padding(5.dp).size(16.dp))
            },
        ) { RowStatus(v, 11.sp, onArt = true) }
    }
}

@Composable
private fun GameRow(v: GameView, want: Boolean, first: Boolean, selected: Boolean, navigation: Modifier, onFocusPick: (String) -> Unit, onOpen: (String) -> Unit) {
    val colors = MaterialTheme.colorScheme
    val pal = LocalPalette.current
    val src = remember { MutableInteractionSource() }
    val hot = rememberHot(src)
    val focused by src.collectIsFocusedAsState()
    LaunchedEffect(focused) { if (focused) onFocusPick(v.game.id) }
    val open = { onOpen(v.game.id) }
    val dims = LocalMbDims.current
    Row(
        verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(if (dims.small) 8.dp else 10.dp),
        modifier = Modifier.fillMaxWidth().then(navigation).paneItem("card:mb:${v.game.id}").then(if (first) Modifier.firstTile().paneEntry() else Modifier)
            .clip(ShapeCard).background(if (selected) pal.signal.copy(alpha = 0.14f) else Color.Transparent).glideBorder(hot, ShapeCard, pal.signal)
            .hoverable(src).clickable(role = Role.Button, interactionSource = src, indication = LocalIndication.current, onClick = open)
            .controllerConfirm(onClick = open).padding(horizontal = 6.dp, vertical = dims.rowPadV),
    ) {
        Box(Modifier.size(width = dims.artW, height = dims.artH).clip(RoundedCornerShape(5.dp)).background(artBrush(hueOf(v.game.name)))) {
            AsyncImage(model = v.game.capsule ?: v.game.hero, contentDescription = null, contentScale = ContentScale.Crop, modifier = Modifier.matchParentSize())
        }
        Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(3.dp)) {
            Text(v.game.name, fontSize = dims.rowNameSp, fontWeight = FontWeight.Medium, color = colors.onBackground, maxLines = 1, overflow = TextOverflow.Ellipsis)
            RowStatus(v, dims.rowMetaSp)
        }
        if (want) Icon(Icons.Filled.Favorite, stringResource(R.string.library_wanted), tint = pal.signal, modifier = Modifier.size(if (dims.small) 13.dp else 16.dp))
    }
}

@Composable
private fun RecentCard(r: Recent, snap: Snapshot, my: MyDevice, onOpen: (String) -> Unit) {
    val game = r.appId?.let { snap.gameByAppId[it] }
    val pal = LocalPalette.current
    val dims = LocalMbDims.current
    val src = remember { MutableInteractionSource() }
    val hot = rememberHot(src)
    val fps = r.fpsLo?.let { lo -> r.fpsHi?.takeIf { it != lo }?.let { "${fmt(lo)}-${fmt(it)}" } ?: fmt(lo) } ?: "–"
    val open = { if (game != null) onOpen(game.id) }
    val sp = dims.tileSp
    // Two lines over the art: the name, then "GPU · fps". Tall enough for both at every size.
    val lineH = sp * 1.25f
    val minH = with(LocalDensity.current) { (lineH.toDp() * 2) + 14.dp }
    Box(
        Modifier.width(dims.tileW).height(maxOf(dims.tileW * 9f / 16f, minH))
            .paneItem("mb:recent:${r.game}").clip(ShapeCard).background(artBrush(hueOf(r.game))).glideBorder(hot, ShapeCard, pal.signal, pal.line)
            .hoverable(src).clickable(role = Role.Button, interactionSource = src, indication = LocalIndication.current, enabled = game != null, onClick = open)
            .controllerConfirm(enabled = game != null, onClick = open),
    ) {
        if (game?.hero != null || game?.capsule != null) AsyncImage(model = game.hero ?: game.capsule, contentDescription = null, contentScale = ContentScale.Crop, modifier = Modifier.matchParentSize())
        Column(
            Modifier.align(Alignment.BottomStart).fillMaxWidth()
                .background(Brush.verticalGradient(0f to Color.Transparent, 0.45f to Color.Black.copy(alpha = 0.72f), 1f to Color.Black.copy(alpha = 0.9f)))
                .padding(start = 6.dp, end = 6.dp, top = 8.dp, bottom = 4.dp),
        ) {
            Text(r.game, fontSize = sp, lineHeight = lineH, fontWeight = FontWeight.Medium, color = Color.White, maxLines = 1, overflow = TextOverflow.Ellipsis)
            Text(listOfNotNull(r.family, stringResource(R.string.library_fps_value, fps)).joinToString(" · "), fontSize = sp, lineHeight = lineH, color = Color.White.copy(alpha = 0.8f), maxLines = 1, overflow = TextOverflow.Ellipsis)
        }
    }
}

@Composable
private fun DetailPage(v: GameView, snap: Snapshot, my: MyDevice, s: FrontEndState, a: FrontEndActions, onSelect: (String) -> Unit, lead: FocusRequester, wanted: Boolean, onBack: (() -> Unit)?, onOpen: (String) -> Unit, toggleWant: () -> Unit) {
    val game = v.game
    val layout = LocalMbLayout.current
    val colors = MaterialTheme.colorScheme
    val pal = LocalPalette.current
    val steamGame = s.steamGames.firstOrNull { game.appId != null && it.appId == game.appId && it.source == Library.SOURCE_STEAM && it.library != Library.ADDED }
    val scroll = rememberScrollState()
    val padH = if (layout.tier == 2) 12.dp else 18.dp
    val dims = LocalMbDims.current
    val state = when {
        steamGame == null -> stringResource(R.string.stores_section_not_installed)
        else -> playedSpan(steamGame.lastPlayed)?.replaceFirstChar { it.uppercase() } ?: stringResource(R.string.games_never_played)
    }
    val wantLabel = stringResource(if (wanted) R.string.library_wanted else R.string.library_want)
    val heart = if (wanted) Icons.Filled.Favorite else Icons.Filled.FavoriteBorder
    val actions: @Composable () -> Unit = {
        if (game.appId != null) {
            if (dims.small) {
                if (steamGame != null) MbButton(stringResource(R.string.stores_play), true, dims.buttonH, dims.buttonSp, Modifier.focusRequester(lead), enabled = !s.busy, icon = Icons.Filled.PlayArrow) { a.onSteamGame(steamGame) }
                else MbButton(stringResource(R.string.library_open_steam), true, dims.buttonH, dims.buttonSp, Modifier.focusRequester(lead), enabled = !s.sessionRunning) { a.onSteamUrl("steam://store/${game.appId}") }
            } else if (steamGame != null) {
                PrimaryButton(stringResource(R.string.stores_play), enabled = !s.busy, main = true, icon = Icons.Filled.PlayArrow, modifier = Modifier.focusRequester(lead)) { a.onSteamGame(steamGame) }
                SecondaryButton(stringResource(R.string.library_launch_settings), modifier = Modifier.paneItem("mb:launch")) { onSelect("app:${game.appId}") }
            } else PrimaryButton(stringResource(R.string.library_open_steam), enabled = !s.sessionRunning, main = true, modifier = Modifier.focusRequester(lead)) { a.onSteamUrl("steam://store/${game.appId}") }
        }
        if (dims.small) MbButton(if (dims.compact) null else wantLabel, false, dims.buttonH, dims.buttonSp, icon = heart, iconTint = if (wanted) pal.signal else null, description = wantLabel, onClick = toggleWant)
        else SecondaryButton(wantLabel, modifier = Modifier.paneItem("mb:want"), icon = heart, iconTint = if (wanted) pal.signal else null, onClick = toggleWant)
    }
    val weak = rememberWeakTier()
    val scope = rememberCoroutineScope()
    val density = LocalDensity.current
    BoxWithConstraints(Modifier.fillMaxSize()) {
        val paneW = maxWidth.value.takeIf { it.isFinite() }?.toInt() ?: 900
        val paneH = maxHeight.value.takeIf { it.isFinite() }?.toInt() ?: 600
        val hero = remember(paneW, paneH, dims.compact, weak) { MbHero.of(paneW, paneH, dims.compact, weak) }
        Column(Modifier.fillMaxSize().verticalScroll(scroll)) {
            // The art fills the top of the page at full strength (only a dark fade at its foot); title and buttons sit there; the
            // results card starts below it (approved prototype 11-13).
            MbHeroArt(game, hero, paneW, onCue = { scope.launch { scroll.animateScrollTo(with(density) { hero.cardTopDp.dp.roundToPx() }) } }) {
                if (onBack != null) Rise(0) { Box(Modifier.glass(CircleShape)) { BackLink(stringResource(R.string.rail_library), compact = true, onClick = onBack) } }
                else Spacer(Modifier.height(1.dp))
                Rise(1) {
                    val eyebrow: @Composable () -> Unit = {
                        Text(state, fontSize = dims.eyebrowSp, color = colors.onBackground.copy(alpha = 0.85f), maxLines = 1, overflow = TextOverflow.Ellipsis, style = heroShadow())
                    }
                    val title: @Composable () -> Unit = {
                        Text(game.name, fontSize = dims.heroTitleSp, lineHeight = dims.heroTitleSp * 1.15f, fontWeight = FontWeight.SemiBold, color = colors.onBackground, maxLines = 2, overflow = TextOverflow.Ellipsis, style = heroShadow())
                    }
                    if (dims.compact) Row(verticalAlignment = Alignment.Bottom, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(1.dp)) { eyebrow(); title() }
                        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(6.dp)) { actions() }
                    } else Column(verticalArrangement = Arrangement.spacedBy(if (dims.small) 3.dp else 5.dp)) {
                        eyebrow()
                        title()
                        Spacer(Modifier.height(if (dims.small) 2.dp else 4.dp))
                        if (dims.small) Row(horizontalArrangement = Arrangement.spacedBy(6.dp), verticalAlignment = Alignment.CenterVertically) { actions() } else Actions { actions() }
                    }
                }
            }
            Column(
                Modifier.fillMaxWidth().padding(start = dims.pagePadH, end = dims.pagePadH, top = dims.gap, bottom = if (dims.small) 10.dp else 20.dp),
                verticalArrangement = Arrangement.spacedBy(dims.gap),
            ) {
                Rise(2) { ResultCard(v, snap, my, s, steamGame, a) }
                if (snap.recent.isNotEmpty()) Rise(3) {
                    Column {
                        SectionTitle(stringResource(R.string.library_recent), null, fontSize = dims.sectionSp, top = if (dims.compact) 4.dp else if (dims.small) 6.dp else 14.dp, bottom = if (dims.small) 5.dp else 8.dp)
                        Row(Modifier.fillMaxWidth().horizontalScroll(rememberScrollState()), horizontalArrangement = Arrangement.spacedBy(if (dims.small) 7.dp else 10.dp)) {
                            snap.recent.take(8).forEach { r -> RecentCard(r, snap, my, onOpen) }
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun heroShadow(): TextStyle =
    if (MaterialTheme.colorScheme.background.luminance() > 0.5f) TextStyle.Default
    else TextStyle(shadow = androidx.compose.ui.graphics.Shadow(Color.Black.copy(alpha = 0.6f), Offset(0f, 2f), 14f))

/**
 * The game page's art band: [MbHero.artDp] tall, the art cropped to fill it at full strength, a light shade at the top for the
 * back button and a fade into the page at the foot for the title. [content]: the top row and the foot (spaced apart).
 * Weak devices: a smaller band and the art decoded at half its shown size.
 */
@Composable
private fun MbHeroArt(game: Game, hero: MbHero, paneWidthDp: Int, onCue: () -> Unit, content: @Composable ColumnScope.() -> Unit) {
    val colors = MaterialTheme.colorScheme
    val dims = LocalMbDims.current
    val ctx = LocalContext.current
    val density = LocalDensity.current.density
    val art = game.hero ?: game.capsule
    val bg = colors.background
    Box(Modifier.fillMaxWidth().height(hero.artDp.dp)) {
        if (art != null) {
            val model = remember(art, hero.decodeScale, paneWidthDp, hero.artDp) {
                if (hero.decodeScale >= 1f) art
                else coil.request.ImageRequest.Builder(ctx).data(art)
                    .size((paneWidthDp * density * hero.decodeScale).toInt().coerceAtLeast(1), (hero.artDp * density * hero.decodeScale).toInt().coerceAtLeast(1))
                    .build()
            }
            AsyncImage(model = model, contentDescription = null, contentScale = ContentScale.Crop, alignment = androidx.compose.ui.BiasAlignment(0f, -0.3f), modifier = Modifier.matchParentSize())
        } else Box(Modifier.matchParentSize().background(artBrush(hueOf(game.name))))
        Box(
            Modifier.matchParentSize().background(
                Brush.verticalGradient(
                    0f to bg.copy(alpha = 0.35f), 0.22f to Color.Transparent, 0.52f to Color.Transparent, 0.86f to bg.copy(alpha = 0.82f), 1f to bg,
                ),
            ),
        )
        Column(
            Modifier.matchParentSize().padding(start = dims.pagePadH, end = dims.pagePadH, top = dims.pagePadTop, bottom = if (hero.cue) (if (dims.small) 18.dp else 24.dp) else 12.dp),
            verticalArrangement = Arrangement.SpaceBetween, content = content,
        )
        if (hero.cue) {
            val ink = colors.onBackground.copy(alpha = 0.72f)
            Row(
                Modifier.align(Alignment.BottomCenter).padding(bottom = 2.dp).clickable(onClick = onCue).padding(horizontal = 10.dp, vertical = 2.dp),
                verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(2.dp),
            ) {
                Text(stringResource(R.string.library_results_below), fontSize = if (dims.small) 9.5.sp else 11.sp, color = ink, letterSpacing = 0.4.sp, maxLines = 1)
                Icon(Icons.Filled.KeyboardArrowDown, null, tint = ink, modifier = Modifier.size(if (dims.small) 12.dp else 14.dp))
            }
        }
    }
}

@Composable
private fun ResultCard(v: GameView, snap: Snapshot, my: MyDevice, s: FrontEndState, steamGame: Library.SteamGame?, a: FrontEndActions) {
    val colors = MaterialTheme.colorScheme
    val pal = LocalPalette.current
    val layout = LocalMbLayout.current
    val src = remember { MutableInteractionSource() }
    val focused by src.collectIsFocusedAsState()
    val yours = v.badge == Badge.YOURS
    val modifier = Modifier.fillMaxWidth().clip(Shape16).background(Color(0xFF0E0F16).copy(alpha = 0.72f))
        .then(if (yours) Modifier.border(1.5.dp, pal.line2, Shape16) else Modifier.dashedBorder(Color(0xFF4B5360), 16.dp, 1.5.dp))
        .amberRing(16.dp, focused)
        .focusable(interactionSource = src)
        .paneItem("mb:card")
    Box(modifier) {
        StarCanvas(running = !s.sessionRunning, key = v.game.id, modifier = Modifier.matchParentSize())
        if (v.badge == Badge.UNTESTED) {
            Column(Modifier.padding(16.dp).fillMaxWidth(), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                Text(stringResource(R.string.library_not_tested_on, my.gpu ?: my.name), fontSize = if (LocalMbDims.current.small) 12.5.sp else 16.sp, fontWeight = FontWeight.SemiBold, color = colors.onBackground)
                Text(stringResource(R.string.library_be_first), fontSize = LocalMbDims.current.setSp, color = colors.onSurfaceVariant)
            }
            return@Box
        }
        val best = v.best!!
        val elsewhere = v.badge == Badge.ELSEWHERE
        val dims = LocalMbDims.current
        Column {
            Row(
                verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(if (dims.small) 6.dp else 8.dp),
                modifier = Modifier.fillMaxWidth().padding(horizontal = dims.cellPadH, vertical = if (dims.compact) 4.dp else if (dims.small) 6.dp else 11.dp),
            ) {
                Image(painterResource(R.drawable.ic_malibridge_logo), null, Modifier.size(if (dims.small) 15.dp else 20.dp))
                Text(when (v.badge) {
                    Badge.YOURS -> stringResource(R.string.library_on_yours)
                    Badge.SIMILAR -> stringResource(R.string.library_on_similar)
                    else -> stringResource(R.string.library_not_tested_on, my.gpu ?: my.name)
                }, fontSize = dims.headSp, fontWeight = FontWeight.Bold, color = colors.onBackground, maxLines = 1, overflow = TextOverflow.Ellipsis, modifier = Modifier.weight(1f, fill = false))
                Text(listOfNotNull(my.gpu, pluralStringResource(R.plurals.library_results, v.count, v.count)).joinToString(" · "), fontSize = if (dims.small) 10.5.sp else 12.sp, color = colors.onSurfaceVariant, maxLines = 1, overflow = TextOverflow.Ellipsis)
            }
            HLine()
            CardMain(v, best, elsewhere, s, steamGame, my, a)
            HLine()
            Column(Modifier.padding(horizontal = dims.cellPadH, vertical = if (dims.small) 2.dp else 4.dp)) { v.listed.take(3).forEach { ResultRow(it, snap) } }
            if (best.note.isNotBlank() && !layout.short) Text(best.note, fontSize = if (dims.small) 11.sp else 13.sp, color = colors.onSurfaceVariant, modifier = Modifier.padding(start = 16.dp, end = 16.dp, bottom = 11.dp), maxLines = 3, overflow = TextOverflow.Ellipsis)
        }
    }
}

@Composable private fun HLine() = Box(Modifier.fillMaxWidth().height(1.dp).background(LocalPalette.current.line))
@Composable private fun VLine() = Box(Modifier.width(1.dp).fillMaxHeight().background(LocalPalette.current.line))
@Composable private fun CellLabel(t: String) = Text(t, fontSize = LocalMbDims.current.labelSp, color = MaterialTheme.colorScheme.onSurfaceVariant)
@Composable private fun Note2(t: String) = Text(t, fontSize = LocalMbDims.current.setSp, lineHeight = LocalMbDims.current.setSp * 1.25f, color = MaterialTheme.colorScheme.onSurfaceVariant, maxLines = if (LocalMbDims.current.compact) 3 else Int.MAX_VALUE, overflow = TextOverflow.Ellipsis)

@Composable
private fun CardMain(v: GameView, best: Result, elsewhere: Boolean, s: FrontEndState, steamGame: Library.SteamGame?, my: MyDevice, a: FrontEndActions) {
    val colors = MaterialTheme.colorScheme
    val layout = LocalMbLayout.current
    val ink = if (elsewhere) colors.onSurfaceVariant else scoreColor(MbMatch.score(best) ?: 1, LocalPalette.current.good)
    val dims = LocalMbDims.current
    val pal = LocalPalette.current
    val ratingCell: @Composable ColumnScope.() -> Unit = {
        CellLabel(stringResource(if (elsewhere) R.string.library_best_other else R.string.library_rating))
        val sc = MbMatch.score(best)
        if (sc != null) ScoreText(sc, dims.scoreSp, neutral = elsewhere)
        else Text(ratingName(best), fontSize = dims.ratingSp, fontWeight = FontWeight.SemiBold, color = colors.onBackground, maxLines = 2)
        Text(evidenceName(best.evidence), fontSize = dims.setSp, color = colors.onSurfaceVariant, maxLines = 1)
        when (v.badge) {
            Badge.SIMILAR -> Note2(stringResource(R.string.library_line_similar))
            Badge.ELSEWHERE -> Note2(stringResource(R.string.library_line_else, my.gpu ?: my.name))
            else -> {}
        }
        v.closest?.let { c -> Note2(stringResource(R.string.library_closest_numbers, v.closestName ?: "", listOfNotNull(MbMatch.score(c)?.let { "$it/10" }, fpsText(c).takeIf { c.fpsMin != null }).joinToString(" · "))) }
    }
    val fpsCell: @Composable ColumnScope.() -> Unit = {
        CellLabel(stringResource(R.string.library_fps))
        Row(verticalAlignment = Alignment.Bottom, horizontalArrangement = Arrangement.spacedBy(6.dp)) {
            Text(fpsText(best), fontSize = dims.fpsSp, lineHeight = dims.fpsSp * 1.05f, fontWeight = FontWeight.SemiBold, color = colors.onBackground)
            if (best.fpsMin != null && !dims.compact) Text(stringResource(R.string.library_fps_in_play), fontSize = if (dims.small) 10.5.sp else 13.sp, color = colors.onSurfaceVariant, fontWeight = FontWeight.Medium, modifier = Modifier.padding(bottom = 3.dp))
        }
        if (best.fpsMin != null) FpsMeter(best, if (elsewhere) pal.line2 else ink)
    }
    val settingsCell: @Composable ColumnScope.() -> Unit = {
        // Recommended launch settings: from the best result on this device or a similar GPU that carries any (MbRecommend).
        val plan = remember(v) { MbRecommend.of(v) }
        CellLabel(stringResource(if (plan != null) R.string.library_settings_recommended else R.string.library_settings))
        if (plan == null) {
            val others = v.badge == Badge.ELSEWHERE && v.listed.any { it.settings != null }
            Text(stringResource(if (others) R.string.library_no_settings_yours else R.string.library_no_settings), fontSize = if (dims.small) dims.setSp else 14.sp, fontWeight = FontWeight.Medium, color = colors.onBackground)
            Note2(stringResource(R.string.library_no_settings2))
        } else {
            for (item in plan.items) KeyValue(kindLabel(item.kind), if (item.kind == MbRecommend.Kind.MODE && MbOneTap.modeOf(item.value) == null) item.value else kindValue(item.kind, item.value))
            if (plan.items.any { !it.oneTap }) Note2(stringResource(R.string.library_set_yourself))
            ApplyRow(v, plan, s, steamGame, a)
        }
    }
    val short = dims.small
    when (if (dims.compact) 0 else layout.tier) {
        0 -> Row(Modifier.fillMaxWidth().height(IntrinsicSize.Min)) {
            Cell(1.05f, ratingCell, short); VLine(); Cell(1.2f, fpsCell, short); VLine(); Cell(1.3f, settingsCell, short)
        }
        1 -> Column(Modifier.fillMaxWidth()) {
            Row(Modifier.fillMaxWidth().height(IntrinsicSize.Min)) { Cell(1f, ratingCell, short); VLine(); Cell(1.1f, fpsCell, short) }
            HLine()
            Row(Modifier.fillMaxWidth()) { Cell(1f, settingsCell, short) }
        }
        else -> Column(Modifier.fillMaxWidth()) {
            Row(Modifier.fillMaxWidth()) { Cell(1f, ratingCell, short) }
            HLine()
            Row(Modifier.fillMaxWidth()) { Cell(1f, fpsCell, short) }
            HLine()
            Row(Modifier.fillMaxWidth()) { Cell(1f, settingsCell, short) }
        }
    }
}

@Composable
private fun RowScope.Cell(weight: Float, content: @Composable ColumnScope.() -> Unit, short: Boolean) {
    val dims = LocalMbDims.current
    Column(Modifier.weight(weight).padding(horizontal = dims.cellPadH, vertical = dims.cellPadV), verticalArrangement = Arrangement.spacedBy(if (dims.compact) 2.dp else if (short) 3.dp else 7.dp), content = content)
}

@Composable
private fun KeyValue(k: String, v: String) {
    val colors = MaterialTheme.colorScheme
    val sp = LocalMbDims.current.setSp
    Row(horizontalArrangement = Arrangement.spacedBy(if (LocalMbDims.current.small) 9.dp else 12.dp)) {
        Text(k, fontSize = sp, color = colors.onSurfaceVariant, maxLines = 1)
        Text(v, fontSize = sp, fontWeight = FontWeight.Medium, color = colors.onBackground, maxLines = 1, overflow = TextOverflow.Ellipsis)
    }
}

@Composable
private fun kindLabel(k: MbRecommend.Kind): String = stringResource(when (k) {
    MbRecommend.Kind.PROTON -> R.string.library_set_proton
    MbRecommend.Kind.LAUNCH -> R.string.library_set_launch
    MbRecommend.Kind.MODE -> R.string.library_set_mode
    MbRecommend.Kind.LAYER -> R.string.library_set_layer
    MbRecommend.Kind.RESOLUTION -> R.string.library_set_res
    MbRecommend.Kind.IN_GAME -> R.string.library_set_ingame
})

@Composable
private fun kindValue(k: MbRecommend.Kind, value: String): String = when (k) {
    MbRecommend.Kind.PROTON -> value.replace(Regex("^DroidDeck-Proton[ _-]"), "")
    MbRecommend.Kind.MODE -> stringResource(if (MbOneTap.modeOf(value) == "performance") R.string.library_mode_perf else R.string.library_mode_safe)
    else -> value
}

@Composable
private fun skipText(step: MbOneTap.Step): String =
    if (step.skip == MbOneTap.Skip.LAUNCH_UNSAFE) stringResource(R.string.library_skip_launch_unsafe, step.detail.orEmpty()) else skipText(step.skip!!)

@Composable
private fun skipText(skip: MbOneTap.Skip): String = stringResource(when (skip) {
    MbOneTap.Skip.NO_BRIDGE -> R.string.library_skip_no_bridge
    MbOneTap.Skip.KNOWN_GAME_MODE -> R.string.library_skip_known_mode
    MbOneTap.Skip.PROTON_MISSING -> R.string.library_skip_proton_missing
    MbOneTap.Skip.VULKAN_UNKNOWN -> R.string.library_skip_vulkan_unknown
    MbOneTap.Skip.NEEDS_NEWER_VULKAN -> R.string.library_skip_newer_vulkan
    MbOneTap.Skip.DXVK_MANAGED -> R.string.library_skip_dxvk_managed
    MbOneTap.Skip.PROTON_DXVK_SETTING -> R.string.library_skip_proton_dxvk
    MbOneTap.Skip.KNOWN_GAME_DXVK -> R.string.library_skip_known_dxvk
    MbOneTap.Skip.DOWNLOAD_FAILED -> R.string.library_skip_download
    MbOneTap.Skip.WRITE_FAILED -> R.string.library_skip_write
    MbOneTap.Skip.LAUNCH_INVALID, MbOneTap.Skip.LAUNCH_UNSAFE -> R.string.library_skip_launch_invalid
})

/**
 * Best settings in one tap (MbOneTap): Apply sets this game's Proton, Steam launch options (after the player saw
 * now/after in a dialog; compare-and-set, SteamLaunchOptions.set), MaliBridge mode (the bridge's per-game preset file) and a
 * translation layer this device can run, each undoable, never while a session runs. What is not set says why; after Apply the
 * card says what the next start uses. A game with Start without Steam on keeps it: the card says launch options are not used
 * then and offers one start through Steam (MbOneTap.ThroughSteamOnce, taken by FrontEndActivity.launchGame).
 */
@OptIn(androidx.compose.foundation.layout.ExperimentalLayoutApi::class)
@Composable
private fun ApplyRow(v: GameView, plan: MbRecommend.Plan, s: FrontEndState, steamGame: Library.SteamGame?, a: FrontEndActions) {
    val ctx = LocalContext.current
    val scope = rememberCoroutineScope()
    val pal = LocalPalette.current
    val dims = LocalMbDims.current
    // the form Steam runs (game flags after %command%); null when it cannot be fixed: the step then says why
    val launchFix = remember(plan) { plan.launch?.let(MbOneTap::normalizeLaunch) }
    val wantedLaunch = launchFix?.options ?: plan.launch
    val launchable = steamGame != null && steamGame.source == Library.SOURCE_STEAM && steamGame.library != Library.ADDED && steamGame.appId > 0
    val ready = steamGame != null && steamGame.appId > 0 && !s.sessionRunning && (v.badge == Badge.YOURS || v.badge == Badge.SIMILAR)
    var previous by remember(v.game.id) { mutableStateOf<MbOneTap.Applied?>(null) }
    var steps by remember(v.game.id) { mutableStateOf<List<MbOneTap.Step>?>(null) }
    var notSet by remember(v.game.id) { mutableStateOf<List<MbOneTap.Step>>(emptyList()) }
    var change by remember(v.game.id) { mutableStateOf<MbRecommend.LaunchChange?>(null) }
    var noSteam by remember(v.game.id) { mutableStateOf(false) }
    var asking by remember(v.game.id) { mutableStateOf<Boolean?>(null) } // true = Play after the dialog, false = only apply
    var throughSteam by remember(v.game.id) { mutableStateOf(false) }
    LaunchedEffect(v.game.id, ready, previous) {
        if (!ready) { steps = null; change = null; return@LaunchedEffect }
        val game = steamGame!!
        val read = withContext(Dispatchers.IO) {
            val store = MbOneTapStore(ctx, game.appId, game.profileKey)
            val ns = runCatching { com.droiddeck.launcher.session.NoSteamLaunch.enabled(ctx, game) }.getOrDefault(false)
            // an earlier Apply (this visit, an earlier one, or one cut short by a kill) keeps its Undo: the card shows it, not Apply
            if (previous == null) store.journal()?.let { j -> withContext(Dispatchers.Main) { previous = j } }
            if (previous != null) return@withContext Triple(null, null, ns)
            val now = if (wantedLaunch != null && launchable) runCatching { SteamLaunchOptions.current(ctx, game.appId) }.getOrNull() else null
            val c = MbRecommend.launchChange(now, wantedLaunch)
            val st = runCatching { MbOneTap.steps(plan, store.device(), store.protonFor(plan.proton)?.dir?.name, c, launchable) }
                .onFailure { Log.w(MbSyncConfig.TAG, "game page: one-tap settings not read for ${game.appId}", it) }.getOrDefault(emptyList())
            Triple(st, c, ns)
        }
        noSteam = read.third
        if (previous != null) return@LaunchedEffect
        steps = read.first
        change = read.second
        if (read.second == null) asking = null
    }
    val game = steamGame ?: return
    val undo = previous
    val st = steps
    if (undo == null && st == null) return
    // Not set, with why: the device's reasons before Apply, and what Apply could not set after it.
    // (an Apply that set nothing, e.g. only a DXVK that could not be downloaded, keeps its reasons: notSet)
    val skipped = MbOneTap.notSetShown(st.orEmpty(), notSet)
    for (k in skipped) Note2(stringResource(R.string.library_not_set, kindLabel(k.kind), skipText(k)))
    if (undo == null && !MbOneTap.anything(st.orEmpty())) {
        Note2(stringResource(R.string.library_nothing_to_set))
        return
    }
    val hasLaunch = undo?.has(MbRecommend.Kind.LAUNCH) ?: st.orEmpty().any { it.kind == MbRecommend.Kind.LAUNCH && it.skip == null }
    if (noSteam && hasLaunch) Note2(stringResource(R.string.library_launch_not_used))
    if (hasLaunch && launchFix != null && launchFix.moved.isNotEmpty()) Note2(stringResource(R.string.library_launch_moved, launchFix.moved.joinToString(" ")))
    val from = MbLibraryStore.snapshot?.deviceById?.get(plan.from.deviceId)?.name ?: plan.from.deviceId
    // true when everything asked for was set (a launch-options write refused = false: said, and the game is not started)
    val applyAll: suspend () -> Boolean = {
        val list = steps.orEmpty()
        val c = change
        val out = withContext(Dispatchers.IO) {
            val store = MbOneTapStore(ctx, game.appId, game.profileKey)
            MbOneTap.apply(list, store, c, v.game.name, from, plan.from.date) { intended -> store.setJournal(intended) }.also { o ->
                runCatching { store.setJournal(o.applied) }.onFailure { Log.w(MbSyncConfig.TAG, "game page: undo journal for ${game.appId} not updated", it) }
            }
        }
        if (out.launchRefused) Log.w(MbSyncConfig.TAG, "game page: launch options for ${game.appId} not changed (changed meanwhile or not writable)")
        Log.i(MbSyncConfig.TAG, "game page: one tap for ${game.appId}: set ${out.applied.set.joinToString { it.kind.name }}; not set ${out.skipped.joinToString { "${it.kind}(${it.skip})" }}")
        notSet = out.skipped
        previous = out.applied.takeIf { it.any }
        if (out.launchRefused) Toast.makeText(ctx, ctx.getString(R.string.library_launch_failed), Toast.LENGTH_SHORT).show()
        !out.launchRefused
    }
    val start: () -> Unit = {
        if (throughSteam) MbOneTap.ThroughSteamOnce.request(game.gameIdString)
        throughSteam = false
        a.onSteamGame(game)
    }
    val play: () -> Unit = { scope.launch { if (previous != null || applyAll()) start() } }
    val apply: () -> Unit = {
        scope.launch { if (applyAll() && previous != null) Toast.makeText(ctx, ctx.getString(R.string.library_toast_applied), Toast.LENGTH_SHORT).show() }
    }
    val thenPlay = asking
    val c = change
    if (thenPlay != null && c != null && undo == null) ConfirmDialog(
            title = stringResource(R.string.library_launch_confirm_title),
            text = stringResource(R.string.library_launch_confirm_text, c.now.ifBlank { stringResource(R.string.library_launch_none) }, c.wanted),
            confirm = stringResource(if (thenPlay) R.string.library_launch_confirm_play else R.string.library_launch_confirm),
            onConfirm = { asking = null; if (thenPlay) play() else apply() },
            onDismiss = { asking = null; throughSteam = false },
        )
    if (undo != null) {
        val uses = MbOneTap.nextStart(undo, noSteam).filter { !it.notUsed }
        if (uses.isNotEmpty()) Note2(stringResource(R.string.library_next_start, uses.map { "${kindLabel(it.kind)} ${kindValue(it.kind, it.value)}" }.joinToString(", ")))
    }
    // the now/after dialog only for launch options Apply will set (a refused one, SEC-063, is shown as not set, never offered)
    val needsAsk = undo == null && change != null && hasLaunch
    androidx.compose.foundation.layout.FlowRow(horizontalArrangement = Arrangement.spacedBy(8.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
        // one tap: this game's settings set to the result's ones (launch options after the dialog), then the game starts
        MbButton(stringResource(R.string.library_play_with_settings), true, dims.applyH, dims.applySp, Modifier.paneItem("mb:playset"), enabled = !s.busy, icon = Icons.Filled.PlayArrow) {
            throughSteam = false
            if (needsAsk) asking = true else play()
        }
        if (noSteam && hasLaunch) MbButton(stringResource(R.string.library_start_steam_once), false, dims.applyH, dims.applySp, Modifier.paneItem("mb:steamonce"), enabled = !s.busy) {
            throughSteam = true
            if (needsAsk) asking = true else play()
        }
        if (undo == null) {
            MbButton(stringResource(R.string.library_apply_settings), false, dims.applyH, dims.applySp, Modifier.paneItem("mb:apply")) {
                if (needsAsk) asking = false else apply()
            }
        } else {
            Text(stringResource(R.string.library_applied), fontSize = dims.applySp, fontWeight = FontWeight.SemiBold, color = pal.good)
            MbButton(stringResource(R.string.library_undo), false, dims.applyH, dims.applySp, Modifier.paneItem("mb:undo")) {
                scope.launch {
                    val ok = withContext(Dispatchers.IO) {
                        val store = MbOneTapStore(ctx, game.appId, game.profileKey)
                        MbOneTap.undo(undo, store).also { done ->
                            // kept when something could not be put back, so Undo can be tried again
                            if (done) runCatching { store.setJournal(null) }.onFailure { Log.w(MbSyncConfig.TAG, "game page: undo journal for ${game.appId} not cleared", it) }
                        }
                    }
                    if (ok) { previous = null; notSet = emptyList() }
                    Toast.makeText(ctx, ctx.getString(if (ok) R.string.library_toast_undone else R.string.library_undo_failed), Toast.LENGTH_SHORT).show()
                }
            }
        }
    }
}

@Composable
private fun FpsMeter(r: Result, color: Color) {
    val lo = r.fpsMin ?: return
    val hi = r.fpsMax ?: lo
    val colors = MaterialTheme.colorScheme
    val grow = remember(lo, hi) { Animatable(0f) }
    LaunchedEffect(lo, hi) { grow.animateTo(1f, Motion.tw(550, 120)) }
    val measurer = rememberTextMeasurer()
    val style = TextStyle(fontSize = if (LocalMbDims.current.small) 9.5.sp else 10.sp, color = colors.onSurfaceVariant)
    val small = LocalMbDims.current.small
    Canvas(Modifier.fillMaxWidth().height(LocalMbDims.current.meterH)) {
        val w = size.width
        fun x(v: Double) = (v / 120.0).coerceAtMost(1.0).toFloat() * w
        val barTop = (if (small) 1 else 2).dp.toPx()
        val barH = (if (small) 4 else 6).dp.toPx()
        val radius = CornerRadius(3.dp.toPx())
        drawRoundRect(colors.surfaceVariant, Offset(0f, barTop), Size(w, barH), radius)
        val start = x(lo)
        val width = (x(hi) - start).coerceAtLeast(w * 0.02f)
        drawRoundRect(color, Offset(start, barTop), Size(width * grow.value, barH), radius)
        for (t in listOf(30, 60, 90)) {
            val px = x(t.toDouble())
            drawRect(colors.onBackground.copy(alpha = 0.28f), Offset(px, 0f), Size(1.dp.toPx(), (if (small) 7 else 12).dp.toPx()))
            val layout = measurer.measure(t.toString(), style)
            drawText(layout, topLeft = Offset(px - layout.size.width / 2f, (if (small) 8 else 13).dp.toPx()))
        }
    }
}

@Composable
private fun ResultRow(r: Result, snap: Snapshot) {
    val colors = MaterialTheme.colorScheme
    val layout = LocalMbLayout.current
    val dims = LocalMbDims.current
    val name = (r.custom?.name ?: snap.deviceById[r.deviceId]?.name ?: r.deviceId).removePrefix("Samsung ")
    val chips = dims.compact || layout.tier < 2
    val sc = MbMatch.score(r)
    val extra = !dims.compact && layout.tier == 0
    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(if (dims.small) 8.dp else 10.dp), modifier = Modifier.fillMaxWidth().heightIn(min = dims.resultH)) {
        Text(name, fontSize = dims.resultSp, fontWeight = FontWeight.Medium, color = colors.onBackground, maxLines = 1, overflow = TextOverflow.Ellipsis, modifier = Modifier.weight(1f))
        if (sc != null) ScoreText(sc, dims.resultSp)
        if (r.fpsMin != null && !r.menu) Text(stringResource(R.string.library_fps_value, fpsText(r)), fontSize = dims.resultSp, fontWeight = FontWeight.Medium, color = colors.onBackground, maxLines = 1)
        else if (sc == null) Text(ratingName(r), fontSize = dims.resultSp, color = colors.onBackground, maxLines = 1)
        if (chips) Text(evidenceName(r.evidence), fontSize = dims.resultSp, color = colors.onSurfaceVariant, maxLines = 1, overflow = TextOverflow.Ellipsis, modifier = Modifier.width(if (dims.compact) 96.dp else if (dims.small) 104.dp else 118.dp))
        if (extra) {
            Text(r.version.orEmpty(), fontSize = dims.resultSp, color = colors.onSurfaceVariant, maxLines = 1, modifier = Modifier.width(56.dp))
            Text(r.date.drop(5).replace('-', '/'), fontSize = dims.resultSp, color = colors.onSurfaceVariant, maxLines = 1, modifier = Modifier.width(44.dp))
        }
    }
}

/** The one row under a game's art on the Library game page: opens this tab on that game. */
@Composable
internal fun MbLibraryLink(appId: Int, narrow: Boolean) {
    val colors = MaterialTheme.colorScheme
    val pal = LocalPalette.current
    val show = LocalShowSection.current
    val open = {
        MbLibraryNav.openGame = appId
        show("library")
    }
    val text = stringResource(R.string.library_jump)
    val button: @Composable () -> Unit = { SecondaryButton(stringResource(R.string.library_open), compact = true, modifier = Modifier.paneItem("mb:link"), onClick = open) }
    val shape = RoundedCornerShape(12.dp)
    Box(Modifier.fillMaxWidth().clip(shape).background(colors.surface.copy(alpha = 0.92f)).border(1.dp, pal.line, shape).padding(horizontal = 14.dp, vertical = 10.dp)) {
        if (narrow) Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
            Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                Image(painterResource(R.drawable.ic_malibridge_logo), null, Modifier.size(24.dp))
                Text(text, fontSize = 14.sp, fontWeight = FontWeight.SemiBold, color = colors.onBackground)
            }
            button()
        } else Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(10.dp)) {
            Image(painterResource(R.drawable.ic_malibridge_logo), null, Modifier.size(24.dp))
            Text(text, fontSize = 14.sp, fontWeight = FontWeight.SemiBold, color = colors.onBackground, modifier = Modifier.weight(1f), maxLines = 2, overflow = TextOverflow.Ellipsis)
            button()
        }
    }
}
