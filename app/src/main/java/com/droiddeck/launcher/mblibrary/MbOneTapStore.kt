package com.droiddeck.launcher.mblibrary

import android.content.Context
import android.util.AtomicFile
import com.droiddeck.launcher.core.DeviceSupport
import com.droiddeck.launcher.frontend.SteamLaunchOptions
import com.droiddeck.launcher.gpu.AppVulkan
import com.droiddeck.launcher.gpu.VkBridgeComponent
import com.droiddeck.launcher.runtime.LinuxRuntime
import com.droiddeck.launcher.session.ComponentsManager
import com.droiddeck.launcher.session.GameEnvironmentStore
import com.droiddeck.launcher.session.KnownGames
import com.droiddeck.launcher.session.KnownGamesApply
import com.droiddeck.launcher.session.ProtonDefault
import com.droiddeck.launcher.session.SessionPrefs
import java.io.File

/** MbOneTap's stores for one Steam game on this device (call off the main thread). */
class MbOneTapStore(private val context: Context, private val appId: Int, private val profile: String) : MbOneTap.Store {
    private val id = appId.toString()

    private fun presetFile() = File(VkBridgeComponent.cacheDir(context), "presets/$id.env")

    /** The installed Proton a result names (id, folder or name), as the page resolved it before. */
    fun protonFor(name: String?): ComponentsManager.Proton? = name?.let { p ->
        val all = ComponentsManager.protons(context)
        all.firstOrNull { it.id == p || it.dir.name == p || it.name == p }
            ?: all.firstOrNull { MbOneTap.protonMatches(p, listOfNotNull(it.id, it.dir.name, it.name, toolName(it.dir))) }
    }

    /** The tool's Steam name: the version file's second word ("1793491067 DroidDeck-Proton-11-11.10"). */
    private fun toolName(dir: File): String? =
        runCatching { File(dir, "version").useLines { l -> l.firstOrNull()?.trim()?.split(Regex("\\s+"))?.getOrNull(1) } }.getOrNull()

    override fun proton(): MbOneTap.ProtonWas {
        val all = ProtonDefault.gameChoices(context)
        return MbOneTap.ProtonWas(all.containsKey(profile), all[profile])
    }

    override fun setProton(dir: String?, previous: MbOneTap.ProtonWas?) {
        if (dir != null) {
            ProtonDefault.requestGame(context, profile, checkNotNull(protonFor(dir)) { "Proton $dir is not installed" })
            return
        }
        if (previous == null || !previous.present) { ProtonDefault.forgetGame(context, profile); return }
        // the earlier pick; if that Proton is gone now, the game follows the default (said in the log, nothing to crash on)
        val back = previous.choice?.let { c -> ComponentsManager.protons(context).firstOrNull { it.valve == c.valve && it.dir.name == c.dir } }
        if (previous.choice != null && back == null) android.util.Log.w("MbOneTap", "undo: the earlier Proton ${previous.choice.dir} is not installed any more; the game follows the default")
        ProtonDefault.requestGame(context, profile, back)
    }

    override fun setLaunch(options: String, expected: String): Boolean =
        SteamLaunchOptions.set(context, appId, options, expected) == SteamLaunchOptions.Saved.YES

    override fun preset(): String? = presetFile().takeIf { it.isFile }?.readText()

    override fun setPreset(text: String?) {
        val f = presetFile()
        if (text == null) { check(!f.exists() || f.delete()) { "could not delete ${f.name}" }; return }
        writeAtomic(f, text)
    }

    override fun dxvk(): String? = ComponentsManager.gameComponents(context, id)["dxvk"]

    override fun setDxvk(file: String?) = ComponentsManager.setGameComponent(context, id, "dxvk", file)

    override fun fetchDxvk(file: String): String? =
        if (ComponentsManager.hasPackage(context, file)) null else ComponentsManager.fetchPackage(context, "dxvk", file, "Dxvk-Linux")

    override fun env(key: String): MbOneTap.EnvWas {
        val e = GameEnvironmentStore.read(context).games[id].orEmpty()
        return MbOneTap.EnvWas(e.containsKey(key), e[key])
    }

    override fun setEnv(key: String, was: MbOneTap.EnvWas) {
        GameEnvironmentStore.update(context) { config ->
            val e = config.games[id].orEmpty().toMutableMap()
            if (was.present) e[key] = was.value else e.remove(key)
            config.withEntries(id, e)
        }
    }

    private fun recordFile() = File(LinuxRuntime.rootDir(context), RECORD)

    override fun record(): String? = MbOneTap.recordOf(recordFile().takeIf { it.isFile }?.readText(), id)

    override fun setRecord(json: String?) {
        val f = recordFile()
        val text = MbOneTap.recordFile(f.takeIf { it.isFile }?.readText(), id, json)
        if (json == null && MbOneTap.recordEmpty(text)) { check(!f.exists() || f.delete()) { "could not delete ${f.name}" }; return }
        writeAtomic(f, text)
    }

    private fun journalFile() = File(context.filesDir, "malibridge-library/$JOURNAL")

    /** This game's undo journal entry (what the last Apply changed and the values before it), or null. */
    fun journal(): MbOneTap.Applied? =
        MbOneTap.appliedOf(MbOneTap.recordOf(journalFile().takeIf { it.isFile }?.readText(), id))

    fun setJournal(a: MbOneTap.Applied?) {
        val f = journalFile()
        val text = MbOneTap.recordFile(f.takeIf { it.isFile }?.readText(), id, a?.takeIf { it.any }?.let(MbOneTap::appliedJson))
        if (MbOneTap.recordEmpty(text)) { check(!f.exists() || f.delete()) { "could not delete ${f.name}" }; return }
        writeAtomic(f, text)
    }

    private fun writeAtomic(file: File, text: String) {
        check(file.parentFile!!.isDirectory || file.parentFile!!.mkdirs()) { "no folder for ${file.name}" }
        val a = AtomicFile(file)
        val out = a.startWrite()
        try {
            out.write(text.toByteArray())
            a.finishWrite(out)
        } catch (e: Exception) {
            a.failWrite(out)
            throw e
        }
    }

    /** What this device is, for MbOneTap's rules, with this game's known-games row (if any) for this device. */
    fun device(): MbOneTap.Device {
        val bridge = DeviceSupport.vkBridge(context)
        val vk = runCatching { AppVulkan.detect(context) }.getOrNull()
        val protonDxvk = SessionPrefs.bridgeProtonDxvk(context)
        val row = runCatching { KnownGamesApply.table(context)?.let { KnownGames.resolve(it, id, KnownGamesApply.device(context)) } }.getOrNull()
        return MbOneTap.Device(
            bridge = bridge,
            vulkanKnown = vk != null,
            dxvkCap = if (bridge) ComponentsManager.bridgeDxvkCap(vk) else null,
            dxvkManaged = ComponentsManager.dxvkPickedByDroidDeck(context),
            protonDxvk = protonDxvk,
            knownGameDxvk = row?.fields?.get(KnownGames.DXVK)?.takeIf { !(bridge && protonDxvk) }
                ?.removePrefix("dxvk-")?.removeSuffix("-linux.wcp"),
            knownGameBridge = row?.fields?.containsKey(KnownGames.BRIDGE) == true,
        )
    }

    companion object {
        /** Read by droiddeck-game-env for the start's "MaliBridge settings for <game>" line. */
        const val RECORD = "root/.local/share/droiddeck-compat/malibridge-settings.json"
        /** Per game: what the last Apply changed and the values before it, so Undo survives leaving the page, a restart or a kill mid-Apply. */
        const val JOURNAL = "onetap-undo.json"
    }
}
