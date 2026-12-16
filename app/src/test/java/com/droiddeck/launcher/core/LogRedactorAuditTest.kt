package com.droiddeck.launcher.core

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * LOG-AUDIT: every scrub rule checked against the lines it removed in the player corpus (gh-logs-20261106..09,
 * 2.7 GB, counted per marker). Lines below are the corpus lines' shapes with made-up values. Real personal data (Steam IDs,
 * account names, tokens, JWTs, guard codes, e-mails, addresses, serials, machine ids) stays removed; only text that names no
 * person and that triage needs comes back.
 */
class LogRedactorAuditTest {
    private val hex32 = "8d3f0c2a9b7e41d6a5c3f2e1b0d9c8a7"

    // 106 + 71 + 50 lines: the Mali driver's build id is the same on every phone with that firmware; '<redacted:key>' hid which build ran.
    @Test fun maliDriverBuildIdsAreKept() {
        for (line in listOf(
            "19:51:42.018 vkbridge-server I errata: device 2, Mali-G720-Immortalis MC12, driver r44p1 (driverInfo \"v1.r44p1-01eac0.$hex32\"), CSF",
            "== vulkaninfo: \tdriverInfo         = v1.r49p1-03bet0.$hex32",
            "| identity | pass | 0.3 |  | Mali-G720-Immortalis MC12, Vulkan 1.3.247, driver 0x0b001000 (Mali-G720-Immortalis MC12: v1.r44p1-01eac0.$hex32), 119 device extensions |",
        )) assertEquals(line, LogRedactor.redact(line))
    }

    // 382 lines (controller.txt): an SDL joystick GUID is bus/vendor/product/version of the pad model, not the pad's serial.
    @Test fun sdlControllerMappingGuidsAreKept() {
        val line = "[2026-10-27 19:31:09] SDL Mapping for 45e/28e: 030000005e0400008e02000014010000,Xbox 360 Controller,a:b0,b:b1,x:b2,y:b3"
        assertEquals(line, LogRedactor.redact(line))
    }

    // ~1000 lines: the bridge's pipeline-cache file names carry the driver's pipelineCacheUUID (per driver build).
    @Test fun bridgePipelineCacheNamesAreKept() {
        val line = "19:51:46.317 vkbridge-server I device 12: pipeline cache /data/user/0/com.droiddeck.launcher.mali/files/vkbridge-pipelines/" +
            "13b5-c8700000-$hex32-steam.vkpc (28 KB loaded), limit 128 MB"
        assertEquals(line, LogRedactor.redact(line))
    }

    // DXVK names every shader '<stage>.<32-hex hash of its code>' in its d3d11/dxgi logs; '<redacted:key>' hid which shader
    // failed to compile (the hash names game code, not a person or account).
    @Test fun dxvkShaderNamesAreKept() {
        for (line in listOf(
            "info:  Compiling shader cs.$hex32",
            "debug: Shader cache hit: ps.$hex32",
            "err:   DxvkGraphicsPipeline: Failed to compile pipeline: vs.$hex32, fs.$hex32",
        )) assertEquals(line, LogRedactor.redact(line))
        assertFalse(LogRedactor.redact("key xs.$hex32").contains(hex32))
    }

    @Test fun bareHexKeysAndMachineIdsAreStillRedacted() {
        for (line in listOf(
            "key $hex32",
            "I: [libpulseaudio.s] sink-input.c:     application.process.machine_id = \"$hex32\"",
            "  \"config_key\": \"$hex32\",",
            "driverInfo for $hex32",
        )) assertFalse("kept: $line", LogRedactor.redact(line).contains(hex32))
    }

    // 1063 lines: '2fa' inside a hex hash (Steam library cache, the bridge's stuck-pipeline list) was read as a 2FA code.
    @Test fun twoFaInsideAHashIsNotACode() {
        for (line in listOf(
            "[2026-10-19 16:16:27] Saved downloaded file: /root/.local/share/Steam/appcache/librarycache/1085660/0ccf0dc0a8c4ec078db7ab99ddc820b2fa1d3c5e7/library_header.jpg",
            "stuck 7a12fa93b0c4d5e6 compute module 41 (cut at 30000 ms)",
        )) assertEquals(line, LogRedactor.redact(line))
        assertFalse(LogRedactor.redact("Steam Guard code: 7XK2P").contains("7XK2P"))
        assertFalse(LogRedactor.redact("2FA: QW3RT accepted").contains("QW3RT"))
        assertFalse(LogRedactor.redact("two-factor 9ZZ1Q").contains("9ZZ1Q"))
    }

    // 118 lines: a MIUI window name (package name with dots after 'Key') was read as a JWT.
    @Test fun aWindowNameIsNotAJwt() {
        val line = "10-30 06:24:32.894  9617  9617 I MIUIInput: [KeyEvent] ViewRootImpl windowName " +
            "'sendBackKeyEvent-com.droiddeck.launcher.mali/com.droiddeck.launcher.SessionActivity', KeyEvent { action=ACTION_DOWN }"
        assertEquals(line, LogRedactor.redact(line))
        // Steam's own JWTs start with 'eyAi' ({ "typ" ...) and stay redacted, labelled or bare
        val jwt = "eyAidHlwIjogIkpXVCIsICJhbGciOiAiRWREU0EiIH0.eyAiaXNzIjogInI6MDAwMCIsICJzdWIiOiAiNzY1NjEi.c2lnbmF0dXJlLXNpZ25hdHVyZQ"
        assertFalse(LogRedactor.redact("[Logging On, 4, 7] Using JWT $jwt, persistence: 1").contains(jwt))
        assertFalse(LogRedactor.redact("request:https://api.steampowered.com/IStoreService/GetDiscoveryQueue/v1?access_token=$jwt&x=1").contains(jwt))
        assertFalse(LogRedactor.redact("bearer $jwt").contains(jwt))
    }

    // 255 lines: the bridge names a process or a wait as '<call or exe>@<thread>.exe'; no e-mail ends in .exe or .dll.
    @Test fun anExeAfterAnAtSignIsNotAnEmail() {
        for (line in listOf(
            "12:57:33.912 vkbridge-server I frames: pid=5930 comm=hl.exe s=1.1 windows=1 n=16 fps=15.1 wait_max_ms=11 wait_max=vkWaitForFences@hl.exe:zfq0 present_ms=3",
            "15:39:35.889 vkbridge-server I process 30520 is GTA5.exe@PlayGTAV.exe",
            "loaded hook@d3d11.dll",
        )) assertEquals(line, LogRedactor.redact(line))
        assertEquals("login <redacted:email> ok", LogRedactor.redact("login someone@example.com ok"))
        assertEquals("mail <redacted:email>", LogRedactor.redact("mail a.person@mail.exe.net"))
    }

    // 274 lines: Android's audit log writes a path with a space or other special characters as hex; the whole path was taken
    // for a token. It is now read back and scrubbed like any other text (an account name in it still goes).
    @Test fun hexEncodedAuditPathsAreDecodedThenScrubbed() {
        val path = "/storage/emulated/0/Android/data/com.droiddeck.launcher.mali/files/Grand Theft Auto V"
        val hex = path.toByteArray().joinToString("") { "%02X".format(it) }
        val line = "11-09 10:42:08.482 29800 29800 W GTAVLauncher.ex: type=1400 audit(0.0:4064862): avc:  denied  { ioctl } for  " +
            "path=$hex dev=\"fuse\" ino=479556 ioctlcmd=0x7201 scontext=u:r:untrusted_app_27:s0 tcontext=u:object_r:fuse:s0 tclass=dir permissive=0"
        val out = LogRedactor.redact(line)
        assertTrue(out, out.contains("path=\"$path\" dev=\"fuse\""))
        assertEquals(out, LogRedactor.redact(out))
        val secret = "/data/user/0/x/token=abcdef0123456789 file"
        val hex2 = secret.toByteArray().joinToString("") { "%02X".format(it) }
        val out2 = LogRedactor.redact("avc:  granted  { execute } for  path=$hex2 dev=\"dm-58\"")
        assertFalse(out2, out2.contains("abcdef0123456789"))
        // a hex value that is not text (or not in an audit line) is left to the other rules
        val notText = "avc: denied { read } for path=00FF00FF00FF00FF00FF dev=\"x\""
        assertEquals(notText, LogRedactor.redact(notText))
    }

    // a player log app.log: a private IPv6 (ULA) resolver address left the zip, its EUI-64 interface id (..12ff:fe5b..) encodes the
    // router's MAC. Private and link-local IPv6 go like private IPv4; a public IPv6 with an EUI-64 interface id (the phone's MAC
    // inside) goes too; public DNS servers and other public addresses stay.
    @Test fun privateAndMacBearingIpv6AddressesLeaveTheZip() {
        assertEquals("I LinuxNetworkLink: resolver: <lan-address> <lan-address> 8.8.8.8 1.1.1.1 2001:4860:4860::8888",
            LogRedactor.redactForShare("I LinuxNetworkLink: resolver: 192.168.1.1 fd06:f832:7b61:0:3e37:12ff:fe5b:9e55 8.8.8.8 1.1.1.1 2001:4860:4860::8888"))
        assertEquals("link <lan-address> up", LogRedactor.redactForShare("link fe80::1c2b:3cff:fe4d:5e6f%wlan0 up"))
        val out = LogRedactor.redactForShare("addr 2a02:1234:5678:9abc:3e37:12ff:fe5b:9e55 global")
        assertFalse(out, out.contains("fe5b:9e55"))
        for (line in listOf(
            "connecting to 2a01:bc80:2:100::9242:9b17 port 80",
            "[2026-11-07 16:35:29] time 12:34:56 and 01:02:03:04",
            "Proton 10.0-3, driver 25.1.0.4",
        )) assertEquals(line, LogRedactor.redactForShare(line))
    }

    // LOGS-056 item 4 (SENDLOGS A9): game settings files come along in Send logs; their account lines, e-mails and Steam ids (also as
    // a folder in a path) go like in any log. Name-like keys the scrubber does not know (PlayerName=) are cleared before it
    // (SessionLogShare.scrubConfigLine, SessionLogShareTest.gameConfigsOfThePlayedGamesComeAlongScrubbed).
    @Test fun gameConfigLinesLoseAccountsMailsAndSteamIds() {
        for ((line, personal) in listOf(
            "UserName=PlayerOne" to "PlayerOne",
            "AccountName=\"PlayerOne\"" to "PlayerOne",
            "Contact=someone@example.com" to "someone@example.com",
            "SteamId=76561198012345678" to "76561198012345678",
            "SaveDir=C:/users/steamuser/Documents/My Games/Stray/76561198012345678/" to "76561198012345678",
        )) assertFalse("kept: $line", LogRedactor.redact(line).contains(personal))
        assertEquals("ResolutionSizeX=1280", LogRedactor.redact("ResolutionSizeX=1280"))
    }
}
