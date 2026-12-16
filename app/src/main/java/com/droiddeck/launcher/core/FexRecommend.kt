package com.droiddeck.launcher.core

/**
 * One-time "FEX settings to recommended" migration (for one help-thread test build): OFF unless the build bakes
 * DD_FEX_RECOMMEND_ONCE=1 (BuildConfig.FEX_RECOMMEND_ONCE). The global preset becomes PERFORMANCE_TSO, a per-game preset that is
 * plain PERFORMANCE (TSO off) is cleared so the game follows the global, every other per-game pick is left as it is. Pure: the caller
 * stores the result once (marker file) and writes [Result.line] to session.log.
 */
object FexRecommend {
    const val TARGET = "PERFORMANCE_TSO"

    class Result(val global: String, val config: GameEnvironment.Config, val cleared: List<String>, val line: String)

    fun migrate(enabled: Boolean, alreadyDone: Boolean, global: String, config: GameEnvironment.Config): Result? {
        if (!enabled || alreadyDone) return null
        val cleared = ArrayList<String>()
        val kept = ArrayList<String>()
        var out = config
        for (scope in config.games.keys.sorted()) {
            if (!GameEnvironment.validScope(scope)) continue
            when (val preset = GameEnvironment.gameFexPreset(config, scope)) {
                null -> {}
                "PERFORMANCE" -> { out = GameEnvironment.withGameFexPreset(out, scope, null); cleared += scope }
                GameEnvironment.CUSTOM_FEX_PRESET -> kept += "$scope (custom)"
                else -> kept += "$scope ($preset)"
            }
        }
        val line = "FEX settings set to recommended: global $global -> $TARGET; per-game cleared: " +
            (cleared.joinToString(", ").ifEmpty { "none" }) + "; kept: " + (kept.joinToString(", ").ifEmpty { "none" })
        return Result(TARGET, out, cleared, line)
    }
}
