package com.droiddeck.launcher.ui

import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import com.droiddeck.launcher.R
import com.droiddeck.launcher.session.PerfSwitches

/**
 * The Performance setting's switches (PerfSwitches): on the Performance page for every game, on a game's own page for that
 * game only. Read at the next game start (BridgeEnvPassthrough at session start); nothing here runs during play.
 */
@Composable
internal fun BridgePerformanceGroup(host: MenuHost, appId: String? = null) {
    val context = LocalContext.current
    val debuggable = remember {
        context.applicationInfo.flags and android.content.pm.ApplicationInfo.FLAG_DEBUGGABLE != 0
    }
    val key = appId?.let(PerfSwitches::sessionKey)
    var global by remember { mutableStateOf(PerfSwitches.global(context)) }
    var own by remember(key) { mutableStateOf(key?.let { PerfSwitches.game(context, it) }) }
    val on = stringResource(R.string.widgets_on)
    val off = stringResource(R.string.widgets_off)
    SettingsGroup(stringResource(if (key == null) R.string.perf_switches_group else R.string.perf_switches_game_group)) {
        if (key == null) {
            ChoiceRow(
                host, "perf-switches", stringResource(R.string.perf_switches), stringResource(R.string.perf_switches_hint),
                listOf(PerfSwitches.MASTER_OFF to off, PerfSwitches.MASTER_ON to on), global.master,
            ) { m -> global = global.copy(master = m); PerfSwitches.setGlobal(context, global) }
        } else {
            val general = stringResource(R.string.comp_game_use_general)
            ChoiceRow(
                host, "perf-switches-game", stringResource(R.string.perf_switches), stringResource(R.string.perf_switches_game_hint),
                listOf("" to general, PerfSwitches.MASTER_OFF to off, PerfSwitches.MASTER_ON to on), own?.master ?: "",
            ) { m ->
                own = if (m.isEmpty()) null else (own ?: PerfSwitches.Choice()).copy(master = m)
                PerfSwitches.setGame(context, key, own)
            }
        }
        val active = (if (key == null) global.master else (own?.master ?: global.master)) == PerfSwitches.MASTER_ON
        val rows = if (key == null) global.rows else global.rows + own?.rows.orEmpty()
        PerfSwitches.shown(debuggable).forEach { f ->
            val follow = stringResource(if (f.inAll) R.string.perf_switches_follow_on else R.string.perf_switches_follow_off)
            ChoiceRow(
                host, "perf-${f.id}" + (key?.let { "-game" } ?: ""), featureLabel(f), featureHint(f),
                listOf(PerfSwitches.FOLLOW to follow, PerfSwitches.ON to on, PerfSwitches.OFF to off),
                rows[f.id] ?: PerfSwitches.FOLLOW, enabled = active && (key == null || own != null),
            ) { v ->
                if (key == null) {
                    global = global.copy(rows = if (v == PerfSwitches.FOLLOW) global.rows - f.id else global.rows + (f.id to v))
                    PerfSwitches.setGlobal(context, global)
                } else {
                    val base = own ?: return@ChoiceRow
                    own = base.copy(rows = if (v == PerfSwitches.FOLLOW) base.rows - f.id else base.rows + (f.id to v))
                    PerfSwitches.setGame(context, key, own)
                }
            }
        }
    }
}

@Composable
private fun featureLabel(f: PerfSwitches.Feature): String = stringResource(
    when (f) {
        PerfSwitches.PACER -> R.string.perf_switch_pacer
        PerfSwitches.HUD_CAP -> R.string.perf_switch_hud_cap
        else -> R.string.perf_switch_present_wait
    },
)

@Composable
private fun featureHint(f: PerfSwitches.Feature): String = stringResource(
    when (f) {
        PerfSwitches.PACER -> R.string.perf_switch_pacer_hint
        PerfSwitches.HUD_CAP -> R.string.perf_switch_hud_cap_hint
        else -> R.string.perf_switch_present_wait_hint
    },
)
