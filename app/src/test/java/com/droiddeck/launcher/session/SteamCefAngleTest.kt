package com.droiddeck.launcher.session

import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

/** Steam's menus on the Mali bridge: the web helper on ANGLE's Vulkan backend with Chromium's own Vulkan compositing
 *  (droiddeck-session's DD_VKBRIDGE_CEF_ANGLE=vulkan) instead of ANGLE on OpenGL through zink. S10+ (Mali-G720), Big Picture,
 *  same 60 s sweep, K A A K: 84.4 / 54.7 / 57.8 / 84.0 fps (11-17). Job-manager Malis keep
 *  Steam's stock layout: a Mali-G78 showed a footer flicker with this layout (DroidDeck #2506) and no job-manager Mali has
 *  been shown either way. A player's own DD_VKBRIDGE_CEF_ANGLE (droiddeck-env) still wins: the default is left out when it is set. */
class SteamCefAngleTest {
    /** 11-25 (test89 v3.5 on a Mali-G720 tablet, Steam offline Big Picture): with this layout the Steam UI ran at ~12.7 fps
     *  idle and moving vs ~60 with Steam's stock layout (same kit, MENU-A/MENU-B), so the default is OFF on every GPU again;
     *  a player's DD_VKBRIDGE_CEF_ANGLE in droiddeck-env still turns it on. */
    @Test
    fun csfMalisKeepSteamsLayoutByDefault() {
        for (gpu in listOf("Mali-G720-Immortalis MC12", "Mali-G925-Immortalis MC12", "Mali-G615 MC6", "Mali-G615 MC2", "Mali-G610 MC6",
            "Mali-G710 MC10", "Mali-G1-Ultra MC12", "Mali-G720 MC8"))
            assertNull(gpu, SessionPrefs.steamCefAngleFor(gpu))
    }

    @Test
    fun jobManagerMalisAndOtherGpusKeepSteamsLayout() {
        for (gpu in listOf("Mali-G78 MP14", "Mali-G77 MC9", "Mali-G76 MC4", "Mali-G68 MC4", "Mali-G57 MC2", "Mali-G52 MC2",
            "Samsung Xclipse 940", "PowerVR D-Series DXT-48-1536 MC1", "Maleoon 910", ""))
            assertNull(gpu, SessionPrefs.steamCefAngleFor(gpu))
    }

    @Test
    fun theSessionPassesItUnlessThePlayerSetsItThemselves() {
        val service = File("src/main/java/com/droiddeck/launcher/session/SessionService.kt").let { if (it.exists()) it else File("app/" + it.path) }
        val text = service.readText()
        val body = text.substring(text.indexOf("private fun startVkBridge("))
        assertTrue(body.contains("SessionPrefs.steamCefAngleFor("))
        assertTrue(body.contains("guest.add(\"DD_VKBRIDGE_CEF_ANGLE=\$it\")"))
        assertTrue(body.contains("extraEnv().none { it.startsWith(\"DD_VKBRIDGE_CEF_ANGLE=\") }"))
    }
}
