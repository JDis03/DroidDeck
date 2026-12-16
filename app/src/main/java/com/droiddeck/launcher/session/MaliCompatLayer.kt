package com.droiddeck.launcher.session

/**
 * DroidDeck 0.7.0 stages its Mali compat Vulkan layer (VK_LAYER_DROIDDECK_mali_compat, tools/venus/layer) as an IMPLICIT
 * layer on every non-Adreno device, and it turns itself on in every Wine process. It is made for the Venus route. In a
 * MaliBridge session it would sit between every game and the bridge's own ICD, so the bridge session keeps it out:
 * DROIDDECK_MALI_COMPAT_DISABLE=1 is the manifest's disable_environment (the Vulkan loader does not load the layer at all),
 * DROIDDECK_MALI_COMPAT=0 also keeps it idle should an older manifest without that key be on disk.
 */
object MaliCompatLayer {
    val BRIDGE_ENV: List<String> = listOf("DROIDDECK_MALI_COMPAT_DISABLE=1", "DROIDDECK_MALI_COMPAT=0")
    const val BRIDGE_LINE = "vkbridge: Mali compat layer off (VK_LAYER_DROIDDECK_mali_compat is for the Venus route; the bridge's own ICD serves games)"

    /** The env a session adds for the layer: the bridge env on a bridge session, nothing otherwise. */
    fun env(bridge: Boolean): List<String> = if (bridge) BRIDGE_ENV else emptyList()
}
