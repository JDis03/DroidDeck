package com.droiddeck.launcher.stores

import android.content.Context
import com.droiddeck.launcher.R
import java.io.File
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

/**
 * EPIC-DIRECT (a player log + 11-08 screenshot "Please use the Epic launcher to start the game"): an Epic game starts without the
 * Epic Games Launcher, with the sign-in the launcher would give it: an exchange code, plus Epic's ownership token for the games whose
 * catalog asks for one. The code and the token never reach a log; a launch without a sign-in says so instead of leaving the player
 * with only the game's own Epic dialog.
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class EpicDirectLaunchTest {
    @get:Rule val tmp = TemporaryFolder()
    private val app: Context get() = RuntimeEnvironment.getApplication()

    private val code = "FAKEexchangeCODE0123456789abcd"
    private val token = byteArrayOf(0x01, 0x7f, 0x00, -1, 0x42)
    private val sidecar = StoreGameSidecar(
        Store.EPIC, "Fig", "Mortal Shell", "MortalShell.exe", launcher = StoreLaunch.LAUNCHER,
        args = listOf("-EpicPortal", "-epicapp=Fig"), extra = mapOf("namespace" to "ns1", "catalogItemId" to "item1"),
    )

    private class Fake(
        val code: String?,
        val needs: Boolean?,
        val token: ByteArray?,
        val expired: Boolean = false,
    ) : EpicLaunchSupport {
        var codeCalls = 0
        var tokenAsked: Pair<String, String>? = null
        override fun exchangeCode(context: Context): String? { codeCalls++; return code }
        override fun signInExpired(context: Context): Boolean = expired
        override fun needsOwnershipToken(context: Context, namespace: String, catalogItemId: String): Boolean? = needs
        override fun ownershipToken(context: Context, namespace: String, catalogItemId: String): ByteArray? {
            tokenAsked = namespace to catalogItemId
            return token
        }
    }

    private fun folder(): File = tmp.newFolder("Mortal Shell")

    @Test fun aSignedInLaunchGetsTheCodeAndTheOwnershipTokenAndTheLogNamesOnlyTheirSize() {
        val dir = folder()
        val fake = Fake(code, needs = true, token = token)
        val result = StoreLaunch.epicLaunchIn(app, dir, sidecar, fake, signedIn = { true })
        assertTrue(result.written)
        assertEquals("ok", result.reason)
        assertEquals("yes", result.ovt)
        assertEquals(code, File(dir, StoreLaunch.EPIC_CODE).readText())
        assertArrayEquals(token, File(dir, StoreLaunch.EPIC_OVT).readBytes())
        assertEquals("ns1" to "item1", fake.tokenAsked)
        val line = StoreLaunch.epicLogLine("Fig", result)
        assertTrue(line, line.contains("code=yes reason=ok"))
        assertTrue(line, line.contains("len=${code.length}"))
        assertTrue(line, line.contains("ovt=yes"))
        assertTrue(line, Regex("ms=[0-9]+").containsMatchIn(line))
        assertFalse(line, line.contains(code))
        assertFalse(line, line.contains("FAKE"))
        assertNull(StoreLaunch.epicNotice(result))
    }

    @Test fun aGameWhoseCatalogAsksNoTokenGetsOnlyTheCode() {
        val dir = folder()
        File(dir, StoreLaunch.EPIC_OVT).writeBytes(byteArrayOf(9, 9))
        val fake = Fake(code, needs = false, token = token)
        val result = StoreLaunch.epicLaunchIn(app, dir, sidecar, fake, signedIn = { true })
        assertTrue(result.written)
        assertEquals("no", result.ovt)
        assertNull(fake.tokenAsked)
        assertFalse("a token left from an earlier launch is never handed on", File(dir, StoreLaunch.EPIC_OVT).exists())
        assertEquals(code, File(dir, StoreLaunch.EPIC_CODE).readText())
    }

    @Test fun aTokenThatCannotBeFetchedStillStartsTheGameSignedIn() {
        val dir = folder()
        val result = StoreLaunch.epicLaunchIn(app, dir, sidecar, Fake(code, needs = true, token = null), signedIn = { true })
        assertTrue(result.written)
        assertEquals("ok", result.reason)
        assertEquals("failed", result.ovt)
        assertFalse(File(dir, StoreLaunch.EPIC_OVT).exists())
        assertTrue(StoreLaunch.epicLogLine("Fig", result).contains("ovt=failed"))
        val unknown = StoreLaunch.epicLaunchIn(app, folder2(), sidecar, Fake(code, needs = null, token = token), signedIn = { true })
        assertEquals("catalog not read: no token asked", "unknown", unknown.ovt)
    }

    private fun folder2(): File = tmp.newFolder("Other")

    @Test fun signedOutSaysSoInsteadOfAStartWithoutSignIn() {
        val dir = folder()
        File(dir, StoreLaunch.EPIC_OVT).writeBytes(byteArrayOf(1))
        val result = StoreLaunch.epicLaunchIn(app, dir, sidecar, Fake(null, needs = true, token = token), signedIn = { false })
        assertFalse(result.written)
        assertEquals("signed-out", result.reason)
        assertFalse(File(dir, StoreLaunch.EPIC_CODE).exists())
        assertFalse(File(dir, StoreLaunch.EPIC_OVT).exists())
        assertEquals(R.string.epic_launch_signed_out, StoreLaunch.epicNotice(result))
        val expired = StoreLaunch.epicLaunchIn(app, dir, sidecar, Fake(null, needs = true, token = token, expired = true), signedIn = { true })
        assertEquals("sign-in-expired", expired.reason)
        assertEquals(R.string.epic_launch_signed_out, StoreLaunch.epicNotice(expired))
        val failed = StoreLaunch.epicLaunchIn(app, dir, sidecar, Fake(null, needs = true, token = token), signedIn = { true })
        assertEquals("exchange-failed", failed.reason)
        assertEquals(R.string.epic_launch_no_code, StoreLaunch.epicNotice(failed))
        val text = app.getString(R.string.epic_launch_signed_out, "Mortal Shell")
        assertTrue(text, text.contains("Mortal Shell"))
        assertFalse(text, text.contains("launcher", ignoreCase = true))
    }

    @Test fun offlineOrEosOffGamesAreUnchangedAndQuiet() {
        val dir = folder()
        val fake = Fake(code, needs = true, token = token)
        val off = StoreLaunch.epicLaunchIn(app, dir, sidecar.copy(epic = EpicOptions(eos = false)), fake, signedIn = { true })
        assertFalse(off.written)
        assertEquals("eos-off", off.reason)
        assertEquals(0, fake.codeCalls)
        assertNull(StoreLaunch.epicNotice(off))
        val offline = StoreLaunch.epicLaunchIn(app, dir, sidecar.copy(epic = EpicOptions(offline = true)), fake, signedIn = { true })
        assertEquals("offline", offline.reason)
        assertNull(StoreLaunch.epicNotice(offline))
        assertFalse(File(dir, StoreLaunch.EPIC_CODE).exists())
        assertFalse(File(dir, StoreLaunch.EPIC_OVT).exists())
    }

    @Test fun theLauncherPassesTheTokenFileOnlyWhenThereIsOne() {
        val text = StoreLaunch.launcherText(sidecar.copy(exe = "Binaries/Win64/Game.exe"))
        val lines = text.split("\r\n")
        // Upstream #2932: every start runs under the %DD_P% stand-in (empty unless the title needs it) and passes Steam's %*.
        val run = "%DD_P% \"%~dp0Binaries\\Win64\\Game.exe\" -EpicPortal -epicapp=Fig"
        val signed = lines.indexOf(":signed")
        assertTrue(signed > 0)
        assertEquals("if exist \"%~dp0.droiddeck-epic-ovt\" goto signedovt", lines[signed + 1])
        assertEquals("set \"DD_X=\" & $run -AUTH_LOGIN=unused -AUTH_PASSWORD=%DD_X% -AUTH_TYPE=exchangecode %*", lines[signed + 2])
        val ovt = lines.indexOf(":signedovt")
        assertTrue(ovt > signed)
        assertEquals(
            "set \"DD_X=\" & $run -AUTH_LOGIN=unused -AUTH_PASSWORD=%DD_X% -AUTH_TYPE=exchangecode -epicovt=\"%~dp0.droiddeck-epic-ovt\" %*",
            lines[ovt + 1],
        )
        val bare = lines.indexOf("$run %*")
        assertTrue("an unsigned start drops a token file first", bare > 0 && lines[bare - 1] == "if exist \"%~dp0.droiddeck-epic-ovt\" del \"%~dp0.droiddeck-epic-ovt\"")
        val client = lines.indexOf(":client")
        assertTrue(lines.subList(client, lines.size).contains("if exist \"%~dp0.droiddeck-epic-ovt\" del \"%~dp0.droiddeck-epic-ovt\""))
        assertFalse("the token itself is never in the launcher", text.contains("DD_O"))
        val gog = StoreLaunch.launcherText(StoreGameSidecar(Store.GOG, "1", "T", "game.exe", args = listOf("-w")))
        assertFalse(gog.contains("epicovt"))
        assertFalse(gog.contains("droiddeck-epic"))
    }

    @Test fun theOwnershipTokenRequestIsEpicsPublicForm() {
        val o = com.droiddeck.launcher.stores.epic.EpicOwnership
        assertEquals(
            "https://ecommerceintegration-public-service-ecomprod02.ol.epicgames.com/ecommerceintegration/api/public/platforms/EPIC/identities/acc1/ownershipToken",
            o.url("acc1"),
        )
        assertEquals("nsCatalogItemId=ns1%3Aitem1", o.body("ns1", "item1"))
        assertTrue(o.attributeSaysNeeded("true"))
        assertTrue(o.attributeSaysNeeded(" True "))
        assertFalse(o.attributeSaysNeeded("false"))
        assertFalse(o.attributeSaysNeeded(""))
    }

    @Test fun aGamesOwnCommandLineInItsLogKeepsNoSignIn() {
        // Unreal games log their whole command line (Saved/Logs, which Send logs collects).
        val hex = "0123456789abcdef0123456789abcdef"
        val line = "LogInit: Command Line: -EpicPortal -epicuserid=fedcba9876543210fedcba9876543210 -AUTH_LOGIN=unused " +
            "-AUTH_PASSWORD=$hex -AUTH_TYPE=exchangecode -epicovt=\"Z:\\root\\Games\\.droiddeck-epic-ovt\""
        val out = com.droiddeck.launcher.core.LogRedactor.redact(line)
        assertFalse(out, out.contains(hex))
        assertFalse(out, out.contains("fedcba9876543210fedcba9876543210"))
        val odd = com.droiddeck.launcher.core.LogRedactor.redact("Command Line: -AUTH_PASSWORD=$code -AUTH_TYPE=exchangecode")
        assertFalse(odd, odd.contains(code))
        assertTrue(odd, odd.contains("-AUTH_TYPE=exchangecode"))
    }

    @Test fun theChineseTextIsTranslated() {
        val en = app.getString(R.string.epic_launch_no_code, "X")
        val zh = app.createConfigurationContext(android.content.res.Configuration(app.resources.configuration).apply {
            setLocale(java.util.Locale.SIMPLIFIED_CHINESE)
        }).getString(R.string.epic_launch_no_code, "X")
        assertNotEquals(en, zh)
    }
}
