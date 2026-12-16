package com.droiddeck.launcher.mblibrary

/**
 * The launch settings the game page recommends: from the best result on this device (or a similar GPU) that carries any.
 * Results carry resolution, MaliBridge mode, Proton, translation layer, in-game settings and the Steam launch
 * options they used. Proton, launch options (only after the player saw what changes), the MaliBridge mode and a translation layer
 * the app can set (a DXVK with its version, WineD3D) are one-tap, per game (MbOneTap);
 * resolution and in-game settings are shown for the player to set.
 * Results from other GPUs are no advice for this device: none.
 */
object MbRecommend {
    enum class Kind { PROTON, LAUNCH, RESOLUTION, MODE, LAYER, IN_GAME }

    class Item(val kind: Kind, val value: String, val oneTap: Boolean)

    class Plan(val from: Result, val items: List<Item>) {
        val proton: String? get() = items.firstOrNull { it.kind == Kind.PROTON }?.value
        val launch: String? get() = items.firstOrNull { it.kind == Kind.LAUNCH }?.value
        val canApply: Boolean get() = items.any { it.oneTap }
    }

    /** What applying [wanted] would change in this game's launch options [now]. */
    class LaunchChange(val now: String, val wanted: String)

    /** Null when nothing changes, nothing is recommended, or this game's own options could not be read (never overwritten blind). */
    fun launchChange(now: String?, wanted: String?): LaunchChange? {
        val w = wanted?.trim()?.ifEmpty { null } ?: return null
        val n = now ?: return null
        return if (n.trim() == w) null else LaunchChange(n, w)
    }

    fun of(v: GameView): Plan? {
        if (v.badge != Badge.YOURS && v.badge != Badge.SIMILAR) return null
        for (r in v.listed) {
            val s = r.settings ?: continue
            val items = listOfNotNull(
                s.proton?.let { Item(Kind.PROTON, it, true) },
                s.launch?.takeIf { it.isNotBlank() }?.let { Item(Kind.LAUNCH, it.trim(), true) },
                s.res?.let { Item(Kind.RESOLUTION, it, false) },
                s.mode?.let { Item(Kind.MODE, it, MbOneTap.modeOf(it) != null) },
                s.layer?.let { Item(Kind.LAYER, it, MbOneTap.layerOf(it) != null) },
                s.inGame?.let { Item(Kind.IN_GAME, it, false) },
            )
            if (items.isNotEmpty()) return Plan(r, items)
        }
        return null
    }
}
