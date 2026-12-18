package com.droiddeck.launcher

import android.os.Handler
import android.util.Log
import androidx.annotation.VisibleForTesting
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import com.droiddeck.launcher.session.ExperimentalProtons
import com.droiddeck.launcher.session.Onboarding
import com.droiddeck.launcher.session.FfmpegPatch
import com.droiddeck.launcher.session.ProtonExtras
import com.droiddeck.launcher.session.SteamClientPrefetch
import com.droiddeck.launcher.ui.ProtonRow
import com.droiddeck.launcher.session.SessionState
import com.droiddeck.launcher.session.SessionPhase
import com.droiddeck.launcher.frontend.AutoComponents
import com.droiddeck.launcher.runtime.LinuxRuntime
import com.droiddeck.launcher.runtime.LinuxRuntimeInstaller

internal class ProtonMenu(
    private val activity: android.app.Activity,
    private val ui: Handler,
    private val onInstalled: () -> Unit = {},
    private val onRemoved: () -> Unit = {},
    private val idle: () -> Boolean = { true },
) {
    private object Operation {
        val rows = mutableStateOf<List<ProtonRow>>(emptyList())
        val busyId = mutableStateOf<String?>(null)
        val stage = mutableStateOf<String?>(null)
        val percent = mutableIntStateOf(-1)
        val problem = mutableStateOf<String?>(null)
        val imported = mutableStateOf<Set<String>>(emptySet())
        val experimental = mutableStateOf<List<String>>(emptyList())
        val experimentalReleases = mutableStateOf<List<ExperimentalProtons.Release>>(emptyList())
        var fetchedReleases = emptyList<ExperimentalProtons.Release>()
        val checking = java.util.concurrent.atomic.AtomicBoolean(false)
    }
    var protonRows by Operation.rows
    var protonBusyId by Operation.busyId
    var protonStage by Operation.stage
    var protonPercent by Operation.percent
    var protonProblem by Operation.problem
    /** Folders of Proton builds the player imported (ProtonImport). */
    var protonImported by Operation.imported
    /** (tool, the tag asked for or null, progress) */
    @VisibleForTesting internal var installer: (ProtonExtras.Tool, String?, (String, Int) -> Unit) -> String? =
        { tool, want, progress -> ProtonExtras.install(activity, tool, progress, want) }
    /** The version picker's install: exactly (tool, tag), same download and checksum checks as [installer]. */
    @VisibleForTesting internal var pickInstaller: (ProtonExtras.Tool, String, (String, Int) -> Unit) -> String? =
        { tool, tag, progress -> ProtonExtras.install(activity, tool, progress, tag, exact = true) }
    var experimentalDirs by Operation.experimental
    var experimentalReleases by Operation.experimentalReleases
    @VisibleForTesting internal var latestCheck: (Boolean) -> Boolean = { force -> ProtonExtras.checkLatest(activity, force) }
    @VisibleForTesting internal var experimentalRefresh: () -> List<ExperimentalProtons.Release>? = { ExperimentalProtons.refresh(activity) }

    /** The player picked release [tag] of tool [id] in the version picker. */
    fun installVersion(id: String, tag: String) = installProton(id, want = tag, exact = true)

    /** [want]: the tag to install; null = the update the Proton list offers for it (the player tapped it), else the default.
     *  [exact]: the version picker's install of exactly [want]. */
    fun installProton(id: String, automatic: Boolean = false, want: String? = null, exact: Boolean = false) {
        val tool = ProtonExtras.tools.firstOrNull { it.id == id } ?: return
        val tag = want ?: runCatching { ProtonExtras.offer(activity, tool)?.tag }.getOrNull()
        if (protonBusyId != null || ProtonExtras.installInProgress || SessionState.running) return
        // The session script's request goes while the app downloads (no second download at a session start), and comes back when
        // this install fails: a player log (vivo MT8799) lost it that way after one dropped download, and no session asked again.
        val wasQueued = ProtonExtras.queued(activity, tool)
        ProtonExtras.unqueue(activity, tool)
        protonBusyId = id
        protonProblem = null
        protonStage = activity.getString(R.string.store_starting)
        protonPercent = -1
        Thread({
            val problem = runCatching {
                val progress: (String, Int) -> Unit = { label, value ->
                    if (tool.id == ProtonExtras.OWN) Onboarding.report(Onboarding.Step.PROTON, label, value)
                    ui.post { protonStage = label; protonPercent = value }
                }
                if (exact && tag != null) pickInstaller(tool, tag, progress) else installer(tool, tag, progress)
            }.getOrElse { it.message ?: it.javaClass.simpleName }
            if (problem == null && !automatic && tool.id == ProtonExtras.OWN) ProtonExtras.setDeclined(activity, false)
            if (tool.id == ProtonExtras.OWN) {
                if (problem == null) Onboarding.finish(Onboarding.Step.PROTON) else Onboarding.fail(Onboarding.Step.PROTON, problem)
                Onboarding.recheck(activity)
            }
            if (problem != null && wasQueued && ProtonExtras.installedAll(activity, tool).isEmpty()) {
                ProtonExtras.enqueue(activity, tool)
                Log.i("ProtonMenu", "${tool.id}: the app's install failed ($problem); the next session start asks for it again")
            }
            ui.post {
                protonProblem = problem
                protonBusyId = null
                protonStage = null
                protonPercent = -1
                refreshProtons()
                if (problem != null) {
                    if (automatic) Log.w("ProtonMenu", "auto-update ${tool.id}: $problem")
                    else android.widget.Toast.makeText(activity, problem, android.widget.Toast.LENGTH_LONG).show()
                }
                if (problem == null) onInstalled()
                if (automatic) ensureAutoUpdates()
            }
        }, "install-proton-$id").start()
    }

    /** Imports the Proton build the player picked ([open] gives its bytes); the result is a Toast. */
    fun importProton(open: () -> java.io.InputStream?) {
        if (protonBusyId != null || ProtonExtras.installInProgress || SessionState.running) return
        protonBusyId = IMPORT
        protonProblem = null
        protonStage = activity.getString(R.string.store_starting)
        protonPercent = -1
        Thread({
            val result = runCatching {
                val input = open() ?: error(activity.getString(R.string.comp_cannot_read))
                input.use { ProtonExtras.importBuild(activity, it) { label, value -> ui.post { protonStage = label; protonPercent = value } } }
            }
            val text = result.fold({ activity.getString(R.string.proton_import_done, it) }, { importMessage(it) })
            result.exceptionOrNull()?.let { Log.w("ProtonMenu", "import refused", it) }
            ui.post {
                protonProblem = if (result.isFailure) text else null
                protonBusyId = null
                protonStage = null
                protonPercent = -1
                refreshProtons()
                android.widget.Toast.makeText(activity, text, android.widget.Toast.LENGTH_LONG).show()
                if (result.isSuccess) onInstalled()
            }
        }, "import-proton").start()
    }

    private fun importMessage(e: Throwable): String {
        val why = (e as? com.droiddeck.launcher.session.ProtonImport.Refused)?.why ?: return e.message ?: e.javaClass.simpleName
        return activity.getString(importRefusal(why))
    }

    fun removeProton(id: String, dir: String? = null, older: Boolean = false) {
        if (id == IMPORT && dir != null) {
            if (protonBusyId != null || SessionState.running) return
            protonBusyId = id
            protonStage = activity.getString(R.string.main_removing_named, dir)
            Thread({
                ProtonExtras.removeImported(activity, dir)
                ui.post { protonBusyId = null; protonStage = null; refreshProtons() }
            }, "remove-imported-proton").start()
            return
        }
        val tool = ProtonExtras.tools.firstOrNull { it.id == id } ?: return
        if (protonBusyId != null || SessionState.running) return
        protonBusyId = id
        protonProblem = null
        protonStage = activity.getString(R.string.main_removing_named, dir ?: tool.name)
        protonPercent = -1
        Thread({
            if (older) ProtonExtras.removeOlder(activity, tool) else ProtonExtras.remove(activity, tool, dir)
            if (tool.id == ProtonExtras.OWN && ProtonExtras.installedAll(activity, tool).isEmpty()) ProtonExtras.setDeclined(activity, true)
            ui.post {
                protonBusyId = null
                protonStage = null
                refreshProtons()
            }
        }, "remove-proton-$id").start()
    }

    /** @VisibleForTesting: what "Restore original Proton files" runs (the tool count it restored). */
    @VisibleForTesting internal var restorer: () -> Int = { FfmpegPatch.restoreAll(activity) }

    /** "Restore original Proton files": puts back what MaliBridge's FFmpeg patch replaced in proton-cachyos (ledger 509); a Toast says what happened. */
    fun restoreOriginalFiles() {
        if (protonBusyId != null || ProtonExtras.installInProgress || SessionState.running) return
        protonBusyId = RESTORE
        protonProblem = null
        Thread({
            val result = runCatching { restorer() }
            result.exceptionOrNull()?.let { Log.w("ProtonMenu", "restore original files", it) }
            ui.post {
                protonBusyId = null
                refreshProtons()
                val text = result.fold({ n -> if (n > 0) activity.getString(R.string.proton_restore_done, n) else activity.getString(R.string.proton_restore_none) },
                    { activity.getString(R.string.proton_restore_failed) })
                android.widget.Toast.makeText(activity, text, android.widget.Toast.LENGTH_LONG).show()
            }
        }, "restore-proton-files").start()
    }

    fun installExperimental(work: ((String, Int) -> Unit) -> String?) {
        if (protonBusyId != null || ProtonExtras.installInProgress || SessionState.running) return
        protonBusyId = EXPERIMENTAL
        protonProblem = null
        protonStage = activity.getString(R.string.store_starting)
        protonPercent = -1
        Thread({
            val problem = runCatching {
                work { label, value -> ui.post { protonStage = label; protonPercent = value } }
            }.getOrElse { it.message ?: it.javaClass.simpleName }
            ui.post {
                protonProblem = problem
                protonBusyId = null
                protonStage = null
                protonPercent = -1
                refreshProtons()
                android.widget.Toast.makeText(activity, problem ?: activity.getString(R.string.xproton_installed), android.widget.Toast.LENGTH_LONG).show()
                if (problem == null) onInstalled()
            }
        }, "install-proton-experimental").start()
    }

    fun installExperimentalRelease(release: ExperimentalProtons.Release) {
        installExperimental { progress -> ExperimentalProtons.installRelease(activity, release, progress) }
    }

    fun removeExperimental(dir: String) {
        if (protonBusyId != null || SessionState.running) return
        protonBusyId = EXPERIMENTAL
        protonProblem = null
        protonStage = activity.getString(R.string.main_removing_named, dir)
        protonPercent = -1
        Thread({
            val removed = runCatching { ExperimentalProtons.remove(activity, dir) }.getOrDefault(false)
            ui.post {
                protonBusyId = null
                protonStage = null
                refreshProtons()
                if (!removed) android.widget.Toast.makeText(activity, activity.getString(R.string.xproton_remove_failed, dir), android.widget.Toast.LENGTH_LONG).show()
            }
        }, "remove-proton-experimental").start()
    }

    private fun refreshExperimental() {
        val installed = ExperimentalProtons.installed(activity)
        experimentalDirs = installed.map { it.dir }
        experimentalReleases = ExperimentalProtons.available(Operation.fetchedReleases, installed)
    }

    fun refreshProtons() {
        refreshExperimental()
        protonRows = ProtonExtras.offered(activity).map {
            val all = ProtonExtras.installedAll(activity, it)
            val offer = runCatching { ProtonExtras.offer(activity, it) }.getOrNull()
            ProtonRow(it.id, it.name, all.lastOrNull(), ProtonExtras.queued(activity, it), all, offer?.tag, offer?.neededFor)
        }
        protonImported = runCatching { ProtonExtras.importedDirs(activity) }.getOrDefault(emptySet())
    }

    fun checkUpdates(force: Boolean = false) {
        if (!Operation.checking.compareAndSet(false, true)) return
        Thread({
            val asked = runCatching { latestCheck(force) }.getOrDefault(false)
            val experimental = runCatching { experimentalRefresh() }.getOrNull()
            val published = ui.post {
                try {
                    val before = experimentalDirs
                    Operation.fetchedReleases = experimental ?: emptyList()
                    if (asked) refreshProtons() else refreshExperimental()
                    if (!experimentalDirs.containsAll(before)) onRemoved()
                } finally {
                    Operation.checking.set(false)
                }
                ensureAutoUpdates()
                ensureSteamClient()
            }
            if (!published) Operation.checking.set(false)
        }, "proton-updates").start()
    }

    /** Downloads the DroidDeck Proton archive while the runtime installs; the install step later finds it whole. */
    fun prefetchOwn() {
        val tool = ProtonExtras.tools.first { it.id == ProtonExtras.OWN }
        if (ProtonExtras.declined(activity) || ProtonExtras.installedAll(activity, tool).isNotEmpty() ||
            ProtonExtras.installInProgress || !AutoComponents.online(activity) || AutoComponents.firstRunHeldBack(activity)) return
        Thread({
            val problem = runCatching {
                ProtonExtras.prefetch(activity, tool) { label, value -> Onboarding.report(Onboarding.Step.PROTON, label, value) }
            }.getOrElse { it.message ?: it.javaClass.simpleName }
            if (problem == null) Onboarding.finish(Onboarding.Step.PROTON) else Onboarding.fail(Onboarding.Step.PROTON, problem)
            Onboarding.recheck(activity)
            ui.post { ensureAutoUpdates() }
        }, "proton-prefetch").start()
    }

    /** Fetches Steam's client in the background once the runtime exists, so the first Play does not wait for it. */
    fun ensureSteamClient() {
        // Nexus: WoW Forever starts through Battle.net without Steam, so its client is never fetched.
        if (com.droiddeck.launcher.core.Nexus.on) return
        if (activity.isFinishing || activity.isDestroyed || !idle() || SessionState.running || LinuxRuntimeInstaller.isBusy() ||
            SessionState.phase !in setOf(SessionPhase.IDLE, SessionPhase.FAILED) || !LinuxRuntime.isInstalled(activity) ||
            !AutoComponents.online(activity) || AutoComponents.firstRunHeldBack(activity) || SteamClientPrefetch.running()) return
        SteamClientPrefetch.start(
            activity,
            { mb -> activity.getString(if (mb > 0) R.string.onboarding_steam_downloading_mb else R.string.onboarding_steam_downloading, mb) },
            activity.getString(R.string.onboarding_steam_failed),
        )
    }

    internal fun ensureAutoUpdates(now: Long = System.currentTimeMillis(), tidied: Boolean = false) {
        if (activity.isFinishing || activity.isDestroyed || !idle() || protonBusyId != null ||
            ProtonExtras.installInProgress || ProtonExtras.prefetching || SessionState.running || LinuxRuntimeInstaller.isBusy() ||
            SessionState.phase !in setOf(SessionPhase.IDLE, SessionPhase.FAILED) ||
            !LinuxRuntime.isInstalled(activity) || !AutoComponents.online(activity)) return
        val firstInstall = !ProtonExtras.declined(activity) && ProtonExtras.installedAll(activity, ProtonExtras.tools.first { it.id == ProtonExtras.OWN }).isEmpty()
        if (if (firstInstall) AutoComponents.firstRunHeldBack(activity) else AutoComponents.unfavourable(activity)) return
        // Only DroidDeck-Proton builds that nothing uses go (ProtonExtras.removable): a build a game is on stays installed.
        if (!tidied && ProtonExtras.tidyNeeded(activity)) {
            protonBusyId = ProtonExtras.OWN
            protonProblem = null
            Thread({
                runCatching { ProtonExtras.tidy(activity) }.onFailure { Log.w("ProtonMenu", "tidy", it) }
                ui.post {
                    protonBusyId = null
                    refreshProtons()
                    ensureAutoUpdates(tidied = true)
                }
            }, "proton-tidy").start()
            return
        }
        val attempts = activity.getSharedPreferences("proton-auto-updates", android.content.Context.MODE_PRIVATE)
        val (tool, update) = ProtonExtras.tools.firstNotNullOfOrNull { tool ->
            val update = ProtonExtras.autoUpdate(activity, tool) ?: ProtonExtras.missing(activity, tool) ?: return@firstNotNullOfOrNull null
            val previous = attempts.getLong("${tool.id}.at", 0L)
            if (attempts.getString("${tool.id}.tag", null) != update || now - previous !in 0 until 15L * 60 * 1000) tool to update else null
        } ?: return
        attempts.edit().putString("${tool.id}.tag", update).putLong("${tool.id}.at", now).apply()
        Log.i("ProtonMenu", "installing ${tool.id} $update by itself (installed: ${ProtonExtras.installedAll(activity, tool).joinToString().ifEmpty { "none" }})")
        installProton(tool.id, automatic = true, want = update)
    }

    companion object {
        /** The busy id and remove id of imported builds (no tool row of their own). */
        const val IMPORT = "import"
        /** The busy id of upstream's experimental Proton builds (#2864/#2889). */
        const val EXPERIMENTAL = "experimental"
        /** The busy id of "Restore original Proton files". */
        const val RESTORE = "restore-files"

        fun importRefusal(why: com.droiddeck.launcher.session.ProtonImport.Refusal): Int = when (why) {
            com.droiddeck.launcher.session.ProtonImport.Refusal.FORMAT -> R.string.proton_import_format
            com.droiddeck.launcher.session.ProtonImport.Refusal.NOT_ONE_FOLDER -> R.string.proton_import_one_folder
            com.droiddeck.launcher.session.ProtonImport.Refusal.UNSAFE_PATH,
            com.droiddeck.launcher.session.ProtonImport.Refusal.UNSAFE_LINK,
            com.droiddeck.launcher.session.ProtonImport.Refusal.UNSUPPORTED_ENTRY -> R.string.proton_import_unsafe
            com.droiddeck.launcher.session.ProtonImport.Refusal.TOO_BIG -> R.string.proton_import_too_big
            com.droiddeck.launcher.session.ProtonImport.Refusal.NO_SPACE -> R.string.proton_import_no_space
            com.droiddeck.launcher.session.ProtonImport.Refusal.NOT_PROTON -> R.string.proton_import_not_proton
            com.droiddeck.launcher.session.ProtonImport.Refusal.WINLATOR -> R.string.proton_import_winlator
            com.droiddeck.launcher.session.ProtonImport.Refusal.X86_64 -> R.string.proton_import_x86
            com.droiddeck.launcher.session.ProtonImport.Refusal.NOT_ARM64 -> R.string.proton_import_not_arm64
            com.droiddeck.launcher.session.ProtonImport.Refusal.OWN_NAME -> R.string.proton_import_own_name
            com.droiddeck.launcher.session.ProtonImport.Refusal.RESERVED_NAME -> R.string.proton_import_reserved
            com.droiddeck.launcher.session.ProtonImport.Refusal.EXISTS -> R.string.proton_import_exists
            com.droiddeck.launcher.session.ProtonImport.Refusal.NAME_CLASH -> R.string.proton_import_name_clash
        }
    }
}
