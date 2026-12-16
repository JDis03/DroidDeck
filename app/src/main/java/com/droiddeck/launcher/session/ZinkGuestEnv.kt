package com.droiddeck.launcher.session

/** The Zink (Mesa GL on Vulkan) settings the guest session gets. */
object ZinkGuestEnv {
    /**
     * ZINK_DESCRIPTORS / ZINK_DEBUG lines for the guest.
     * @param lazy the zinkLazy setting (lazy descriptors, compact sets)
     * @param desktop a desktop (KDE Plasma) session
     * @param bridge Vulkan comes from the MaliBridge server (a Mali, PowerVR or other GPU driven through it)
     */
    fun lines(lazy: Boolean, desktop: Boolean, bridge: Boolean): List<String> {
        val out = mutableListOf<String>()
        val debug = mutableListOf<String>()
        if (lazy) {
            out.add("ZINK_DESCRIPTORS=lazy")
            debug.add("compact")
        }
        // Zink tracks render passes on its own for Arm's driver (and other tilers' drivers) to skip
        // attachment loads and stores. On the bridge's desktop, Firefox (WebRender) then drew its own
        // frames wrong: text, rounded corners and whole picture tiles missing (a G925 tablet,
        // Mali-G925 r49p1: 0 of 11 runs right with it, 4 of 4 without, a whole desktop session included;
        // players on Mali-G925 r49p1 and Mali-G2-Ultra r56p0). Off in desktop sessions only: Steam
        // sessions and D3D games (DXVK/vkd3d do not read ZINK_*) keep what they had.
        if (desktop && bridge) debug.add("norp")
        if (debug.isNotEmpty()) out.add("ZINK_DEBUG=" + debug.joinToString(","))
        return out
    }
}
