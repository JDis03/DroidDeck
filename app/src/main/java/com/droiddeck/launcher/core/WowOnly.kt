package com.droiddeck.launcher.core

import com.droiddeck.launcher.BuildConfig

/**
 * Nexus: a WoW-only build (BuildConfig.WOW_ONLY) shows Battle.net and WoW Forever+ alone and sets up no Steam client.
 * Unit tests cover the whole app: Gradle sets droiddeck.fullApp for them, and a test of the WoW-only paths sets [on].
 */
object WowOnly {
    @Volatile var on: Boolean = BuildConfig.WOW_ONLY && System.getProperty("droiddeck.fullApp") == null
}
