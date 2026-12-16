package com.droiddeck.launcher.ui

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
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
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.droiddeck.launcher.R
import com.droiddeck.launcher.session.ProtonExtras
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

/**
 * The Proton version picker for one tool the app already installs (GE-Proton, proton-cachyos, DroidDeck-Proton): the
 * builds of it on this device with their disk use (remove), and the other releases of the same repo that carry an ARM64
 * build and a checksum (install), older ones included. DroidDeck-Proton releases say whether MaliBridge tested them (owner
 * 11-15); an untested one is installed only when tapped and confirmed, and no game is moved to it. The release list is read
 * only while this dialog is open; nothing else changes.
 */
@Composable
internal fun ProtonVersionsDialog(
    row: ProtonRow,
    enabled: Boolean,
    onInstall: (String) -> Unit,
    onRemove: (String) -> Unit,
    onDismiss: () -> Unit,
) {
    val ctx = LocalContext.current
    val colors = MaterialTheme.colorScheme
    val pal = LocalPalette.current
    val tool = ProtonExtras.tools.firstOrNull { it.id == row.id } ?: return
    var choices by remember(row.id) { mutableStateOf<List<ProtonExtras.Choice>?>(null) }
    var failed by remember(row.id) { mutableStateOf(false) }
    var sizes by remember(row.id) { mutableStateOf<Map<String, Long>>(emptyMap()) }
    var asking by remember { mutableStateOf<ProtonExtras.Choice?>(null) }
    var removing by remember { mutableStateOf<String?>(null) }
    LaunchedEffect(row.id, row.installedAll) {
        val app = ctx.applicationContext
        sizes = withContext(Dispatchers.IO) {
            row.installedAll.associateWith { runCatching { ProtonExtras.diskUse(ProtonExtras.buildDir(app, it)) }.getOrDefault(0L) }
        }
        val listed = withContext(Dispatchers.IO) { runCatching { ProtonExtras.releaseChoices(app, tool) }.getOrNull() }
        failed = listed == null
        choices = listed
    }
    val mb: (Long) -> String = { bytes -> ctx.getString(R.string.common_size_mb, bytes / 1048576.0) }
    val cancelFocus = remember { FocusRequester() }

    val pick = asking
    val gone = removing
    when {
        pick != null -> GlideAlertDialog(
            onDismissRequest = { asking = null },
            title = { Text(stringResource(R.string.proton_versions_install_title, ProtonExtras.releaseTitle(row.name, pick.tag))) },
            text = {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    if (pick.tested == false) Text(stringResource(R.string.proton_versions_untested_body), fontSize = 14.sp, color = colors.error)
                    Text(
                        stringResource(R.string.proton_versions_install_body, mb(pick.size),
                            pick.sha256?.let { stringResource(R.string.proton_versions_sha256, it) } ?: stringResource(R.string.proton_versions_sha512)),
                        fontSize = 14.sp,
                    )
                }
            },
            confirmButton = { FocusText(stringResource(R.string.store_install), pal.signal) { asking = null; onInstall(pick.tag); onDismiss() } },
            dismissButton = {
                LaunchedEffect(Unit) { runCatching { cancelFocus.requestFocus() } }
                FocusText(stringResource(R.string.common_cancel), colors.onBackground, modifier = Modifier.focusRequester(cancelFocus)) { asking = null }
            },
        )
        gone != null -> GlideAlertDialog(
            onDismissRequest = { removing = null },
            title = { Text(stringResource(R.string.proton_remove_title, gone)) },
            text = { Text(stringResource(R.string.proton_remove_body), fontSize = 14.sp) },
            confirmButton = { FocusText(stringResource(R.string.store_remove), colors.error) { removing = null; onRemove(gone); onDismiss() } },
            dismissButton = {
                LaunchedEffect(Unit) { runCatching { cancelFocus.requestFocus() } }
                FocusText(stringResource(R.string.common_cancel), colors.onBackground, modifier = Modifier.focusRequester(cancelFocus)) { removing = null }
            },
        )
        else -> GlideAlertDialog(
            onDismissRequest = onDismiss,
            title = { Text(stringResource(R.string.proton_versions_title, row.name)) },
            text = {
                Column(Modifier.heightIn(max = 420.dp).verticalScroll(rememberScrollState()), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                    Text(stringResource(R.string.proton_versions_note), fontSize = 13.sp, color = colors.onSurfaceVariant)
                    if (!enabled) Text(stringResource(R.string.proton_stop_first), fontSize = 13.sp, color = colors.error)
                    Text(stringResource(R.string.proton_versions_installed), fontSize = 14.sp, fontWeight = FontWeight.SemiBold, modifier = Modifier.padding(top = 6.dp))
                    if (row.installedAll.isEmpty()) Text(stringResource(R.string.proton_not_installed), fontSize = 13.sp, color = colors.onSurfaceVariant)
                    for (dir in row.installedAll.reversed()) {
                        Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                            Column(Modifier.weight(1f)) {
                                Text(dir, fontSize = 14.sp, maxLines = 1, overflow = TextOverflow.Ellipsis)
                                Text(sizes[dir]?.let { stringResource(R.string.proton_versions_on_disk, mb(it)) } ?: stringResource(R.string.proton_versions_reading),
                                    fontSize = 12.sp, color = colors.onSurfaceVariant)
                            }
                            if (enabled) FocusText(stringResource(R.string.store_remove), colors.error) { removing = dir }
                        }
                    }
                    Text(stringResource(R.string.proton_versions_available), fontSize = 14.sp, fontWeight = FontWeight.SemiBold, modifier = Modifier.padding(top = 10.dp))
                    val list = choices
                    when {
                        failed -> Text(stringResource(R.string.proton_versions_failed), fontSize = 13.sp, color = colors.error)
                        list == null -> Text(stringResource(R.string.proton_versions_reading), fontSize = 13.sp, color = colors.onSurfaceVariant)
                        list.isEmpty() -> Text(stringResource(R.string.proton_versions_none), fontSize = 13.sp, color = colors.onSurfaceVariant)
                        else -> for (choice in list) {
                            Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                                Column(Modifier.weight(1f)) {
                                    Text(choice.tag, fontSize = 14.sp, maxLines = 1, overflow = TextOverflow.Ellipsis)
                                    val size = mb(choice.size).let { if (choice.newest) stringResource(R.string.proton_versions_newest, it) else it }
                                    val tested = when (choice.tested) {
                                        true -> stringResource(R.string.proton_versions_tested)
                                        false -> stringResource(R.string.proton_versions_untested)
                                        null -> null
                                    }
                                    Text(
                                        tested?.let { stringResource(R.string.proton_versions_detail, size, it) } ?: size,
                                        fontSize = 12.sp, color = if (choice.tested == true) pal.signal else colors.onSurfaceVariant,
                                    )
                                }
                                if (enabled) FocusText(stringResource(R.string.store_install), pal.signal) { asking = choice }
                            }
                        }
                    }
                }
            },
            confirmButton = { FocusText(stringResource(R.string.common_close), colors.onBackground) { onDismiss() } },
        )
    }
}
