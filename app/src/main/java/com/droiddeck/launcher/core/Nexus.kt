package com.droiddeck.launcher.core

import com.droiddeck.launcher.BuildConfig

/**
 * Nexus, the WoW Forever app built from this branch (applicationId io.github.jdis03.nexus, BuildConfig.NEXUS): one Play page,
 * a first run without Steam and WoW's own touch defaults. The rest of DroidDeck stays in the code, only out of sight; any
 * other applicationId builds DroidDeck as before.
 */
object Nexus {
    /** Unit tests describe DroidDeck's own screens (app/build.gradle sets nexus.tests); a test of the WoW app sets this. */
    @Volatile var on: Boolean = BuildConfig.NEXUS && System.getProperty("nexus.tests") != "droiddeck"
}
