package com.droiddeck.launcher.ui

import android.content.Context
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.PlayArrow
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.droiddeck.launcher.R
import com.droiddeck.launcher.frontend.Library
import com.droiddeck.launcher.session.Onboarding
import com.droiddeck.launcher.stores.Store

/**
 * Nexus: the WoW Forever launcher's one page, in the place of the Steam home ("steam" tab, NavTabs.NEXUS_KEEP).
 * Play starts WoW Forever as the library does (Battle.net's "WoWF" entry, without Steam); Battle.net opens, or is
 * downloaded first, as from the Battle.net store; the Forever launcher is set up by itself when the build carries it
 * (NexusForever), and otherwise is a Windows program the player added with Add game and picked here once, started the
 * same way as any added game.
 */
internal object NexusGames {
    private const val PREFS = "nexus"
    private const val KEY_FOREVER = "forever_launcher"

    /** WoW Forever as Battle.net lists it (BattleNet.TITLES: uid wow_forever, code WoWF). */
    fun wow(games: List<Library.SteamGame>): Library.SteamGame? = games.firstOrNull { g ->
        g.library == Library.ADDED && g.source == Store.BATTLENET.id &&
            g.storeId?.let { com.droiddeck.launcher.runtime.BattleNet.title(it)?.code } == "WoWF"
    }

    /** Added games that can be the Forever launcher: anything added by hand, not a Battle.net game. */
    fun candidates(games: List<Library.SteamGame>): List<Library.SteamGame> =
        games.filter { it.library == Library.ADDED && it.source != Store.BATTLENET.id }.sortedBy { it.name.lowercase() }

    private fun key(game: Library.SteamGame): String = game.gameFiles?.path ?: game.launchKey

    fun saved(context: Context): String? =
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getString(KEY_FOREVER, null)

    fun forever(games: List<Library.SteamGame>, saved: String?): Library.SteamGame? =
        saved?.let { s -> candidates(games).firstOrNull { key(it) == s } }

    /**
     * Keeps [game] as the Forever launcher and turns its Start without Steam on, as Battle.net's profile has it
     * (BattleNet.ensureNoSteam): Nexus never fetches Steam's client, so a start through Steam could not run.
     */
    fun choose(context: Context, game: Library.SteamGame): String {
        val app = context.applicationContext
        val saved = key(game)
        app.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putString(KEY_FOREVER, saved).apply()
        val scope = com.droiddeck.launcher.session.NoSteamLaunch.scope(game)
        if (scope != null) Thread({
            runCatching { com.droiddeck.launcher.session.GameEnvironmentStore.setGameNoSteam(app, scope, true) }
        }, "nexus-forever").start()
        return saved
    }
}

@Composable
internal fun NexusHome(s: FrontEndState, a: FrontEndActions, modifier: Modifier) {
    val ctx = LocalContext.current
    val colors = MaterialTheme.colorScheme
    val wow = remember(s.steamGames) { NexusGames.wow(s.steamGames) }
    val candidates = remember(s.steamGames) { NexusGames.candidates(s.steamGames) }
    var saved by remember { mutableStateOf(NexusGames.saved(ctx)) }
    // NexusForever keeps its launcher in the same preference once it has added it; the list then changes.
    LaunchedEffect(s.steamGames) { saved = NexusGames.saved(ctx) }
    val forever = remember(s.steamGames, saved) { NexusGames.forever(s.steamGames, saved) }
    var picking by remember { mutableStateOf(false) }

    val onboardingActive by Onboarding.active.collectAsState()
    val onboardingFailed by Onboarding.failed.collectAsState()
    val onboardingFacts by Onboarding.facts.collectAsState()
    val firstRun by Onboarding.firstRun.collectAsState()
    val onboardingRows = Onboarding.rows(onboardingActive, onboardingFailed, onboardingFacts)
    val settling = firstRun && onboardingActive.isNotEmpty() && Onboarding.pending(onboardingRows)
    val overall = Onboarding.overall(onboardingRows)
    LaunchedEffect(settling) {
        while (settling) {
            kotlinx.coroutines.delay(2_000)
            a.onRefreshPhantomStatus()
        }
        a.onRefreshPhantomStatus()
    }
    val runtimeReady = s.installed != null && !s.busy && !settling
    val bundled = remember { NexusForever.bundled(ctx) }
    LaunchedEffect(runtimeReady, bundled) {
        if (runtimeReady && bundled && kotlinx.coroutines.withContext(kotlinx.coroutines.Dispatchers.IO) { NexusForever.needsInstall(ctx) })
            a.onNexusForever()
    }

    Column(
        modifier.fillMaxSize().verticalScroll(rememberScrollState()).testTag("nexus-home"),
        verticalArrangement = Arrangement.spacedBy(16.dp),
    ) {
        Text(stringResource(R.string.nexus_title), fontSize = 28.sp, fontWeight = FontWeight.SemiBold, color = colors.onBackground)
        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(12.dp)) {
            if (!settling && (s.busy || (s.available != null && s.available != s.installed))) RuntimeChip(s)
            else if (!settling && setupNeedsAttention(s)) SecondaryButton(stringResource(R.string.play_needs_you), compact = true,
                modifier = Modifier.testTag("nexus-needs-you")) { SetupTabs.openSection = SettingsSection.OVERVIEW }
        }

        when {
            settling -> PrimaryButton(
                stringResource(R.string.onboarding_button_getting_ready, overall), enabled = false, main = true, large = true,
                progress = overall / 100f, modifier = Modifier.fillMaxWidth().testTag("nexus-play"),
            ) {}
            wow != null -> PrimaryButton(
                stringResource(R.string.nexus_play_wow), enabled = !s.busy, main = true, large = true, icon = Icons.Filled.PlayArrow,
                modifier = Modifier.fillMaxWidth().testTag("nexus-play"),
            ) { a.onSteamGame(wow) }
            else -> Note(stringResource(if (s.battleNetInstalled) R.string.nexus_wow_missing else R.string.nexus_bnet_first))
        }
        SecondaryButton(
            stringResource(R.string.bnet_open), enabled = runtimeReady, modifier = Modifier.fillMaxWidth().testTag("nexus-battlenet"),
        ) { com.droiddeck.launcher.stores.battlenet.BattleNetClient.signIn(ctx) }

        Text(stringResource(R.string.nexus_forever_title), fontSize = 18.sp, fontWeight = FontWeight.SemiBold, color = colors.onBackground)
        if (forever != null) {
            PrimaryButton(
                stringResource(R.string.nexus_forever_open, forever.name), enabled = !s.busy && !settling, icon = Icons.Filled.PlayArrow,
                modifier = Modifier.fillMaxWidth().testTag("nexus-forever"),
            ) { a.onSteamGame(forever) }
            SecondaryButton(stringResource(R.string.nexus_forever_change), compact = true, modifier = Modifier.testTag("nexus-forever-change")) { picking = true }
        } else {
            Note(stringResource(when {
                bundled -> R.string.nexus_forever_setting_up
                saved != null -> R.string.nexus_forever_gone
                else -> R.string.nexus_forever_none
            }))
            Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                SecondaryButton(stringResource(R.string.games_add), enabled = runtimeReady, modifier = Modifier.testTag("nexus-add-game")) {
                    GamesDialogState.adding = true
                }
                SecondaryButton(stringResource(R.string.nexus_forever_pick), enabled = candidates.isNotEmpty(), modifier = Modifier.testTag("nexus-forever-pick")) {
                    picking = true
                }
            }
        }
    }

    if (picking) AlertDialog(
        onDismissRequest = { picking = false },
        title = { Text(stringResource(R.string.nexus_forever_pick)) },
        text = {
            Column(Modifier.verticalScroll(rememberScrollState()), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                if (candidates.isEmpty()) Text(stringResource(R.string.nexus_forever_none))
                for (game in candidates) TextButton(
                    onClick = { saved = NexusGames.choose(ctx, game); picking = false },
                    modifier = Modifier.fillMaxWidth().focusGlide(CircleShape),
                ) { Text(game.name, modifier = Modifier.fillMaxWidth()) }
            }
        },
        confirmButton = {},
        dismissButton = { TextButton(onClick = { picking = false }, modifier = Modifier.focusGlide(CircleShape)) { Text(stringResource(R.string.common_cancel)) } },
    )
}
