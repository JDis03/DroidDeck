package com.droiddeck.launcher.session

import java.io.File

object SteamGameProcess {
    /* Steam's own pre-launch helpers run under the reaper with the game's AppId too (F9, S10+ 11-08: Sekiro's first launch, "reaper
     * SteamLaunch AppId=814380 Install=1 -- ... proton run iscriptevaluator.exe"): the install-script evaluator and the service helper
     * (legacycompat steamservice.exe /runfunc). Taken for the game, the return-after-game watch saw it end and asked the client to exit
     * while Steam was still at its shader-cache prompt. */
    private val HELPER = Regex("(?i)(^|[/\\\\])(iscriptevaluator|steamservice)\\.exe$")

    fun matches(cmdline: ByteArray): Boolean {
        val args = String(cmdline).split('\u0000')
        if (args.any { it == "Install=1" || HELPER.containsMatchIn(it) }) return false
        for (i in args.indices) {
            if (args[i] == "waitforexitandrun") return true
            if (args[i] == "SteamLaunch" && args.getOrNull(i + 1)?.startsWith("AppId=") == true) return true
        }
        return false
    }

    fun running(proc: File = File("/proc")): Boolean = find(proc) != null

    /** The Steam AppId of a game process: the reaper's 'AppId=N' argument, else SteamAppId in its environment; null when neither (or 0). */
    fun appIdOf(cmdline: ByteArray, environ: ByteArray?): Long? {
        String(cmdline).split('\u0000').firstNotNullOfOrNull { a -> a.removePrefix("AppId=").takeIf { it != a }?.toLongOrNull() }
            ?.takeIf { it > 0 }?.let { return it }
        return environ?.let { String(it).split('\u0000') }
            ?.firstNotNullOfOrNull { e -> e.removePrefix("SteamAppId=").takeIf { it != e }?.toLongOrNull() }?.takeIf { it > 0 }
    }

    /** The pid of a running Steam game process under [proc], or null: one walk of every process. */
    fun find(proc: File = File("/proc")): String? = proc.listFiles()?.firstOrNull { p ->
        p.name.all(Char::isDigit) && runCatching { File(p, "cmdline").readBytes() }.getOrNull()?.let(::matches) == true
    }?.name

    /** For a periodic check (DiagShots, test30): once a game is found, only its own cmdline is read again; the whole of /proc is
     *  walked only while no game is known (T29: a full walk every 10 s while the game ran). [scans] counts the walks. */
    class Tracker(private val proc: File = File("/proc")) {
        private var pid: String? = null
        var scans = 0
            private set

        fun running(): Boolean {
            pid?.let { known ->
                if (runCatching { File(proc, "$known/cmdline").readBytes() }.getOrNull()?.let(::matches) == true) return true
                pid = null
            }
            scans++
            pid = find(proc)
            return pid != null
        }

        /** The AppId of the game [running] last found (SHOT-FIX: the window gamescope focuses must be this game's), or null. */
        fun appId(): Long? {
            val known = pid ?: return null
            val cmdline = runCatching { File(proc, "$known/cmdline").readBytes() }.getOrNull() ?: return null
            return appIdOf(cmdline, runCatching { File(proc, "$known/environ").readBytes() }.getOrNull())
        }
    }

    private fun steamAppIdForGameId(gameId: String): String? {
        if (gameId.isEmpty() || !gameId.all(Char::isDigit)) return null

        val numericId = gameId.toULongOrNull() ?: return null
        val appId = if (numericId > UInt.MAX_VALUE.toULong()) {
            numericId shr 32
        } else {
            numericId
        }

        return appId.takeIf { it != 0uL }?.toString()
    }

    fun matches(cmdline: ByteArray, gameId: String): Boolean {
        val expectedAppId = steamAppIdForGameId(gameId) ?: return false
        val args = String(cmdline).split('\u0000')
        // ours (F9): Steam's install-script evaluator and service helper run under the reaper with the game's AppId too
        if (args.any { HELPER.containsMatchIn(it) }) return false

        for (i in args.indices) {
            if (args[i] == "SteamLaunch") {
                val appId = args.getOrNull(i + 1)
                    ?.takeIf { it.startsWith("AppId=") }
                    ?.removePrefix("AppId=")
                val launchOptions = args.drop(i + 2).takeWhile { it != "--" }

                if (appId == expectedAppId && "Install=1" !in launchOptions) return true
            }

            if (args[i] == "-applaunch" &&
                args.getOrNull(i + 1) == expectedAppId
            ) {
                return true
            }
        }

        return false
    }

    fun running(gameId: String, proc: File = File("/proc")): Boolean = runningPid(gameId, null, proc) != null

    fun runningPid(gameId: String, known: String?, proc: File = File("/proc")): String? {
        if (known != null && runs(File(proc, known), gameId)) return known
        return proc.listFiles()?.firstOrNull { p -> p.name.all(Char::isDigit) && runs(p, gameId) }?.name
    }

    private fun runs(process: File, gameId: String): Boolean =
        runCatching { File(process, "cmdline").readBytes() }.getOrNull()?.let { matches(it, gameId) } == true

    // A front end that resumes a player by launching the same game again would otherwise have Steam
    // start it a second time, which Steam answers with "Game already running".
    fun alreadyRunning(requested: String, current: String?, proc: File = File("/proc")): Boolean {
        val appId = steamAppIdForGameId(requested) ?: return false
        return appId == steamAppIdForGameId(current.orEmpty()) && running(requested, proc)
    }
}
