package com.droiddeck.launcher.session

import android.content.Context
import android.util.Log
import com.droiddeck.launcher.BuildConfig
import com.droiddeck.launcher.core.FexRecommend
import java.io.File

/**
 * Applies [FexRecommend] once per install, only on a build that bakes DD_FEX_RECOMMEND_ONCE=1 (BuildConfig.FEX_RECOMMEND_ONCE, default
 * false: every other build returns null without reading anything). Runs before the game environment is published at the session
 * start; the marker file is written after the settings are saved, so a crash in between runs it again, never half. Returns the one
 * session.log line, or null.
 */
object FexRecommendOnce {
    private const val MARKER = "fex-recommend-once.done"

    fun apply(context: Context, enabled: Boolean = BuildConfig.FEX_RECOMMEND_ONCE): String? {
        if (!enabled) return null
        val marker = File(context.filesDir, MARKER)
        val result = FexRecommend.migrate(true, marker.exists(), SessionPrefs.fexPreset(context), GameEnvironmentStore.read(context))
            ?: return null
        GameEnvironmentStore.save(context, result.config)
        SessionPrefs.setFexPreset(context, result.global)
        runCatching { marker.writeText(result.line + "\n") }.onFailure { Log.w("FexRecommendOnce", "marker not written", it) }
        return result.line
    }
}
