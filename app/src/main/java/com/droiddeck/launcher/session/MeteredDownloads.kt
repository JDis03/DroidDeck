package com.droiddeck.launcher.session

import android.content.Context
import com.droiddeck.launcher.runtime.LinuxRuntime
import java.io.File

/**
 * Big downloads at session start (the Linux runtime, an interrupted package, the desktop package, DroidDeck-Proton,
 * Steam's own client) ask once on mobile data before they begin. PIXEL-REAL-RESULT-20261110: the ~3 GB runtime
 * started on cellular with no check. Wi-Fi and other unmetered networks are unchanged. The metered test is the same
 * one AutoComponents uses for automatic Proton updates (ConnectivityManager.isActiveNetworkMetered).
 */
object MeteredDownloads {
    data class Needs(val runtime: Boolean, val resume: Boolean, val desktop: Boolean, val proton: Boolean, val steamClient: Boolean) {
        val any get() = runtime || resume || desktop || proton || steamClient
    }

    /** The player answered "Download now" in this start: no second mobile-data question until the next start
     *  (CompatInstall's in-session DroidDeck-Proton question reads it too). */
    @Volatile var acceptedThisStart = false
        private set

    fun accept() { acceptedThisStart = true }

    /** A new session start: the next big download on mobile data is asked about again. */
    fun newStart() { acceptedThisStart = false }

    fun shouldAsk(metered: Boolean, needs: Needs, acceptedThisStart: Boolean): Boolean =
        metered && needs.any && !acceptedThisStart

    /** Part keys in the order they download: runtime (also an interrupted package), desktop, proton, steam. */
    fun parts(needs: Needs): List<String> = buildList {
        if (needs.runtime || needs.resume) add("runtime")
        if (needs.desktop) add("desktop")
        if (needs.proton) add("proton")
        if (needs.steamClient) add("steam")
    }

    fun metered(context: Context): Boolean =
        runCatching { context.getSystemService(android.net.ConnectivityManager::class.java)?.isActiveNetworkMetered }.getOrNull() == true

    /** Steam's arm64 client (about 360 MB) is fetched by the session on its first start; its folder is there afterwards. */
    fun steamClientMissing(context: Context): Boolean =
        !File(LinuxRuntime.rootDir(context), "root/.local/share/Steam/steamrtarm64").isDirectory
}
