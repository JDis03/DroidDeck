package com.droiddeck.launcher.core

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Test

// Steam account ids in the forms players' Send-logs uploads carry (11-30 corpus scan of 1638 uploads: userdata/<id>/ paths in Steam's
// own logs in nearly every upload, 'Account ID: <id>' in parental_log.txt, hex SteamID64 '[0x1100001xxxxxxxx]' in UE online-subsystem
// lines); SteamID2 'STEAM_0:1:<n>' as games and Source tools print it. The ids below are made up. Each is masked to its last 4 digits,
// like SteamID64 and [U:1:n] already are, so lines from one player still line up without naming the account.
class LogRedactorSteamIdFormsTest {
    private val id = "1519912345"

    @Test fun userdataPathIsMasked() {
        val line = "saved to '/root/.local/share/Steam/userdata/$id/7/remotecache.vdf'"
        val out = LogRedactor.redact(line)
        assertFalse(out, out.contains(id))
        assertEquals("saved to '/root/.local/share/Steam/userdata/******2345/7/remotecache.vdf'", out)
    }

    @Test fun windowsUserdataPathIsMasked() {
        val out = LogRedactor.redact("C:\\Program Files (x86)\\Steam\\userdata\\$id\\config\\localconfig.vdf")
        assertFalse(out, out.contains(id))
        assertEquals("C:\\Program Files (x86)\\Steam\\userdata\\******2345\\config\\localconfig.vdf", out)
    }

    @Test fun userdataTextThatIsNoIdStays() {
        val line = "userdata/ac/localconfig.vdf and userdata/0/ kept"
        assertEquals(line, LogRedactor.redact(line))
    }

    @Test fun parentalAccountIdIsMasked() {
        val out = LogRedactor.redact("[2026-11-26 14:48:32] \tAccount ID: $id")
        assertEquals("[2026-11-26 14:48:32] \tAccount ID: ******2345", out)
    }

    @Test fun hexSteamId64IsMasked() {
        val out = LogRedactor.redact("OSS: \tOwningPlayerId: Somebody [0x11000013E8547B2]")
        assertFalse(out, out.contains("3E8547B2"))
        assertEquals("OSS: \tOwningPlayerId: Somebody [0x1100001****47B2]", out)
        val padded = LogRedactor.redact("steamid 011000013e8547b2 joined")
        assertEquals("steamid 01100001****47b2 joined", padded)
    }

    @Test fun hexThatIsNoSteamIdStays() {
        // longer hashes that merely contain the prefix are no SteamID
        val hash = "a11000013e8547b2ff"
        assertEquals("hash $hash", LogRedactor.redact("hash $hash"))
    }

    @Test fun steamId2IsMasked() {
        assertEquals("player STEAM_0:1:*****2345 connected", LogRedactor.redact("player STEAM_0:1:759912345 connected"))
        assertEquals("STEAM_1:0:1234", LogRedactor.redact("STEAM_1:0:1234")) // 4 digits or fewer stay, as for [U:1:n]
    }
}
