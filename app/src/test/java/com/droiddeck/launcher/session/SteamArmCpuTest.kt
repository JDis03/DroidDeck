package com.droiddeck.launcher.session

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class SteamArmCpuTest {
    private val note9 = "processor\t: 0\nBogoMIPS\t: 52.00\nFeatures\t: fp asimd evtstrm aes pmull sha1 sha2 crc32\nCPU implementer\t: 0x53\n" +
        "processor\t: 4\nFeatures\t: fp asimd evtstrm aes pmull sha1 sha2 crc32\n"
    private val modern = "processor\t: 0\nFeatures\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 atomics fphp asimdhp cpuid asimdrdm lrcpc dcpop asimddp\n" +
        "processor\t: 1\nFeatures\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 atomics fphp asimdhp\n"

    // ----- the pure hardware check (unchanged) -----
    @Test fun anArmv80CpuWithoutAtomicsIsNotHardwareSupported() {
        assertFalse(SteamArmCpu.supported(note9))
    }

    @Test fun aCpuWithAtomicsOnEveryCoreIsSupported() {
        assertTrue(SteamArmCpu.supported(modern))
    }

    @Test fun oneCoreWithoutAtomicsStillRulesItOutLikeTheScript() {
        val mixed = modern + "processor\t: 2\nFeatures\t: fp asimd crc32\n"
        assertFalse(SteamArmCpu.supported(mixed))
    }

    @Test fun missingCpuDataIsSupported() {
        assertTrue(SteamArmCpu.supported(null))
        assertTrue(SteamArmCpu.supported(""))
        assertTrue(SteamArmCpu.supported("processor\t: 0\nmodel name\t: x86\n"))
    }

    @Test fun atomicsMustBeAWholeWord() {
        assertFalse(SteamArmCpu.supported("Features\t: fp asimd noatomicsx\n"))
    }

    // ----- the gate policy with LSE emulation in the build (new since test46) -----
    @Test fun aCpuWithAtomicsIsNeverBlocked() {
        assertFalse(SteamArmCpu.blocks(modern))
        assertFalse(SteamArmCpu.blocks(modern, selfCheckFailed = true))   // emulation irrelevant; hardware is fine
        assertFalse(SteamArmCpu.blocksStart("steam", modern))
        assertFalse(SteamArmCpu.blocks("arm64", modern))
    }

    @Test fun missingCpuDataDoesNotBlock() {
        assertFalse(SteamArmCpu.blocks(null))
        assertFalse(SteamArmCpu.blocksStart("steam", null))
    }

    @Test fun aNoAtomicsCpuIsAllowedWhenTheEmulationCanCoverIt() {
        // EMULATION_IN_BUILD is true and no failure marker: the ARM client runs via LSE emulation.
        assertFalse(SteamArmCpu.blocks(note9, selfCheckFailed = false))
        assertFalse(SteamArmCpu.blocksStart("steam", note9, selfCheckFailed = false))
    }

    @Test fun aNoAtomicsCpuIsStoppedWhenTheSelfCheckFailed() {
        assertTrue(SteamArmCpu.blocks(note9, selfCheckFailed = true))
        assertTrue(SteamArmCpu.blocksStart("steam", note9, selfCheckFailed = true))
    }

    @Test fun emulationUsableLogic() {
        assertTrue(SteamArmCpu.emulationUsable(emulationInBuild = true, selfCheckFailed = false))
        assertFalse(SteamArmCpu.emulationUsable(emulationInBuild = true, selfCheckFailed = true))
        assertFalse(SteamArmCpu.emulationUsable(emulationInBuild = false, selfCheckFailed = false))
    }

    @Test fun onlySteamModeIsGated() {
        assertFalse(SteamArmCpu.blocksStart("desktop", note9, selfCheckFailed = true))
        assertFalse(SteamArmCpu.blocksStart("run", note9, selfCheckFailed = true))
    }

    @Test fun x64FallbackHintOnlyOnACpuThatCanRunIt() {
        assertFalse(SteamArmCpu.suggestsX64(note9))
        assertTrue(SteamArmCpu.suggestsX64(modern))
        assertTrue(SteamArmCpu.suggestsX64(null))
    }

    @Test fun theStopMessageDoesNotSendThePlayerToX64() {
        val res = java.io.File("src/main/res")
        for (dir in listOf("values", "values-zh-rCN", "values-zh-rTW", "values-zh-rHK", "values-ko")) {
            val text = java.io.File(res, "$dir/strings.xml").readText()
            val line = text.lines().first { "name=\"session_steam_cpu_unsupported\"" in it }
            assertFalse("$dir: $line", line.contains("x86", ignoreCase = true))
            assertFalse("$dir: em dash", line.contains('—'))
        }
    }

    // a player log (Kirin 960, P10): with the self-check failed it is still refused BEFORE any download.
    private val kirin960 = "processor\t: 0\nBogoMIPS\t: 3.84\nFeatures\t: fp asimd evtstrm aes pmull sha1 sha2 crc32\nCPU implementer\t: 0x41\nCPU part\t: 0xd09\n"

    @Test fun kirin960RefusedBeforeDownloadOnlyWhenEmulationUnavailable() {
        assertFalse(SteamArmCpu.blocksStart("steam", kirin960, selfCheckFailed = false))
        assertTrue(SteamArmCpu.blocksStart("steam", kirin960, selfCheckFailed = true))
        assertTrue(SteamArmCpu.blocksStart(null, kirin960, selfCheckFailed = true)) // no mode extra means Steam
    }

    @Test fun theUpFrontRuleAgreesWithTheServiceGate() {
        for (info in listOf(kirin960, note9, modern, null, "")) {
            for (failed in listOf(false, true)) {
                assertTrue(SteamArmCpu.blocksStart("steam", info, failed) == SteamArmCpu.blocks(info, failed))
            }
        }
    }
    // ----- the marker contract: the guest shim writes where the gate reads (INT46: LSE_EMU_MARKER_DIR was never exported,
    // so a failed self-check never brought the "CPU too old" stop back) -----
    @Test fun theGuestIsToldTheFolderTheGateReads() {
        val dir = java.nio.file.Files.createTempDirectory("lsemarker").toFile()
        val env = SteamArmCpu.markerEnv(dir)
        assertTrue(env, env == "LSE_EMU_MARKER_DIR=" + dir.path)
        // what lse_atomics.c writes on a failed self-check: "$LSE_EMU_MARKER_DIR/atomics-emulation-failed"
        java.io.File(env.substringAfter('='), "atomics-emulation-failed").writeText("")
        assertTrue(SteamArmCpu.selfCheckFailed(dir))
        assertTrue(SteamArmCpu.blocksStart("steam", note9, SteamArmCpu.selfCheckFailed(dir)))
        dir.deleteRecursively()
    }

    @Test fun theShimWritesTheMarkerNameTheGateReads() {
        val src = listOf("../tools/linuxfs/preload/lse_atomics.c", "tools/linuxfs/preload/lse_atomics.c").map { java.io.File(it) }.first { it.isFile }.readText()
        assertTrue(src.contains("getenv(\"LSE_EMU_MARKER_DIR\")"))
        assertTrue(src.contains("\"%s/" + SteamArmCpu.EMU_FAIL_MARKER + "\""))
    }
}
