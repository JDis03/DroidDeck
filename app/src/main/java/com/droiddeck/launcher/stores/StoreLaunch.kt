package com.droiddeck.launcher.stores

import android.content.Context
import android.util.Log
import com.droiddeck.launcher.frontend.AddedGames
import com.droiddeck.launcher.frontend.Library
import java.io.File

object StoreLaunch {
    private const val TAG = "StoreLaunch"
    const val LAUNCHER = ".droiddeck-launch.bat"
    const val EPIC_CODE = ".droiddeck-epic-code"
    const val EPIC_ARGS = ".droiddeck-epic-args"
    /** Epic's ownership token for a game whose catalog asks for one (-epicovt); written per launch, removed after the game. */
    const val EPIC_OVT = ".droiddeck-epic-ovt"
    const val UBISOFT_LAUNCH = ".droiddeck-ubisoft.json"
    /** DroidDeck-Bionic's Wine has Android's root on Z:; that tool sets this to the guest's root as its Wine names it. */
    const val GUEST_ROOT = "DROIDDECK_GUEST_ROOT"
    private const val ROOT_VAR = "DD_R"
    private const val UBISOFT_SERVICE = "%$ROOT_VAR%\\usr\\local\\lib\\droiddeck-ubisoft\\droiddeck-upc.exe"
    const val EPIC_PARENT = "%$ROOT_VAR%\\usr\\local\\lib\\droiddeck-epic\\EpicGamesLauncher.exe"
    /** Per-game environment switch: 1 starts any Epic game under [EPIC_PARENT], 0 never does. */
    const val EPIC_PARENT_SWITCH = "DD_EPIC_PARENT"
    /** Epic app names whose launchers treat the game as unowned unless a process named EpicGamesLauncher.exe started it. */
    val EPIC_PARENT_TITLES = setOf(
        "9d2d0eb64d5c44529cece33fe2a46482", "8769e24080ea413b8ebca3f1b8c50951", "Heather",
        "c180bd9859624278aa20f1333918498a", "0828ecd4297c4f89bfcc45420e695b67",
        "e5f031908d2e460b8757387d1a136e48", "afd9f29c1af44610b9e0f9b69742e257",
    )
    const val EA_ENV = ".droiddeck-ea-env"
    /** A sleeping stand-in that the launch hook installs; older EA SDKs require a running Origin process. */
    const val EA_ORIGIN = "C:\\Program Files (x86)\\Origin\\Origin.exe"

    fun writeLauncher(folder: File, sidecar: StoreGameSidecar): StoreGameSidecar {
        val needs = sidecar.args.isNotEmpty() || sidecar.env.isNotEmpty() || sidecar.store == Store.EPIC || sidecar.store == Store.EA || sidecar.store == Store.UBISOFT || sidecar.store == Store.ROCKSTAR
        val file = File(folder, LAUNCHER)
        if (sidecar.store == Store.ROCKSTAR && java.nio.file.Files.isSymbolicLink(file.toPath())) return sidecar.copy(launcher = null)
        if (!needs) { file.delete(); return sidecar.copy(launcher = null) }
        file.writeText(launcherText(sidecar))
        return sidecar.copy(launcher = LAUNCHER)
    }

    fun launcherText(sidecar: StoreGameSidecar): String {
        val exe = sidecar.exe.replace('/', '\\')
        val dir = sidecar.workdir?.let { if (it.isEmpty()) "" else it.replace('/', '\\') }
            ?: exe.substringBeforeLast('\\', "")
        val lines = ArrayList<String>()
        lines += "@echo off"
        lines += if (sidecar.store == Store.ROCKSTAR) "setlocal DisableDelayedExpansion" else "setlocal"
        if (sidecar.store != Store.ROCKSTAR) lines += "rem Written by DroidDeck for ${sidecar.store.label}: ${sidecar.title}. Steam's shortcut runs this file."
        lines += "cd /d \"%~dp0$dir\""
        for ((k, v) in sidecar.env) if (ENV_NAME.matches(k)) lines += "set \"$k=${v.replace("\"", "")}\""
        val args = sidecar.args.joinToString(" ") { if (sidecar.store == Store.ROCKSTAR) batchArg(it) else quoteArg(it) }
        val run = "\"%~dp0$exe\"" + (if (args.isNotEmpty()) " $args" else "")
        if (sidecar.store == Store.EPIC || sidecar.store == Store.UBISOFT) {
            lines += "set \"$ROOT_VAR=Z:\""
            lines += "if defined $GUEST_ROOT set \"$ROOT_VAR=%$GUEST_ROOT%\""
        }
        if (sidecar.store == Store.EPIC) {
            lines += "set \"$PARENT_VAR=${if (sidecar.id in EPIC_PARENT_TITLES) "1" else ""}\""
            lines += "if \"%$EPIC_PARENT_SWITCH%\"==\"1\" set \"$PARENT_VAR=1\""
            lines += "if \"%$EPIC_PARENT_SWITCH%\"==\"0\" set \"$PARENT_VAR=\""
            lines += "if defined $PARENT_VAR set \"SteamAppId=\""
            lines += "if defined $PARENT_VAR if not exist \"$EPIC_PARENT\" set \"$PARENT_VAR=\""
            lines += "if defined $PARENT_VAR set $PARENT_VAR=\"$EPIC_PARENT\""
            val game = "%$PARENT_VAR% $run"
            lines += "if exist \"%~dp0$EPIC_ARGS\" goto client"
            lines += "set \"$CODE_VAR=\""
            lines += "if exist \"%~dp0$EPIC_CODE\" set /p $CODE_VAR=<\"%~dp0$EPIC_CODE\""
            lines += "if exist \"%~dp0$EPIC_CODE\" del \"%~dp0$EPIC_CODE\""
            lines += "if defined $CODE_VAR goto signed"
            lines += "if exist \"%~dp0$EPIC_OVT\" del \"%~dp0$EPIC_OVT\""
            lines += "$game %*"
            lines += "goto :eof"
            lines += ":signed"
            lines += "if exist \"%~dp0$EPIC_OVT\" goto signedovt"
            lines += "set \"$CODE_VAR=\" & $game -AUTH_LOGIN=unused -AUTH_PASSWORD=%$CODE_VAR% -AUTH_TYPE=exchangecode %*"
            lines += "goto :eof"
            lines += ":signedovt"
            lines += "set \"$CODE_VAR=\" & $game -AUTH_LOGIN=unused -AUTH_PASSWORD=%$CODE_VAR% -AUTH_TYPE=exchangecode -epicovt=\"%~dp0$EPIC_OVT\" %*"
            lines += "goto :eof"
            lines += ":client"
            lines += "set \"$CLIENT_VAR=\""
            lines += "set /p $CLIENT_VAR=<\"%~dp0$EPIC_ARGS\""
            lines += "del \"%~dp0$EPIC_ARGS\""
            lines += "if exist \"%~dp0$EPIC_CODE\" del \"%~dp0$EPIC_CODE\""
            lines += "if exist \"%~dp0$EPIC_OVT\" del \"%~dp0$EPIC_OVT\""
            lines += "set \"$CLIENT_VAR=\" & %$PARENT_VAR% \"%~dp0$exe\" %$CLIENT_VAR% %*"
        } else if (sidecar.store == Store.ROCKSTAR) {
            lines += "if not exist \"C:\\Program Files\\Rockstar Games\\Launcher\\launch.json\" goto direct"
            lines += "\"C:\\Program Files\\Rockstar Games\\Launcher\\Launcher.exe\""
            lines += "exit /b %errorlevel%"
            lines += ":direct"
            lines += run
        } else if (sidecar.store == Store.UBISOFT) {
            lines += "if not exist \"%~dp0$UBISOFT_LAUNCH\" goto direct"
            lines += "if not exist \"$UBISOFT_SERVICE\" goto direct"
            lines += "\"$UBISOFT_SERVICE\" \"%~dp0$UBISOFT_LAUNCH\""
            lines += "goto :eof"
            lines += ":direct"
            lines += run
        } else if (sidecar.store == Store.EA) {
            lines += "if not exist \"%~dp0$EA_ENV\" goto run"
            lines += "for /f \"usebackq tokens=1,* delims==\" %%a in (\"%~dp0$EA_ENV\") do set \"%%a=%%b\""
            lines += "del \"%~dp0$EA_ENV\""
            lines += ":run"
            lines += "if exist \"$EA_ORIGIN\" start \"\" \"$EA_ORIGIN\""
            lines += "$run %*"
            lines += "taskkill /f /im Origin.exe >nul 2>&1"
        } else {
            lines += run
        }
        return lines.joinToString("\r\n") + "\r\n"
    }

    private val ENV_NAME = Regex("[A-Za-z_][A-Za-z0-9_]*")

    private fun batchArg(arg: String): String {
        val quoted = StringBuilder("\"")
        var slashes = 0
        for (c in arg.filter { it >= ' ' && it != '\u007f' }) {
            if (c == '\\') { slashes++; continue }
            quoted.append("\\".repeat(if (c == '"') slashes * 2 + 1 else slashes)).append(c)
            slashes = 0
        }
        quoted.append("\\".repeat(slashes * 2)).append('"')
        return quoted.toString().map { c -> when (c) {
            '%' -> "%%"
            in "^&|<>()\"" -> "^$c"
            else -> c.toString()
        } }.joinToString("")
    }

    fun quoteArg(arg: String): String {
        val clean = arg.filter { it >= ' ' && it != '\u007f' }
        return if (' ' in clean && !clean.contains('"')) "\"$clean\"" else clean
    }

    private const val CODE_VAR = "DD_X"
    private const val CLIENT_VAR = "DD_A"
    private const val PARENT_VAR = "DD_P"

    fun installedGame(context: Context, store: Store, id: String): Library.SteamGame? {
        val folder = StoreInstallRoot.gameFolders(context).firstOrNull { folder ->
            StoreGameSidecar.read(folder)?.let { it.store == store && it.id == id && it.isInstalled } == true
        } ?: return null
        val game = AddedGames.single(context, folder.path) ?: return null
        return Library.addedGame(context, game)
    }

    fun adopt(folder: File, sidecar: StoreGameSidecar): StoreGameSidecar {
        if (sidecar.store !in listOf(Store.UBISOFT, Store.ROCKSTAR) || !sidecar.isInstalled) return sidecar
        if (sidecar.store == Store.ROCKSTAR && java.nio.file.Files.isSymbolicLink(File(folder, LAUNCHER).toPath())) return sidecar.copy(launcher = null)
        val wrongExe = !sidecar.exeFile(folder).isFile || sidecar.exe.contains("installer", ignoreCase = true) || sidecar.exe.contains("autorun", ignoreCase = true)
        val metadataExe = if (sidecar.store == Store.ROCKSTAR) com.droiddeck.launcher.stores.rockstar.RockstarMetadata.find(folder)?.exe
            ?.takeIf { File(folder, it).isFile && File(folder, it).canonicalPath.startsWith(folder.canonicalPath + File.separator) } else null
        val exe = metadataExe ?: if (wrongExe) StoreExe.pick(folder, null, sidecar.title).ifEmpty { sidecar.exe } else sidecar.exe
        if (exe == sidecar.exe && sidecar.launcher == LAUNCHER &&
            runCatching { File(folder, LAUNCHER).readText() }.getOrNull() == launcherText(sidecar)) return sidecar
        return runCatching { writeLauncher(folder, sidecar.copy(exe = exe)).also { it.write(folder) } }.getOrDefault(sidecar)
    }

    fun refreshLauncher(folder: File, sidecar: StoreGameSidecar) {
        if (sidecar.launcher != LAUNCHER) return
        val file = File(folder, LAUNCHER)
        val text = launcherText(sidecar)
        if (runCatching { file.readText() }.getOrNull() != text) {
            file.writeText(text)
            Log.i(TAG, "launcher rewritten for ${sidecar.id}")
        }
    }

    fun prepare(context: Context, store: Store, id: String, onReady: () -> Unit) {
        if (store != Store.EPIC) { onReady(); return }
        val app = context.applicationContext
        Thread({
            epicCode(app, id)
            StoresState.post(onReady)
        }, "stores-launch-prep").start()
    }

    /**
     * [written]: an exchange code is beside the game; [ovt]: Epic's ownership token "yes" (written), "no" (the catalog asks none),
     * "failed" (asked, not fetched), "unknown" (catalog not read), "n/a" (no code); [ms]: time to get them; [codeLength] only, never the code.
     */
    class CodeResult(val written: Boolean, val reason: String, val ovt: String = "n/a", val ms: Long = 0, val codeLength: Int = 0)

    fun epicCode(context: Context, id: String): CodeResult {
        val app = context.applicationContext
        val result = try {
            val folder = StoreInstallRoot.gameFolders(app).firstOrNull { f -> StoreGameSidecar.read(f)?.let { it.store == Store.EPIC && it.id == id } == true }
            val sidecar = folder?.let { StoreGameSidecar.read(it) }
            if (folder == null || sidecar == null) CodeResult(false, "not-installed")
            else {
                refreshLauncher(folder, sidecar)
                val support = StoresState.backend(Store.EPIC) as? EpicLaunchSupport
                if (support == null) CodeResult(false, "no-backend")
                else epicLaunchIn(app, folder, sidecar, support) { StoreAccounts.signedInAs(app, Store.EPIC) != null }
            }
        } catch (e: Exception) {
            CodeResult(false, "error-" + e.javaClass.simpleName)
        }
        val title = runCatching {
            StoreInstallRoot.gameFolders(app).firstNotNullOfOrNull { f -> StoreGameSidecar.read(f)?.takeIf { it.store == Store.EPIC && it.id == id }?.title }
        }.getOrNull()
        // The stores log (Send logs carries it), named by title: a 32-hex Epic id becomes '<redacted:key>' in a shared log.
        StoresState.logLine(epicLogLine(id, result, title), warn = !result.written && epicNotice(result) != null)
        if (result.reason == "sign-in-expired") StoresState.markSignInExpired(Store.EPIC)
        notify(app, id, result)
        return result
    }

    /**
     * What the Epic Games Launcher would hand the game, minted by the app right before it starts: an exchange code
     * (-AUTH_PASSWORD) and, for a game whose catalog sets OwnershipToken, Epic's ownership token (-epicovt). Both go into the game's
     * folder for the launcher .bat only; neither is logged.
     */
    fun epicLaunchIn(context: Context, folder: File, sidecar: StoreGameSidecar, support: EpicLaunchSupport, signedIn: () -> Boolean): CodeResult {
        val started = android.os.SystemClock.elapsedRealtime()
        val codeFile = File(folder, EPIC_CODE)
        val ovtFile = File(folder, EPIC_OVT)
        codeFile.delete()
        ovtFile.delete()
        val options = sidecar.epic
        if (!options.wantsCode) return CodeResult(false, if (options.offline) "offline" else "eos-off")
        val code = support.exchangeCode(context)
        if (code == null) {
            val reason = when {
                !signedIn() -> "signed-out"
                support.signInExpired(context) -> "sign-in-expired"
                else -> "exchange-failed"
            }
            return CodeResult(false, reason, ms = android.os.SystemClock.elapsedRealtime() - started)
        }
        codeFile.writeText(code)
        val namespace = sidecar.extra["namespace"].orEmpty()
        val item = sidecar.extra["catalogItemId"].orEmpty()
        val ovt = if (namespace.isEmpty() || item.isEmpty()) "unknown" else when (support.needsOwnershipToken(context, namespace, item)) {
            null -> "unknown"
            false -> "no"
            true -> {
                val bytes = runCatching { support.ownershipToken(context, namespace, item) }.getOrNull()
                if (bytes != null && bytes.isNotEmpty()) { ovtFile.writeBytes(bytes); "yes" } else "failed"
            }
        }
        return CodeResult(true, "ok", ovt, android.os.SystemClock.elapsedRealtime() - started, code.length)
    }

    fun epicLogLine(id: String, r: CodeResult, title: String? = null): String =
        "epic launch ${title?.takeIf { it.isNotBlank() }?.let { "\"$it\"" } ?: "id=$id"} code=${if (r.written) "yes" else "no"} reason=${r.reason} ms=${r.ms}" +
            (if (r.written) " len=${r.codeLength} ovt=${r.ovt}" else "")

    /** The message for a launch that will start without the player's Epic sign-in; null when the game is meant to (offline / EOS off). */
    fun epicNotice(r: CodeResult): Int? = when (r.reason) {
        "signed-out", "sign-in-expired" -> com.droiddeck.launcher.R.string.epic_launch_signed_out
        "exchange-failed", "no-backend" -> com.droiddeck.launcher.R.string.epic_launch_no_code
        else -> if (r.reason.startsWith("error-")) com.droiddeck.launcher.R.string.epic_launch_no_code else null
    }

    @Volatile private var lastNotice: Pair<String, Long>? = null

    private fun notify(app: Context, id: String, result: CodeResult) {
        val text = epicNotice(result) ?: return
        val now = android.os.SystemClock.elapsedRealtime()
        val last = lastNotice
        if (last != null && last.first == id && now - last.second < 60_000L) return
        lastNotice = id to now
        val title = runCatching {
            StoreInstallRoot.gameFolders(app).firstNotNullOfOrNull { f -> StoreGameSidecar.read(f)?.takeIf { it.store == Store.EPIC && it.id == id }?.title }
        }.getOrNull() ?: id
        android.os.Handler(android.os.Looper.getMainLooper()).post {
            android.widget.Toast.makeText(app, app.getString(text, title), android.widget.Toast.LENGTH_LONG).show()
        }
    }

    fun prepare(context: Context, game: Library.SteamGame, onReady: () -> Unit) {
        val store = Store.byId(game.source)
        val id = game.storeId
        if (store == null || id == null) { onReady(); return }
        prepare(context, store, id, onReady)
    }
}

interface EpicLaunchSupport {
    fun exchangeCode(context: Context): String?
    fun signInExpired(context: Context): Boolean
    /** The catalog's OwnershipToken attribute for the game; null when the catalog could not be read. */
    fun needsOwnershipToken(context: Context, namespace: String, catalogItemId: String): Boolean? = false
    /** Epic's ownership token for the signed-in account and the game, or null. */
    fun ownershipToken(context: Context, namespace: String, catalogItemId: String): ByteArray? = null
}
